//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// Debugger transport for the posix host (NANO_POSIX_ENABLE_DEBUGGER, task 0010).
//
// One client at a time, on a Unix-domain socket (unix:/path, mode 0600) or a TCP socket ([addr:]port, loopback
// unless NANOCLR_DEBUG_ALLOW_REMOTE=1). A reader thread frames packets into a bounded queue and wakes the CLR with
// SYSTEM_EVENT_FLAG_DEBUGGER_ACTIVITY; the CLR thread dispatches them (PosixDebugger_ProcessQueue) and is the only
// thread that sends, so no handler races the interpreter or the collector. Whoever connects controls a process
// that may run as root: access to the endpoint is the security boundary, plus, on TCP, an optional pre-shared token
// (NANOCLR_DEBUG_TOKEN_FILE) that upstream's Monitor_Authenticate checks (WireProtocol_Auth.c) before any other
// command is dispatched.

#include <nanoCLR_Runtime.h>
#include <nanoCLR_Debugging.h>
#include <nanoCLR_Messaging.h>
#include <WireProtocol_Message.h>
#include <WireProtocol_MonitorCommands.h>
#include <WireProtocol_Transport.h>
#include <nanoHAL_Power.h>
#include "WireProtocol_HAL_Interface_Posix.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits.h>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#if !defined(MSG_NOSIGNAL)
#define MSG_NOSIGNAL 0
#endif

HAL_SYSTEM_CONFIG HalSystemConfig = {
    {true},                    // Header
    ConvertCOM_DebugHandle(0), // DebuggerPort: DEBUG_TRANSPORT, so its wake flag is SYSTEM_EVENT_FLAG_DEBUGGER_ACTIVITY
    ConvertCOM_DebugHandle(0), // DebugTextPort
    0,                         // USART_DefaultBaudRate
    0,                         // stdio
    {0, 0},                    // RAM1: empty, so no RAM address is readable or writable through the wire protocol
    {0, 0},                    // FLASH1
};

// The port survives a ClrOnly reboot anyway (DebuggerPort_Uninitialize below).
bool g_fDoNotUninitializeDebuggerPort = false;

// A ClrOnly reboot restarts the CLR in this process (CLRStartup.cpp).
extern "C" bool CPU_IsSoftRebootSupported()
{
    return true;
}

