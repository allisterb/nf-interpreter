//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// QNX message passing for nanoCLR: see QnxIpc.h, and the posix README (NANO_POSIX_QNX_IPC).
//
// - Each channel has a native receive thread blocked in MsgReceive. It queues pulses and messages on the
//   channel and calls Events_Set(SYSTEM_EVENT_FLAG_QNX_IPC); the CLR maps that flag to Event_QnxIpc, which
//   restarts managed threads parked in the Receive native. Nothing here touches the CLR's own queues.
// - Message payloads stay in native memory until ReadMessage; the rcvid stays here until Reply or Error.
// - Priority: while messages are pending (queued or taken, not yet replied), the CLR thread runs at the
//   highest pending sender's priority, never below its base. FixedPriority channels do not boost.
// - Send runs on a per-connection worker thread, at the CLR thread's priority when Send was called, and sets
//   the same flag when done.

#include "QnxIpc.h"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include <nanoHAL_v2.h>

#if defined(NANOCLR_QNX_TIMER)
#include "QnxTimer.h"
#endif

extern "C" void Events_Set(uint32_t events);

namespace
{
    using namespace QnxIpc;

    // Wakes a closing channel's receive thread; acted on only once the channel is closing.
    const int c_codeStop = _PULSE_CODE_MAXAVAIL;

    struct Pending
    {
        rcvid_t rcvid;
        int priority;
        bool boosted;
        std::vector<uint8_t> payload;
    };

    struct Record
    {
        int kind;
        Header header;
    };

    struct Channel
    {
        std::mutex lock;
        int options = 0;
        int chid = -1;
        int selfCoid = -1;
        dispatch_t *dpp = nullptr;
        name_attach_t *attach = nullptr;
        std::atomic<bool> closing{false};

        // Under lock.
        bool closed = false;
        bool parked = false; // the managed receive thread is waiting in Receive for this channel
        std::deque<Record> queue;
        size_t queuedPulses = 0;
        std::map<int, Pending> pending;
        int nextId = 1;

        // Receive thread only.
        std::vector<uint8_t> buffer;
    };

    const int c_running = 0;
    const int c_parked = 1;
    const int c_done = 2;

    struct Operation
    {
        std::vector<uint8_t> message;
        std::vector<uint8_t> reply;
        int priority = 0;
        int status = 0;
        int error = 0;
        // Running, Parked (the sending managed thread is waiting in Send) or Done. After Done the CLR thread may
        // free the operation, so the worker's exchange to Done is its last access.
        std::atomic<int> state{c_running};
    };

    struct Connection
    {
        std::mutex lock;
        std::condition_variable ready;
        std::deque<Operation *> work;
        bool stopping = false;
        bool started = false;
        bool named = false;
        int coid = -1;
    };

    // The tables are used on the CLR thread only; the native threads hold their own references.
    std::map<int, std::shared_ptr<Channel>> s_channels;
    std::map<int, std::shared_ptr<Connection>> s_connections;
    int s_nextHandle = 1;

    std::atomic<int64_t> s_posted{0};
    std::atomic<int64_t> s_delivered{0};
    std::atomic<int64_t> s_dropped{0};
    std::atomic<int64_t> s_messages{0};
    std::atomic<int64_t> s_boosts{0};

    // Written once by Initialize, on the CLR thread, before any native thread exists.
    bool s_initialized = false;
    bool s_preempt = false;
    pthread_t s_clr;
    int s_base = 0;

    std::mutex s_boostLock;
    int s_counts[256] = {};
    int s_applied = 0;

    // name_attach is not thread-safe (QNX docs), and channels detach on their receive threads: name_attach,
    // name_detach and the dispatch_* calls hold this.
    std::mutex s_nameLock;

    void Initialize()
    {
        if (s_initialized)
        {
            return;
        }

        int policy;
        sched_param param;
        s_clr = pthread_self();
        s_base = pthread_getschedparam(s_clr, &policy, &param) == 0 ? param.sched_priority : 10;
        s_applied = s_base;
        const char *preempt = std::getenv("NANOCLR_QNX_IPC_PREEMPT");
        s_preempt = preempt == nullptr || std::strcmp(preempt, "0") != 0;
        s_initialized = true;
    }

