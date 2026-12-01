//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// QNX message passing for nanoCLR (QCLR ADR 0003, task 0005): channels, connections and the bridge that hands
// pulses, messages and Send completions from native threads to managed code. No CLR types: the natives in
// QClr_Qnx_QClr_Qnx_NativeIpc.cpp wrap this. Every function except the receive and worker threads' internals
// runs on the CLR thread. Handles are positive ints; errors are errno values (0 = success).

#ifndef QCLR_QNX_IPC_H
#define QCLR_QNX_IPC_H

#include <cstddef>
#include <cstdint>

namespace QnxIpc
{
    enum Kind
    {
        Kind_None = -1, // nothing queued; the caller parks on Event_QnxIpc
        Kind_Closed = 0,
        Kind_Pulse = 1,
        Kind_Message = 2,
    };

    // ChannelCreate flags (QClr.Qnx.ChannelOptions).
    const int c_optionFixedPriority = 1;

    // The largest message a channel accepts; larger ones get MsgError(EMSGSIZE).
    const size_t c_maxMessage = 64 * 1024;

    // Queued pulses per channel; beyond it the oldest queued pulse is dropped and counted.
    const size_t c_maxQueuedPulses = 1024;

    struct Header
    {
        int32_t id;          // pulse code, or message id
        int64_t value;       // pulse value, or message length
        int32_t pid;         // sender (messages)
        int32_t tid;         // sender thread (messages)
        uint64_t receivedNs; // CLOCK_MONOTONIC when the receive thread (or test poster) queued it
        int32_t priority;    // sender priority
    };

    // Indexes of GetStats' values (QClr.Qnx.IpcStats).
    enum Stat
    {
        Stat_Posted,
        Stat_Delivered,
        Stat_Dropped,
        Stat_Messages,
        Stat_Boosts,
        Stat_RuntimePriority,
        Stat_BasePriority,
        Stat_Count,
    };

    int ChannelCreate(const char *name, int options, int &handle, int &pid, int &chid);
    void ChannelClose(int handle);

    // Kind_None when nothing is queued, Kind_Closed when the channel is closed or unknown.
    int Take(int handle, Header &header);

    int ReadMessage(int handle, int id, uint8_t *buffer, size_t length);
    int Reply(int handle, int id, int status, const uint8_t *data, size_t length);
    int Error(int handle, int id, int error);

    int ConnectName(const char *name, int &handle);
    int ConnectChannel(int pid, int chid, int &handle);
    void Disconnect(int handle);

    // Send runs on the connection's worker thread: SendBegin queues it; SendWaiting marks the caller as parked and
    // returns true while it is still running; SendEnd copies the reply out and frees the operation.
    int SendBegin(int handle, const uint8_t *message, size_t length, size_t replyCapacity, void *&operation);
    bool SendWaiting(void *operation);
    int SendEnd(void *operation, uint8_t *reply, size_t capacity, int &status);

    // priority < 0: the CLR thread's current priority.
    int SendPulse(int handle, int priority, int code, int value);

    uint64_t NowNs();
    void GetStats(int64_t *values, int count);
    int RuntimePriority();

    // Test hook: a native thread queues count pulses (code, value = 0..count-1) at the interval.
    int TestPost(int handle, int code, int count, int intervalMicroseconds);

#if defined(NANOCLR_POSIX_DEBUGGER)
    // Before a ClrOnly reboot: closes every channel and connection the program left open, as Close and Dispose do,
    // and waits (up to 2 s) until the channels' names are detached. Sends already queued still finish on their
    // workers.
    void CloseAll();
#endif
} // namespace QnxIpc

#endif // QCLR_QNX_IPC_H