namespace
{
const size_t c_queueCapacity = 64;          // packets; the reader stops reading while the queue is full
const size_t c_outputCapacity = 256 * 1024; // bytes waiting to be sent before Monitor_Message text is dropped
const int c_replyTimeoutMs = 2000;          // a reply that cannot be sent in this time drops the client
const uint64_t c_dropHoldOffMs = 1000;      // after too many wrong tokens, no client is accepted for this long
const uint32_t c_maxAuthFailures = 3;       // wrong tokens in a row, over connections, before that (upstream's count)

struct Item
{
    WP_Packet header;
    std::unique_ptr<uint8_t[]> payload; // WP_PACKET_SIZE bytes, zero past header.m_size
    uint32_t client;                    // the connection it came from
    bool disconnect;                    // the connection ended; payload is null
};

enum class ClientState
{
    None,      // listening
    Connected, // the reader reads the client socket
    Closing,   // the reader has stopped; the CLR thread closes the socket, then the reader accepts again
};

std::mutex s_mutex;
std::condition_variable s_changed; // queue space or client state
std::deque<Item> s_queue;
ClientState s_state = ClientState::None;
int s_clientFd = -1;
uint32_t s_client = 0; // connection counter, so packets of an earlier connection are not dispatched

int s_listenFd = -1;
int s_stopPipe[2] = {-1, -1};
std::thread s_reader;
std::string s_unixPath;
bool s_started = false;
bool s_waitForDebugger = false; // the run waits for a debugger before Main
pthread_t s_clrThread;
std::atomic<uint64_t> s_holdOffUntilMs{0}; // NowMs() before which a new client is closed at once
std::thread s_watchdog;                    // --debug-attach-timeout (NANOCLR_DEBUG_ATTACH_TIMEOUT)
bool s_attached = false;                   // a debugger has attached (MarkAttached); guarded by s_mutex

// CLR thread only
std::vector<uint8_t> s_output; // whole frames, sent in order; a started frame is always finished
bool s_sendFailed = false;     // the client is being dropped: send nothing more to it
bool s_inForward = false;
std::vector<uint32_t> s_suspended; // threads the client suspended (Debugging_Thread_Suspend) and hasn't resumed
uint64_t s_droppedMessages = 0;    // Monitor_Message frames dropped because the client did not keep up
uint32_t s_authClient = 0;         // the connection WireProtocol_Auth.c's session state belongs to
uint32_t s_authFailures = 0;       // wrong tokens in a row, over connections (CountAuthentication)
bool s_trace = false;              // NANOCLR_DEBUG_TRACE=1: a stderr line per packet dispatched or sent

bool OnClrThread()
{
    return pthread_equal(pthread_self(), s_clrThread) != 0;
}

uint64_t NowMs()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

// "debugger: trace in|out t=<monotonic ms> cmd=... seq=... reply=... flags=... size=... data=<first 16 bytes>", with
// no data for Monitor_Authenticate (its token)
void Trace(const char *direction, const WP_Packet &header, const uint8_t *payload)
{
    if (!s_trace)
    {
        return;
    }

    char data[2 * 16 + 1] = "";
    if (payload != nullptr && header.m_cmd != CLR_DBG_Commands_c_Monitor_Authenticate)
    {
        for (uint32_t i = 0; i < header.m_size && i < 16; i++)
        {
            snprintf(data + 2 * i, 3, "%02X", payload[i]);
        }
    }

    fprintf(
        stderr,
        "debugger: trace %s t=%llu cmd=0x%08X seq=%u reply=%u flags=0x%08X size=%u data=%s\n",
        direction,
        (unsigned long long)NowMs(),
        (unsigned)header.m_cmd,
        (unsigned)header.m_seq,
        (unsigned)header.m_seqReply,
        (unsigned)header.m_flags,
        (unsigned)header.m_size,
        data);
}

// Rejected outright: code execution, the configuration and storage blocks, SSL, the managed messaging endpoints,
// Execution_Allocate (its reply truncates a 64-bit pointer), Stack_SetIP (it takes an IP and an eval-stack depth
// from the wire unchecked) and Thread_Unwind (it writes the thread's innermost exception record, which only asserts
// say exists). The RAM paths of the Monitor memory commands are refused in
// CLR_DBG_Debugger::AccessMemory, and Execution_BasePtr answers 0.
bool IsRefused(uint32_t cmd)
{
    switch (cmd)
    {
        case CLR_DBG_Commands_c_Monitor_Execute:
        case CLR_DBG_Commands_c_Monitor_QueryConfiguration:
        case CLR_DBG_Commands_c_Monitor_ConfigurationOperation:
        case CLR_DBG_Commands_c_Monitor_StorageOperation:
        case CLR_DBG_Commands::c_Debugging_UpgradeToSsl:
        case CLR_DBG_Commands::c_Debugging_Execution_Allocate:
        case CLR_DBG_Commands::c_Debugging_Stack_SetIP:
        case CLR_DBG_Commands::c_Debugging_Thread_Unwind:
        case CLR_Messaging_Commands::c_Messaging_Query:
        case CLR_Messaging_Commands::c_Messaging_Send:
        case CLR_Messaging_Commands::c_Messaging_Reply:
            return true;
        default:
            return false;
    }
}

//--// endpoint

bool Fail(const char *what, const std::string &detail)
{
    fprintf(stderr, "error: --debug-listen: %s%s\n", what, detail.c_str());
    return false;
}

bool TokenFail(const char *what)
{
    fprintf(stderr, "error: --debug-token-file: %s\n", what);
    return false;
}

// Whether nobody but root and this user can replace path's last component or anything above it: each component
// belongs to root or this user, and each directory is writable by others only if it is sticky. With links false,
// no component may be a symbolic link.
bool IsGuarded(const std::string &path, bool links)
{
    for (std::string at = path;;)
    {
        struct stat st;
        if (lstat(at.c_str(), &st) != 0 || (st.st_uid != 0 && st.st_uid != geteuid()) ||
            !(S_ISDIR(st.st_mode) || (links && S_ISLNK(st.st_mode))) ||
            (S_ISDIR(st.st_mode) && (st.st_mode & 022) != 0 && (st.st_mode & S_ISVTX) == 0))
        {
            return false;
        }

        if (at == "/")
        {
            return true;
        }

        const size_t slash = at.find_last_of('/');
        at = slash == 0 ? "/" : at.substr(0, slash);
    }
}

// The socket's mode protects it only inside a directory nobody else can change. So the directory, after resolving
// symbolic links (real), belongs to this user and only it can write there, and both the path as given and the
// resolved one are guarded (IsGuarded): a link on the way, such as /tmp -> /data/var/tmp, is fine if only root or
// this user can replace it.
bool IsPrivateDirectory(const std::string &dir, std::string &real)
{
    char resolved[PATH_MAX];
    struct stat st;
    if (!IsGuarded(dir, true) || realpath(dir.c_str(), resolved) == nullptr)
    {
        return false;
    }

    real = resolved;
    return IsGuarded(real, false) && lstat(real.c_str(), &st) == 0 && st.st_uid == geteuid() && (st.st_mode & 022) == 0;
}

void Wipe(uint8_t *data, size_t size)
{
    volatile uint8_t *p = data;
    while (size-- > 0)
    {
        *p++ = 0;
    }
}

// Sets the token TCP clients authenticate with: a regular file of this user that no one else can read or write, in a
// directory only this user can write (IsPrivateDirectory, as for the socket), holding 1 to WP_AUTH_TOKEN_MAX_LENGTH
// bytes (one trailing newline is not part of it).
bool LoadToken(const std::string &path)
{
    const size_t slash = path.find_last_of('/');
    std::string dir;
    if (path.size() < 2 || path[0] != '/' || slash == path.size() - 1 ||
        !IsPrivateDirectory(slash == 0 ? "/" : path.substr(0, slash), dir))
    {
        return TokenFail("must be an absolute path in a directory that belongs to this user and only it can write");
    }

    // O_NONBLOCK: a FIFO must not block the start; fstat on the opened file, so what is checked is what is read
    const std::string file = (dir == "/" ? std::string() : dir) + path.substr(slash); // not "//name"
    const int fd = open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
    {
        return TokenFail(strerror(errno));
    }

    struct stat st;
    uint8_t token[WP_AUTH_TOKEN_MAX_LENGTH + 3];
    ssize_t n = -1;
    const char *problem = nullptr;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        problem = "not a regular file";
    }
    else if (st.st_uid != geteuid() || (st.st_mode & 077) != 0)
    {
        problem = "must belong to this user and be readable by no one else (mode 0600 or 0400)";
    }
    else if ((n = read(fd, token, sizeof(token))) < 0)
    {
        problem = strerror(errno);
    }