    // Lock order: a channel's lock, then s_boostLock.
    void Boost(int priority, int delta)
    {
        const int index = priority < 0 ? 0 : priority > 255 ? 255 : priority;
        std::lock_guard<std::mutex> guard(s_boostLock);
        s_counts[index] += delta;
        int top = s_base;
        for (int p = 255; p > s_base; p--)
        {
            if (s_counts[p] > 0)
            {
                top = p;
                break;
            }
        }

        if (top != s_applied && pthread_setschedprio(s_clr, top) == 0)
        {
            if (top > s_applied)
            {
                s_boosts++;
            }

            s_applied = top;
        }
    }

    // waiter: a managed thread is parked for this event, so with NANOCLR_QNX_IPC_PREEMPT=1 the running quantum ends
    // and it runs next. Not ending it otherwise matters: the running thread may be the one that will take the event.
    void Notify(bool waiter)
    {
        Events_Set(SYSTEM_EVENT_FLAG_QNX_IPC);
#if defined(NANOCLR_QNX_TIMER)
        if (s_preempt && waiter)
        {
            QnxTimer_EndQuantum();
        }
#else
        (void)waiter;
#endif
    }

    // The assigned priority (which Boost sets on the CLR thread), or with running the one the thread runs at now,
    // including what it inherited (a receive thread after a pulse).
    int CurrentPriority(pthread_t thread, bool running = false)
    {
        int policy;
        sched_param param;
        return pthread_getschedparam(thread, &policy, &param) != 0 ? s_base
               : running                                           ? param.sched_curpriority
                                                                   : param.sched_priority;
    }

    void QueuePulse(Channel &channel, int code, int value, uint64_t now, int priority)
    {
        bool waiter;
        {
            std::lock_guard<std::mutex> guard(channel.lock);
            if (channel.closed)
            {
                return;
            }

            if (channel.queuedPulses >= c_maxQueuedPulses)
            {
                for (auto it = channel.queue.begin(); it != channel.queue.end(); ++it)
                {
                    if (it->kind == Kind_Pulse)
                    {
                        channel.queue.erase(it);
                        channel.queuedPulses--;
                        s_dropped++;
                        break;
                    }
                }
            }

            channel.queue.push_back({Kind_Pulse, {code, value, 0, 0, now, priority}});
            channel.queuedPulses++;
            s_posted++;
            waiter = channel.parked;
            channel.parked = false;
        }

        Notify(waiter);
    }

    void QueueMessage(Channel &channel, rcvid_t rcvid, const _msg_info &info, uint64_t now)
    {
        const bool boost = (channel.options & c_optionFixedPriority) == 0;
        bool waiter;
        {
            // Only the receive thread calls this, and it sets closed only after its loop: the channel is open.
            std::lock_guard<std::mutex> guard(channel.lock);
            const int id = channel.nextId;
            channel.nextId = channel.nextId == INT32_MAX ? 1 : channel.nextId + 1;
            Pending &pending = channel.pending[id];
            pending.rcvid = rcvid;
            pending.priority = info.priority;
            pending.boosted = boost;
            pending.payload.assign(channel.buffer.data(), channel.buffer.data() + info.msglen);
            channel.queue.push_back(
                {Kind_Message, {id, (int64_t)info.msglen, info.pid, info.tid, now, info.priority}});
            s_posted++;
            s_messages++;
            if (boost)
            {
                Boost(info.priority, 1);
            }

            waiter = channel.parked;
            channel.parked = false;
        }

        Notify(waiter);
    }

    void Unblock(Channel &channel, rcvid_t rcvid)
    {
        std::lock_guard<std::mutex> guard(channel.lock);
        for (auto it = channel.pending.begin(); it != channel.pending.end(); ++it)
        {
            if (it->second.rcvid == rcvid)
            {
                MsgError(rcvid, EINTR);
                if (it->second.boosted)
                {
                    Boost(it->second.priority, -1);
                }

                channel.pending.erase(it);
                return;
            }
        }
    }