    close(fd);
    if (problem == nullptr && n > 0 && token[n - 1] == '\n')
    {
        n -= n > 1 && token[n - 2] == '\r' ? 2 : 1;
    }

    if (problem == nullptr && (n < 1 || n > WP_AUTH_TOKEN_MAX_LENGTH))
    {
        problem = "the token must be 1 to 64 bytes";
    }

    if (problem == nullptr)
    {
        WP_Auth_SetToken(token, (uint32_t)n);
    }

    Wipe(token, sizeof(token));
    return problem == nullptr || TokenFail(problem);
}

bool ListenUnix(const std::string &given)
{
    sockaddr_un addr{};
    const size_t slash = given.find_last_of('/');
    if (given.size() < 2 || given[0] != '/' || given.back() == '/')
    {
        return Fail("unix: needs an absolute path to a socket, got ", given);
    }

    std::string dir;
    if (!IsPrivateDirectory(given.substr(0, slash == 0 ? 1 : slash), dir))
    {
        return Fail(
            "the socket's directory must belong to this user, be writable by it only, and be reached through "
            "directories and links only root or this user can change: ",
            given.substr(0, slash == 0 ? 1 : slash));
    }

    // bound at the resolved path, the one just checked
    const std::string path = (dir == "/" ? "" : dir) + given.substr(slash);
    if (path.size() >= sizeof(addr.sun_path))
    {
        return Fail("unix: the resolved path must be shorter than ", std::to_string(sizeof(addr.sun_path)) + " bytes");
    }

    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    struct stat st;
    if (lstat(path.c_str(), &st) == 0)
    {
        // a socket left by an earlier run of this user is removed; a live one, or anything else, is left alone
        bool stale = false;
        if (S_ISSOCK(st.st_mode) && st.st_uid == geteuid())
        {
            const int probe = socket(AF_UNIX, SOCK_STREAM, 0);
            stale = probe >= 0 && connect(probe, (sockaddr *)&addr, sizeof(addr)) != 0 && errno == ECONNREFUSED;
            if (probe >= 0)
            {
                close(probe);
            }
        }

        if (!stale || unlink(path.c_str()) != 0)
        {
            return Fail("the path is in use, or is not a stale socket of this user: ", path);
        }
    }

    s_listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s_listenFd < 0)
    {
        return Fail("socket: ", strerror(errno));
    }

    const mode_t oldMask = umask(0177); // created 0600, with no window in which it is wider
    const int bound = bind(s_listenFd, (sockaddr *)&addr, sizeof(addr));
    umask(oldMask);
    if (bound != 0)
    {
        return Fail("bind: ", strerror(errno));
    }

    s_unixPath = path;

    // Only this user can change the directory, so the path still names the socket just bound.
    if (lstat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) != 0600)
    {
        chmod(path.c_str(), 0600);
    }

    if (lstat(path.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0777) != 0600)
    {
        return Fail("the socket is not mode 0600 after bind: ", path);
    }

    return true;
}

// Close-on-exec, and non-blocking where an accept or a read must never block.
void SetFlags(int fd, bool nonBlocking)
{
    fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);
    if (nonBlocking)
    {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    }
}

// The next pending connection, or -1. A connection reset before it is accepted leaves nothing to accept; a full
// descriptor table is waited out for 100 ms rather than spun on.
int AcceptOne()
{
    const int fd = accept(s_listenFd, nullptr, nullptr);
    if (fd >= 0)
    {
        SetFlags(fd, true);
    }
    else if (errno == EMFILE || errno == ENFILE)
    {
        pollfd pfd = {s_stopPipe[0], POLLIN, 0};
        poll(&pfd, 1, 100);
    }

    return fd;
}

bool ListenTcp(const std::string &spec)
{
    const size_t colon = spec.rfind(':');
    const std::string host = colon == std::string::npos ? "127.0.0.1" : spec.substr(0, colon);
    const std::string port = colon == std::string::npos ? spec : spec.substr(colon + 1);

    char *end = nullptr;
    const long portNumber = strtol(port.c_str(), &end, 10);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (port.empty() || *end != '\0' || portNumber < 1 || portNumber > 65535 ||
        inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    {
        return Fail("expected unix:/path or [IPv4 address:]port, got ", spec);
    }

    addr.sin_port = htons((uint16_t)portNumber);

    if ((ntohl(addr.sin_addr.s_addr) >> 24) != 127)
    {
        const char *allow = getenv("NANOCLR_DEBUG_ALLOW_REMOTE");
        if (allow == nullptr || strcmp(allow, "1") != 0)
        {
            return Fail("not a loopback address (needs --debug-allow-remote): ", host);
        }

        // the token (loaded before this) is the only protection a network listener has
        if (WP_Auth_HasToken())
        {
            fprintf(
                stderr,
                "warning: the debugger listens on %s; the token, sent in clear, is all that stops anyone who can "
                "reach it from controlling this process\n",
                spec.c_str());
        }
        else
        {
            fprintf(
                stderr,
                "warning: the debugger listens on %s with no authentication: anyone who can reach it controls this "
                "process\n",
                spec.c_str());
        }
    }

    s_listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listenFd < 0)
    {
        return Fail("socket: ", strerror(errno));
    }

    const int one = 1;
    setsockopt(s_listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    if (bind(s_listenFd, (sockaddr *)&addr, sizeof(addr)) != 0)
    {
        return Fail("bind: ", strerror(errno));
    }

    return true;
}

//--// reader thread

// Reads one connection's packets until it ends, the client misbehaves or the transport stops.
// Returns false when the transport is stopping.
bool ReadClient(int fd, uint32_t client)
{
    WP_Packet header;
    size_t have = 0;
    std::unique_ptr<uint8_t[]> payload;

    for (;;)
    {
        pollfd fds[3] = {{fd, POLLIN, 0}, {s_stopPipe[0], POLLIN, 0}, {s_listenFd, POLLIN, 0}};
        if (poll(fds, 3, -1) < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return true;
        }

        if (fds[1].revents != 0)
        {
            return false;
        }

        if (fds[2].revents != 0)
        {
            // one client at a time: a second one is closed at once rather than left waiting
            const int other = AcceptOne();
            if (other >= 0)
            {
                close(other);
            }
        }

        if (fds[0].revents == 0)
        {
            continue;
        }

        uint8_t *dst;
        size_t want;
        if (!payload)
        {
            dst = (uint8_t *)&header + have;
            want = sizeof(header) - have;
        }
        else
        {
            dst = payload.get() + have;
            want = header.m_size - have;
        }

        const ssize_t n = recv(fd, dst, want, 0);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
        {
            return true;
        }

        if (n < 0)
        {
            continue;
        }

        have += (size_t)n;

        if (!payload && have == sizeof(header))
        {
            WP_Message msg;
            msg.m_header = header;
            msg.m_payload = nullptr;
            if ((memcmp(header.m_signature, MARKER_PACKET_V1, sizeof(header.m_signature)) != 0 &&
                 memcmp(header.m_signature, MARKER_DEBUGGER_V1, sizeof(header.m_signature)) != 0) ||
                !WP_Message_VerifyHeader(&msg))
            {
                // a stream never loses bytes, so a bad header means a client to drop, not a packet to skip
                return true;
            }

            // zero-padded: handlers cast the payload to fixed-size structs without checking its length
            payload.reset(new uint8_t[WP_PACKET_SIZE]());
            have = 0;
        }

        if (payload && have == header.m_size)
        {
            WP_Message msg;
            msg.m_header = header;
            msg.m_payload = payload.get();
            if (!WP_Message_VerifyPayload(&msg))
            {
                return true;
            }

            {
                std::unique_lock<std::mutex> lock(s_mutex);
                s_changed.wait(lock, [] { return s_queue.size() < c_queueCapacity || !s_started; });
                if (!s_started)
                {
                    return false;
                }

                s_queue.push_back(Item{header, std::move(payload), client, false});
            }

            Events_Set(SYSTEM_EVENT_FLAG_DEBUGGER_ACTIVITY);
            have = 0;
        }
    }
}

// Closes a client that connects during the hold-off after too many wrong tokens, saying so. False otherwise.
bool RefusedForHoldOff(int fd)
{
    if (NowMs() >= s_holdOffUntilMs.load())
    {
        return false;
    }

    fprintf(stderr, "debugger: client refused (hold-off)\n");
    close(fd);
    return true;
}

void ReaderMain()
{
    for (;;)
    {
        pollfd fds[2] = {{s_listenFd, POLLIN, 0}, {s_stopPipe[0], POLLIN, 0}};
        if (poll(fds, 2, -1) < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            fprintf(stderr, "debugger: poll failed: %s\n", strerror(errno));
            return;
        }

        if (fds[1].revents != 0)
        {
            return;
        }

        const int fd = AcceptOne();
        if (fd < 0)
        {
            continue;
        }

        if (RefusedForHoldOff(fd))
        {
            continue;
        }

        uint32_t client;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            client = ++s_client;
            s_clientFd = fd;
            s_state = ClientState::Connected;
        }

        if (s_unixPath.empty())
        {
            const int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }

        printf("Debugger connected.\n");
        fflush(stdout);

        const bool running = ReadClient(fd, client);

        {
            std::unique_lock<std::mutex> lock(s_mutex);
            s_state = ClientState::Closing;
            s_queue.push_back(Item{{}, nullptr, client, true});
        }

        Events_Set(SYSTEM_EVENT_FLAG_DEBUGGER_ACTIVITY);

        if (!running)
        {
            return;
        }

        // The CLR thread closes the socket, so its number is never reused while that thread may still send on it.
        // Until then a new client is refused, as above.
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lock(s_mutex);
                if (s_changed.wait_for(lock, std::chrono::milliseconds(100), [] {
                        return s_state == ClientState::None || !s_started;
                    }))
                {
                    if (!s_started)
                    {
                        return;
                    }

                    break;
                }
            }

            pollfd pfd = {s_listenFd, POLLIN, 0};
            if (poll(&pfd, 1, 0) > 0)
            {
                const int other = AcceptOne();
                if (other >= 0 && !RefusedForHoldOff(other))
                {
                    close(other);
                }
            }
        }
    }
}