    // Destroys the channel exactly once: dispatch_destroy closes a channel given to dispatch_create_channel too, and
    // a second ChannelDestroy could hit the same chid reused by a newer channel. The self connection goes first.
    void DestroyChannel(Channel &channel)
    {
        if (channel.selfCoid != -1)
        {
            ConnectDetach(channel.selfCoid);
        }

        if (channel.dpp == nullptr)
        {
            ::ChannelDestroy(channel.chid);
            return;
        }

        std::lock_guard<std::mutex> guard(s_nameLock);
        if (channel.attach != nullptr)
        {
            name_detach(channel.attach, NAME_FLAG_DETACH_SAVEDPP);
        }

        dispatch_destroy(channel.dpp);
    }

    void CloseConnection(Connection &connection)
    {
        // Not under s_nameLock: name_close is thread-safe, and it waits for the server's reply to _IO_CLOSE, which
        // may be a channel of ours whose receive thread is in DestroyChannel.
        if (connection.named)
        {
            name_close(connection.coid);
        }
        else
        {
            ConnectDetach(connection.coid);
        }
    }

    void *ReceiveLoop(void *argument)
    {
        std::shared_ptr<Channel> channel = *static_cast<std::shared_ptr<Channel> *>(argument);
        delete static_cast<std::shared_ptr<Channel> *>(argument);

        for (;;)
        {
            _msg_info info;
            const rcvid_t rcvid = MsgReceive(channel->chid, channel->buffer.data(), channel->buffer.size(), &info);
            if (rcvid == -1)
            {
                if (errno == EINTR && !channel->closing)
                {
                    continue;
                }

                if (!channel->closing)
                {
                    std::fprintf(
                        stderr,
                        "[IPC] receive on channel %d stopped: %s\n",
                        channel->chid,
                        std::strerror(errno));
                }

                break;
            }

            if (channel->closing)
            {
                if (rcvid > 0)
                {
                    MsgError(rcvid, EBADF);
                }

                break;
            }

            const uint64_t now = NowNs();
            if (rcvid == 0)
            {
                const _pulse &pulse = *reinterpret_cast<const _pulse *>(channel->buffer.data());
                if (pulse.code == _PULSE_CODE_DISCONNECT)
                {
                    ConnectDetach(pulse.scoid);
                }
                else if (pulse.code == _PULSE_CODE_UNBLOCK)
                {
                    Unblock(*channel, (rcvid_t)(intptr_t)pulse.value.sival_ptr);
                }
                else if (pulse.code >= _PULSE_CODE_MINAVAIL)
                {
                    // A pulse fills no _msg_info; this thread now runs at the pulse's priority.
                    QueuePulse(
                        *channel,
                        pulse.code,
                        pulse.value.sival_int,
                        now,
                        CurrentPriority(pthread_self(), true));
                }

                continue;
            }

            if (info.srcmsglen > (decltype(info.srcmsglen))c_maxMessage)
            {
                MsgError(rcvid, EMSGSIZE);
                continue;
            }

            // System messages (types 0.._IO_MAX) are not the application's: accept a connect, refuse the rest.
            if (info.msglen >= (decltype(info.msglen))sizeof(uint16_t))
            {
                uint16_t type;
                std::memcpy(&type, channel->buffer.data(), sizeof(type));
                if (type <= _IO_MAX)
                {
                    if (type == _IO_CONNECT)
                    {
                        MsgReply(rcvid, EOK, nullptr, 0);
                    }
                    else
                    {
                        MsgError(rcvid, ENOSYS);
                    }

                    continue;
                }
            }

            QueueMessage(*channel, rcvid, info, now);
        }

        {
            std::lock_guard<std::mutex> guard(channel->lock);
            channel->closed = true;
            for (auto &entry : channel->pending)
            {
                MsgError(entry.second.rcvid, EBADF);
                if (entry.second.boosted)
                {
                    Boost(entry.second.priority, -1);
                }
            }

            channel->pending.clear();
            channel->queue.clear();
            channel->queuedPulses = 0;
        }

        DestroyChannel(*channel);
        Notify(false);
        return nullptr;
    }