//--// sending (CLR thread)

void DropClient()
{
    // the reader sees end of stream and queues the disconnect, which closes the socket on this thread
    s_sendFailed = true;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_state == ClientState::Connected)
    {
        shutdown(s_clientFd, SHUT_RDWR);
    }
}

int ClientFd()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_state == ClientState::Connected && !s_sendFailed ? s_clientFd : -1;
}

// Sends what it can without blocking. False if the client failed.
bool SendSome(int fd)
{
    while (!s_output.empty())
    {
        const ssize_t n = send(fd, s_output.data(), s_output.size(), MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return errno == EAGAIN || errno == EWOULDBLOCK;
        }

        s_output.erase(s_output.begin(), s_output.begin() + n);
    }

    return true;
}

// Sends everything queued, waiting up to c_replyTimeoutMs. False, with the client dropped, on failure or timeout.
bool SendAll(int fd)
{
    const uint64_t deadline = NowMs() + c_replyTimeoutMs;

    for (;;)
    {
        if (!SendSome(fd))
        {
            break;
        }

        if (s_output.empty())
        {
            return true;
        }

        const uint64_t now = NowMs();
        if (now >= deadline)
        {
            break;
        }

        pollfd pfd = {fd, POLLOUT, 0};
        poll(&pfd, 1, (int)(deadline - now));
    }

    fprintf(stderr, "debugger: the client stopped reading; dropping it\n");
    DropClient();
    return false;
}

//--// disconnect (CLR thread)

void EndSession(uint32_t client)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (client != s_client || s_state != ClientState::Closing)
        {
            return;
        }

        close(s_clientFd);
        s_clientFd = -1;
        s_state = ClientState::None;

        // packets the client sent before it left are not dispatched
        for (auto it = s_queue.begin(); it != s_queue.end();)
        {
            it = it->client == client ? s_queue.erase(it) : it + 1;
        }
    }

    s_changed.notify_all();
    s_output.clear();
    s_sendFailed = false;

    if (s_droppedMessages != 0)
    {
        fprintf(stderr, "debugger: %llu output messages were dropped\n", (unsigned long long)s_droppedMessages);
        s_droppedMessages = 0;
    }

    printf("Debugger disconnected.\n");
    fflush(stdout);

    // A program the debugger stopped must not stay stopped without it: drop its breakpoints and conditions, as
    // Mono's agent does when the debugger detaches. The exception is --wait-for-debugger before the program has
    // started: a client that only looked (a device scan, a probe) must not start it.
    if (g_CLR_DBG_Debugger != nullptr)
    {
        g_CLR_RT_ExecutionEngine.InstallBreakpoints(nullptr, 0);

        for (const uint32_t pid : s_suspended)
        {
            CLR_RT_Thread *th = CLR_DBG_Debugger::GetThreadFromPid((CLR_INT32)pid);
            if (th != nullptr)
            {
                th->Resume();
            }
        }
    }

    s_suspended.clear();
    PosixDebugger_InvalidateHandles();

    int conditions =
        CLR_RT_ExecutionEngine::c_fDebugger_Enabled | CLR_RT_ExecutionEngine::c_fDebugger_SourceLevelDebugging |
        CLR_RT_ExecutionEngine::c_fDebugger_PauseTimers | CLR_RT_ExecutionEngine::c_fDebugger_NoCompaction |
        CLR_RT_ExecutionEngine::c_fDebugger_BreakpointsDisabled;
    if (!(s_waitForDebugger && CLR_EE_DBG_IS_MASK(StateInitialize, StateMask)))
    {
        conditions |= CLR_RT_ExecutionEngine::c_fDebugger_Stopped;
    }

    g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions = g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions & ~conditions;
}

// After a Monitor_Authenticate that needed a token. WireProtocol_Auth.c counts wrong tokens per session, and a new
// connection starts a new session, so this count survives reconnecting: c_maxAuthFailures wrong tokens in a row, over
// any number of connections, drop the client and hold off new ones (WP_Transport_DropClient). A success also does
// what the client's Ping did not do before it (ProcessQueue): enable the debugger.
void CountAuthentication(bool ok)
{
    if (ok)
    {
        s_authFailures = 0;
        g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions =
            g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions | CLR_RT_ExecutionEngine::c_fDebugger_Enabled;
        return;
    }

    if (++s_authFailures >= c_maxAuthFailures)
    {
        s_authFailures = 0;
        WP_Transport_DropClient();
    }
}

// After a packet is dispatched: a debugger has attached once the session is authenticated (always, when no token is
// required) and it has sent a request other than a Ping, which a probe or a device scan sends too, or released the
// program --wait-for-debugger holds, which a Ping without Monitor_Ping_c_Ping_DbgFlag_Stop does when no token is
// required.
void MarkAttached(uint32_t cmd, bool request, bool released)
{
    if (!WP_Auth_IsAuthenticated() || !(released || (request && cmd != CLR_DBG_Commands_c_Monitor_Ping)))
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_attached)
        {
            return;
        }

        s_attached = true;
    }

    s_changed.notify_all();
}

// --debug-attach-timeout: ends the process if no debugger has attached in time. The program is still held before its
// assemblies load (--wait-for-debugger), so nothing of it has run that an exit could interrupt.
void WatchdogMain(uint64_t timeoutMs)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    std::unique_lock<std::mutex> lock(s_mutex);
    if (s_changed.wait_until(lock, deadline, [] { return s_attached || !s_started; }))
    {
        return;
    }

    // not under the mutex: a stalled stderr pipe must not block the reader and the CLR thread too
    lock.unlock();
    fprintf(stderr, "debugger: no debugger attached within %llu s; exiting\n", (unsigned long long)(timeoutMs / 1000));
    fflush(stderr);
    _exit(1);
}

} // namespace

//--// transport entry points

bool PosixDebugger_Start(bool waitForDebugger)
{
    s_clrThread = pthread_self();
    s_waitForDebugger = waitForDebugger;
    const char *trace = getenv("NANOCLR_DEBUG_TRACE");
    s_trace = trace != nullptr && strcmp(trace, "1") == 0;

    const char *spec = getenv("NANOCLR_DEBUG_LISTEN");
    if (spec == nullptr || *spec == '\0')
    {
        return true;
    }

    const std::string endpoint(spec);
    const bool unixSocket = endpoint.rfind("unix:", 0) == 0;
    const char *tokenFile = getenv("NANOCLR_DEBUG_TOKEN_FILE");
    const bool hasTokenFile = tokenFile != nullptr && *tokenFile != '\0';
    if (hasTokenFile && (unixSocket || !LoadToken(tokenFile)))
    {
        if (unixSocket)
        {
            TokenFail("applies to a TCP endpoint; the Unix socket's file mode already decides who connects");
        }

        return false;
    }

    const bool listening = unixSocket ? ListenUnix(endpoint.substr(5)) : ListenTcp(endpoint);
    const bool ok = listening && (listen(s_listenFd, 1) == 0 || Fail("listen: ", strerror(errno))) &&
                    (pipe(s_stopPipe) == 0 || Fail("pipe: ", strerror(errno)));
    if (!ok)
    {
        PosixDebugger_Stop();
        return false;
    }

    SetFlags(s_listenFd, true);
    SetFlags(s_stopPipe[0], false);
    SetFlags(s_stopPipe[1], false);

    if (MSG_NOSIGNAL == 0)
    {
        signal(SIGPIPE, SIG_IGN); // a send to a closed client must not end the process
    }

    s_started = true;
    s_reader = std::thread(ReaderMain);

    // main.cpp has checked it: 1 to 86400 seconds, with --wait-for-debugger
    const char *attachTimeout = getenv("NANOCLR_DEBUG_ATTACH_TIMEOUT");
    if (attachTimeout != nullptr && *attachTimeout != '\0')
    {
        s_watchdog = std::thread(WatchdogMain, (uint64_t)strtoul(attachTimeout, nullptr, 10) * 1000);
    }

    printf("Debugger listening on %s%s\n", spec, hasTokenFile ? " (token required)" : "");
    fflush(stdout);
    return true;
}