    void *SendLoop(void *argument)
    {
        std::shared_ptr<Connection> connection = *static_cast<std::shared_ptr<Connection> *>(argument);
        delete static_cast<std::shared_ptr<Connection> *>(argument);

        for (;;)
        {
            Operation *operation;
            {
                std::unique_lock<std::mutex> guard(connection->lock);
                connection->ready.wait(guard, [&] { return connection->stopping || !connection->work.empty(); });
                if (connection->work.empty())
                {
                    break;
                }

                operation = connection->work.front();
                connection->work.pop_front();
            }

            pthread_setschedprio(pthread_self(), operation->priority);
            const long status = MsgSend(
                connection->coid,
                operation->message.data(),
                operation->message.size(),
                operation->reply.data(),
                operation->reply.size());
            if (status == -1)
            {
                operation->error = errno;
            }
            else
            {
                operation->status = (int)status;
            }

            // Pairs with SendWaiting. The operation may be freed as soon as it reads Done: no access after this.
            const bool waiter = operation->state.exchange(c_done, std::memory_order_acq_rel) == c_parked;
            Notify(waiter);
        }

        CloseConnection(*connection);
        return nullptr;
    }

    struct TestPoster
    {
        std::shared_ptr<Channel> channel;
        int code;
        int count;
        int intervalUs;
    };

    void *TestPostLoop(void *argument)
    {
        std::unique_ptr<TestPoster> poster(static_cast<TestPoster *>(argument));
        uint64_t next = NowNs();
        for (int i = 0; i < poster->count && !poster->channel->closing; i++)
        {
            QueuePulse(*poster->channel, poster->code, i, NowNs(), s_base);
            if (poster->intervalUs > 0)
            {
                next += (uint64_t)poster->intervalUs * 1000ULL;
                timespec at{(time_t)(next / 1000000000ULL), (long)(next % 1000000000ULL)};
                while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, nullptr) == EINTR)
                {
                }
            }
        }

        return nullptr;
    }

    // Starts a detached thread that owns *argument (deleted by the thread, or here on failure).
    template <typename T> int StartThread(void *(*body)(void *), T *argument, const char *name)
    {
        pthread_t thread;
        const int error = pthread_create(&thread, nullptr, body, argument);
        if (error != 0)
        {
            delete argument;
            return error;
        }

        pthread_setname_np(thread, name);
        pthread_detach(thread);
        return 0;
    }

    std::shared_ptr<Channel> FindChannel(int handle)
    {
        auto it = s_channels.find(handle);
        return it == s_channels.end() ? nullptr : it->second;
    }

    std::shared_ptr<Connection> FindConnection(int handle)
    {
        auto it = s_connections.find(handle);
        return it == s_connections.end() ? nullptr : it->second;
    }

    int AddConnection(int coid, bool named, int &handle)
    {
        auto connection = std::make_shared<Connection>();
        connection->coid = coid;
        connection->named = named;
        handle = s_nextHandle++;
        s_connections[handle] = connection;
        return 0;
    }
} // namespace

namespace QnxIpc
{
    int ChannelCreate(const char *name, int options, int &handle, int &pid, int &chid)
    {
        Initialize();

        auto channel = std::make_shared<Channel>();
        channel->options = options;
        channel->buffer.resize(c_maxMessage);
        const unsigned flags =
            _NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT | ((options & c_optionFixedPriority) ? _NTO_CHF_FIXED_PRIORITY : 0);
        channel->chid = ::ChannelCreate(flags);
        if (channel->chid == -1)
        {
            return errno;
        }

        int error = 0;
        if (name != nullptr && name[0] != '\0')
        {
            std::lock_guard<std::mutex> guard(s_nameLock);
            channel->dpp = dispatch_create_channel(channel->chid, 0);
            channel->attach = channel->dpp != nullptr ? name_attach(channel->dpp, name, 0) : nullptr;
            if (channel->attach == nullptr)
            {
                error = errno;
            }
        }

        if (error == 0)
        {
            channel->selfCoid = ConnectAttach(0, 0, channel->chid, _NTO_SIDE_CHANNEL, 0);
            if (channel->selfCoid == -1)
            {
                error = errno;
            }
        }

        if (error == 0)
        {
            char thread[32];
            std::snprintf(thread, sizeof(thread), "qclr ipc %d", channel->chid);
            error = StartThread(ReceiveLoop, new std::shared_ptr<Channel>(channel), thread);
        }

        if (error != 0)
        {
            DestroyChannel(*channel);
            return error;
        }

        handle = s_nextHandle++;
        s_channels[handle] = channel;
        pid = getpid();
        chid = channel->chid;
        return 0;
    }