// Monitor_Authenticate after too many wrong tokens: the reply goes out, then the client is dropped and no other is
// accepted for c_dropHoldOffMs.
extern "C" void WP_Transport_DropClient(void)
{
    if (!s_started || !OnClrThread())
    {
        return;
    }

    s_holdOffUntilMs.store(NowMs() + c_dropHoldOffMs);
    const int fd = ClientFd();
    if (fd >= 0 && SendAll(fd))
    {
        DropClient();
    }
}

void PosixDebugger_Stop()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_started = false;
    }

    s_changed.notify_all();
    if (s_stopPipe[1] >= 0)
    {
        (void)!write(s_stopPipe[1], "x", 1);
    }

    if (s_reader.joinable())
    {
        s_reader.join();
    }

    if (s_watchdog.joinable())
    {
        s_watchdog.join();
    }

    if (s_clientFd >= 0)
    {
        close(s_clientFd);
        s_clientFd = -1;
    }

    if (s_listenFd >= 0)
    {
        close(s_listenFd);
        s_listenFd = -1;
    }

    if (!s_unixPath.empty())
    {
        unlink(s_unixPath.c_str());
        s_unixPath.clear();
    }

    for (int &fd : s_stopPipe)
    {
        if (fd >= 0)
        {
            close(fd);
            fd = -1;
        }
    }

    s_queue.clear();
    s_state = ClientState::None;
}

void PosixDebugger_ProcessQueue()
{
    if (!s_started || !OnClrThread())
    {
        return;
    }

    if (!s_output.empty())
    {
        const int fd = ClientFd();
        if (fd >= 0 && !SendSome(fd))
        {
            DropClient();
        }
    }

    // After a reboot request, the rest waits for the restarted CLR (the queue outlives it).
    while (!CLR_EE_DBG_IS(RebootPending))
    {
        Item item;
        bool current;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            // while the debugger is being re-created, packets wait for it
            if (s_queue.empty() || (g_CLR_DBG_Debugger == nullptr && !s_queue.front().disconnect))
            {
                break;
            }

            item = std::move(s_queue.front());
            s_queue.pop_front();
            current = item.client == s_client && s_state == ClientState::Connected;
        }

        s_changed.notify_all();

        if (item.disconnect)
        {
            EndSession(item.client);
            continue;
        }

        // nothing more from a client being dropped (a reply it can't take, too many wrong tokens), even if it queued
        // more before the reader saw the end of its connection
        if (!current || s_sendFailed)
        {
            continue;
        }

        // A new connection is a new session: it authenticates again. Only TCP is a network session; the Unix socket's
        // file mode already limits who connects.
        if (item.client != s_authClient)
        {
            s_authClient = item.client;
            WP_Auth_SessionChanged(s_unixPath.empty());
        }

        WP_Message msg;
        msg.m_header = item.header;
        msg.m_payload = item.payload.get();
        Trace("in", msg.m_header, msg.m_payload);

        if (IsRefused(msg.m_header.m_cmd))
        {
            fprintf(stderr, "debugger: refused command 0x%08X\n", (unsigned)msg.m_header.m_cmd);
            if ((msg.m_header.m_flags & WP_Flags_c_Reply) == 0)
            {
                WP_ReplyToCommand(&msg, false, false, nullptr, 0);
            }

            continue;
        }

        const bool request = (msg.m_header.m_flags & WP_Flags_c_Reply) == 0;
        const bool authenticated = WP_Auth_IsAuthenticated();

        // threads the debugger suspends are resumed when it leaves (EndSession); a session that is not
        // authenticated has its suspend refused, so it must not make the leave resume a thread the program suspended
        if (request && authenticated)
        {
            const uint32_t pid = *(const uint32_t *)msg.m_payload;
            if (msg.m_header.m_cmd == CLR_DBG_Commands::c_Debugging_Thread_Suspend)
            {
                s_suspended.push_back(pid);
            }
            else if (msg.m_header.m_cmd == CLR_DBG_Commands::c_Debugging_Thread_Resume)
            {
                s_suspended.erase(std::remove(s_suspended.begin(), s_suspended.end(), pid), s_suspended.end());
            }
        }

        // Ping is answered before authentication, but must not change the conditions then: it would start a program
        // held by --wait-for-debugger, or turn on forwarding the program's output (Enabled). That goes for a Ping sent
        // as a reply too, which Monitor_Ping also acts on.
        const int keep = CLR_RT_ExecutionEngine::c_fDebugger_Stopped | CLR_RT_ExecutionEngine::c_fDebugger_Enabled;
        const int before = g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions & keep;

        WP_App_ProcessPayload(&msg);

        if (!authenticated && msg.m_header.m_cmd == CLR_DBG_Commands_c_Monitor_Ping)
        {
            g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions =
                (g_CLR_RT_ExecutionEngine.m_iDebugger_Conditions & ~keep) | before;
        }

        if (request && msg.m_header.m_cmd == CLR_DBG_Commands_c_Monitor_Authenticate && WP_Auth_IsRequired())
        {
            CountAuthentication(WP_Auth_IsAuthenticated());
        }

        const bool released = (before & CLR_RT_ExecutionEngine::c_fDebugger_Stopped) != 0 && CLR_EE_DBG_IS_NOT(Stopped);
        MarkAttached(msg.m_header.m_cmd, request, released);
    }
}