    void ChannelClose(int handle)
    {
        std::shared_ptr<Channel> channel = FindChannel(handle);
        if (channel == nullptr)
        {
            return;
        }

        s_channels.erase(handle);
        channel->closing = true;

        // Under the lock and only while open: the receive thread sets closed before it detaches selfCoid, whose number
        // could then belong to another connection. The channel itself is destroyed only by that thread.
        std::lock_guard<std::mutex> guard(channel->lock);
        if (!channel->closed && MsgSendPulse(channel->selfCoid, s_base, c_codeStop, 0) == -1)
        {
            std::fprintf(stderr, "[IPC] cannot stop channel %d: %s\n", channel->chid, std::strerror(errno));
        }
    }

    int Take(int handle, Header &header)
    {
        std::shared_ptr<Channel> channel = FindChannel(handle);
        if (channel == nullptr)
        {
            return Kind_Closed;
        }

        std::lock_guard<std::mutex> guard(channel->lock);
        while (!channel->queue.empty())
        {
            const Record record = channel->queue.front();
            channel->queue.pop_front();
            if (record.kind == Kind_Pulse)
            {
                channel->queuedPulses--;
            }
            else if (channel->pending.count(record.header.id) == 0)
            {
                // Unblocked (EINTR) before it was taken.
                continue;
            }

            s_delivered++;
            header = record.header;
            channel->parked = false;
            return record.kind;
        }

        // Kind_None parks the caller until the next post, which clears this.
        channel->parked = !channel->closed;
        return channel->closed ? Kind_Closed : Kind_None;
    }

    int ReadMessage(int handle, int id, uint8_t *buffer, size_t length)
    {
        std::shared_ptr<Channel> channel = FindChannel(handle);
        if (channel == nullptr)
        {
            return EBADF;
        }

        std::lock_guard<std::mutex> guard(channel->lock);
        auto it = channel->pending.find(id);
        if (it == channel->pending.end())
        {
            return ESRCH;
        }

        std::vector<uint8_t> &payload = it->second.payload;
        const size_t copied = length < payload.size() ? length : payload.size();
        if (copied != 0)
        {
            std::memcpy(buffer, payload.data(), copied);
        }

        std::vector<uint8_t>().swap(payload);
        return 0;
    }

    // Reply (error < 0) or Error.
    static int Complete(int handle, int id, int status, const uint8_t *data, size_t length, int error)
    {
        std::shared_ptr<Channel> channel = FindChannel(handle);
        if (channel == nullptr)
        {
            return EBADF;
        }

        std::lock_guard<std::mutex> guard(channel->lock);
        auto it = channel->pending.find(id);
        if (it == channel->pending.end())
        {
            return ESRCH;
        }

        const int result = (error < 0 ? MsgReply(it->second.rcvid, status, data, length)
                                      : MsgError(it->second.rcvid, error)) == -1
                               ? errno
                               : 0;
        if (it->second.boosted)
        {
            Boost(it->second.priority, -1);
        }

        channel->pending.erase(it);
        return result;
    }

    int Reply(int handle, int id, int status, const uint8_t *data, size_t length)
    {
        return Complete(handle, id, status, data, length, -1);
    }

    int Error(int handle, int id, int error)
    {
        return Complete(handle, id, 0, nullptr, 0, error < 0 ? EINVAL : error);
    }

    int ConnectName(const char *name, int &handle)
    {
        Initialize();
        const int coid = name_open(name, 0);
        return coid == -1 ? errno : AddConnection(coid, true, handle);
    }

    int ConnectChannel(int pid, int chid, int &handle)
    {
        Initialize();
        const int coid = ConnectAttach(0, pid, chid, _NTO_SIDE_CHANNEL, 0);
        return coid == -1 ? errno : AddConnection(coid, false, handle);
    }

    void Disconnect(int handle)
    {
        std::shared_ptr<Connection> connection = FindConnection(handle);
        if (connection == nullptr)
        {
            return;
        }

        s_connections.erase(handle);
        std::unique_lock<std::mutex> guard(connection->lock);
        if (connection->started)
        {
            // The worker finishes the queued sends, then closes the connection.
            connection->stopping = true;
            connection->ready.notify_one();
            return;
        }

        guard.unlock();
        CloseConnection(*connection);
    }

#if defined(NANOCLR_POSIX_DEBUGGER)
    void CloseAll()
    {
        std::vector<std::shared_ptr<Channel>> channels;
        for (auto it = s_channels.begin(); it != s_channels.end();)
        {
            channels.push_back(it->second);
            ChannelClose((it++)->first);
        }

        std::vector<int> connections;
        for (const auto &entry : s_connections)
        {
            connections.push_back(entry.first);
        }

        for (const int handle : connections)
        {
            Disconnect(handle);
        }

        // A receive thread drops its reference after DestroyChannel (name_detach): wait for that, so the next program
        // can attach the same names. Bounded, in case a thread is stuck.
        for (int waited = 0; waited < 2000; waited++)
        {
            bool done = true;
            for (const auto &channel : channels)
            {
                done = done && channel.use_count() == 1;
            }

            if (done)
            {
                return;
            }

            usleep(1000);
        }

        std::fprintf(stderr, "[IPC] some channels were still closing when the CLR restarted\n");
    }
#endif

    int SendBegin(int handle, const uint8_t *message, size_t length, size_t replyCapacity, void *&operation)
    {
        std::shared_ptr<Connection> connection = FindConnection(handle);
        if (connection == nullptr)
        {
            return EBADF;
        }

        auto *op = new Operation();
        op->message.assign(message, message + length);
        op->reply.resize(replyCapacity);
        op->priority = CurrentPriority(s_clr);

        std::lock_guard<std::mutex> guard(connection->lock);
        if (!connection->started)
        {
            const int error =
                StartThread(SendLoop, new std::shared_ptr<Connection>(connection), "qclr ipc send");
            if (error != 0)
            {
                delete op;
                return error;
            }

            connection->started = true;
        }

        connection->work.push_back(op);
        connection->ready.notify_one();
        operation = op;
        return 0;
    }

    bool SendWaiting(void *operation)
    {
        Operation *op = static_cast<Operation *>(operation);
        int expected = c_running;
        op->state.compare_exchange_strong(expected, c_parked, std::memory_order_acq_rel);
        return op->state.load(std::memory_order_acquire) != c_done;
    }

    int SendEnd(void *operation, uint8_t *reply, size_t capacity, int &status)
    {
        std::unique_ptr<Operation> op(static_cast<Operation *>(operation));
        const size_t length = capacity < op->reply.size() ? capacity : op->reply.size();
        if (length != 0)
        {
            std::memcpy(reply, op->reply.data(), length);
        }

        status = op->status;
        return op->error;
    }

    int SendPulse(int handle, int priority, int code, int value)
    {
        std::shared_ptr<Connection> connection = FindConnection(handle);
        if (connection == nullptr)
        {
            return EBADF;
        }

        return MsgSendPulse(connection->coid, priority < 0 ? CurrentPriority(s_clr) : priority, code, value) == -1
                   ? errno
                   : 0;
    }

    uint64_t NowNs()
    {
        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    }

    int RuntimePriority()
    {
        Initialize();
        return CurrentPriority(s_clr);
    }

    void GetStats(int64_t *values, int count)
    {
        const int64_t all[Stat_Count] = {
            s_posted.load(),
            s_delivered.load(),
            s_dropped.load(),
            s_messages.load(),
            s_boosts.load(),
            RuntimePriority(),
            s_base,
        };
        for (int i = 0; i < count && i < Stat_Count; i++)
        {
            values[i] = all[i];
        }
    }

    int TestPost(int handle, int code, int count, int intervalMicroseconds)
    {
        std::shared_ptr<Channel> channel = FindChannel(handle);
        if (channel == nullptr)
        {
            return EBADF;
        }

        if (count < 0 || intervalMicroseconds < 0)
        {
            return EINVAL;
        }

        return StartThread(TestPostLoop, new TestPoster{channel, code, count, intervalMicroseconds}, "qclr ipc test");
    }
} // namespace QnxIpc