void PosixDebugger_ClrStarted()
{
    s_suspended.clear();
}

void PosixDebugger_ForwardOutput(const char *text, size_t len)
{
    if (!s_started || s_inForward || !OnClrThread() || !CLR_EE_DBG_IS(Enabled) || CLR_EE_DBG_IS(Quiet) ||
        !WP_Auth_IsAuthenticated())
    {
        return;
    }

    s_inForward = true;
    while (len > 0)
    {
        uint32_t chunk = (uint32_t)(len < WP_PACKET_SIZE ? len : WP_PACKET_SIZE);
        // not inside a UTF-8 sequence, unless one fills the whole packet
        for (uint32_t cut = chunk; cut < len && cut > 0; cut--)
        {
            if (((uint8_t)text[cut] & 0xC0) != 0x80)
            {
                chunk = cut;
                break;
            }
        }

        WP_PrepareAndSendProtocolMessage(
            CLR_DBG_Commands_c_Monitor_Message,
            chunk,
            (uint8_t *)text,
            WP_Flags_c_NonCritical | WP_Flags_c_NoCaching);
        text += chunk;
        len -= chunk;
    }

    s_inForward = false;
}

//--// wire protocol HAL

extern "C"
{
    // Frames arrive through PosixDebugger_ProcessQueue, never through WP_Message_Process.
    void WP_ReceiveBytes(uint8_t **ptr, uint32_t *size)
    {
        (void)ptr;
        (void)size;
    }

    void WP_Message_PrepareReception_Platform()
    {
    }

    void WP_CheckAvailableIncomingData()
    {
    }

    // CLR thread only: replies and events wait up to c_replyTimeoutMs to be sent; Monitor_Message text is dropped
    // instead when the client has fallen behind, so a slow tunnel never stalls the program.
    uint8_t WP_TransmitMessage(WP_Message *message)
    {
        if (!s_started || !OnClrThread())
        {
            return false;
        }

        const int fd = ClientFd();
        if (fd < 0)
        {
            return false;
        }

        const uint32_t size = message->m_header.m_size;
        const bool isText = message->m_header.m_cmd == CLR_DBG_Commands_c_Monitor_Message &&
                            (message->m_header.m_flags & WP_Flags_c_Reply) == 0;

        if (isText && s_output.size() + sizeof(message->m_header) + size > c_outputCapacity)
        {
            s_droppedMessages++;
            return false;
        }

        Trace("out", message->m_header, message->m_payload);

        const uint8_t *header = (const uint8_t *)&message->m_header;
        s_output.insert(s_output.end(), header, header + sizeof(message->m_header));
        if (size != 0 && message->m_payload != nullptr)
        {
            s_output.insert(s_output.end(), message->m_payload, message->m_payload + size);
        }

        if (isText)
        {
            if (!SendSome(fd))
            {
                DropClient();
                return false;
            }

            return true;
        }

        return SendAll(fd);
    }

    // The socket, the reader and the queue outlive a ClrOnly reboot, which uninitializes and re-initializes the
    // debugger port; only PosixDebugger_Stop closes them.
    bool DebuggerPort_Initialize(COM_HANDLE comPortNum)
    {
        (void)comPortNum;
        return s_started;
    }

    bool DebuggerPort_Uninitialize(COM_HANDLE comPortNum)
    {
        (void)comPortNum;
        return true;
    }

    int nanoBooter_GetTargetInfo(TargetInfo *targetInfo)
    {
        memset(targetInfo, 0, sizeof(*targetInfo));

        targetInfo->ClrVersion.usMajor = VERSION_MAJOR;
        targetInfo->ClrVersion.usMinor = VERSION_MINOR;
        targetInfo->ClrVersion.usBuild = VERSION_BUILD;
        targetInfo->ClrVersion.usRevision = VERSION_REVISION;

        utsname host;
        if (uname(&host) == 0)
        {
            snprintf(
                (char *)targetInfo->InfoString,
                sizeof(targetInfo->InfoString),
                "%s on %s %s %s",
                OEMSYSTEMINFOSTRING,
                host.sysname,
                host.release,
                host.machine);
        }
        else
        {
            hal_strcpy_s((char *)targetInfo->InfoString, sizeof(targetInfo->InfoString), OEMSYSTEMINFOSTRING);
        }

        hal_strcpy_s((char *)targetInfo->TargetName, sizeof(targetInfo->TargetName), TARGETNAMESTRING);
        hal_strcpy_s((char *)targetInfo->PlatformName, sizeof(targetInfo->PlatformName), PLATFORMNAMESTRING);
        hal_strcpy_s((char *)targetInfo->PlatformInfoString, sizeof(targetInfo->PlatformInfoString), TARGETINFOSTRING);

        return true;
    }
}
