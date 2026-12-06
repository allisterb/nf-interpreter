//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// Test harness / standalone runner for nanoFramework.nanoCLR.dylib / .so.
// Calls through the public exported API — no direct CLR symbols.
//
// Usage:
//   nanoFramework.nanoCLR.test [--ca-bundle path] [--gc-profile batch|interactive|lowlatency]
//                              [--debug-listen unix:/path|[addr:]port [--debug-allow-remote]
//                               [--debug-token-file path] [--wait-for-debugger [--debug-attach-timeout seconds]]
//                               [--debug-after-exit] [--deploy-size MiB]] [--assemblies] file1.pe [file2.pe ...]
//
// --gc-profile sets NANOCLR_GC_PROFILE and needs a NANO_POSIX_GC_INCREMENTAL=ON build.
// The debugger flags need a NANO_POSIX_ENABLE_DEBUGGER=ON build. --debug-listen opens the debugger endpoint: a
// Unix-domain socket (mode 0600, in a directory only this user can write) or a TCP port on 127.0.0.1, or on addr,
// which must be a loopback address unless --debug-allow-remote is given. Whoever connects controls this process. On
// TCP, --debug-token-file (a file only its owner can read, in a directory only it can write, holding 1 to 64 bytes)
// makes a client authenticate with that token (Monitor_Authenticate) before any other command; without it, any
// local process that can reach the port is accepted. --wait-for-debugger stops before Main until a debugger resumes
// the program; with --debug-attach-timeout, the run ends (exit 1) if no debugger has attached by then (authenticated
// when a token is required, then sent a command other than Ping or released the program).
// --debug-after-exit keeps serving the debugger after the program ends. --deploy-size sets the RAM region a
// debugger deploys assemblies into (default 16 MiB); a ClrOnly reboot loads them, replacing the command line's of the
// same name.
//
// All positional arguments (and arguments after --assemblies) that end in
// .pe are treated as managed assembly files to load before running the CLR.
// The CLR resolves references and executes the entry-point assembly.
// Assemblies must be provided in dependency order (mscorlib.pe first).

#include <cstring>
#include <strings.h>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <vector>
#include <string>

#include "nanoCLR_native.h"

namespace
{
void PrintBanner()
{
    std::cout << ".NET nanoFramework nanoCLR " << NANOCLR_PLATFORM_NAME << " v" << NANOCLR_POSIX_VERSION_STRING << "\n";
    std::cout << "Copyright (c) .NET Foundation and Contributors\n\n";
}

// Read a file into a byte vector. Returns false on error.
bool ReadFile(const char *path, std::vector<uint8_t> &out)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open())
    {
        std::cerr << "error: cannot open '" << path << "'\n";
        return false;
    }

    auto size = in.tellg();
    if (size <= 0)
    {
        std::cerr << "error: empty file '" << path << "'\n";
        return false;
    }

    in.seekg(0);
    out.resize(static_cast<size_t>(size));
    const auto bytesToRead = static_cast<std::streamsize>(out.size());
    if (!in.read(reinterpret_cast<char *>(out.data()), bytesToRead))
    {
        std::cerr << "error: failed to read '" << path << "'\n";
        return false;
    }

    return true;
}

// Convert a narrow (ASCII) path to a char16_t string.
// char16_t matches the 2-byte UTF-16 LE units that nanoCLR_LoadAssembly expects
// (same layout as CharSet.Unicode marshalling from the C# host).
std::u16string ToChar16(const char *s)
{
    return std::u16string(s, s + std::strlen(s));
}

#if defined(NANOCLR_GC_INCREMENTAL)
// The NANOCLR_GC_PROFILE names (c_profileNames in GarbageCollector_Incremental.cpp), case-insensitive as there.
bool IsGcProfile(const char *s)
{
    for (const char *name : {"batch", "interactive", "lowlatency"})
    {
        if (strcasecmp(s, name) == 0)
            return true;
    }
    return false;
}
#endif

} // namespace

int main(int argc, char **argv)
{
    PrintBanner();

    // ── Collect .pe paths from command line ──────────────────────────────────
    // Accepts:  [--assemblies] file.pe file2.pe ...
    // The --assemblies flag is accepted but not required (mirrors nanoclr CLI).
    std::vector<std::string> peFiles;
    const char *caBundlePath = nullptr;
    const char *gcProfile = nullptr;
#if defined(NANOCLR_POSIX_DEBUGGER)
    const char *debugListen = nullptr;
    bool debugAllowRemote = false;
    bool waitForDebugger = false;
    bool debugAfterExit = false;
    const char *deploySize = nullptr;
    const char *debugTokenFile = nullptr;
    const char *debugAttachTimeout = nullptr;
#endif

    for (int i = 1; i < argc; i++)
    {
#if defined(NANOCLR_POSIX_DEBUGGER)
        if (std::strcmp(argv[i], "--debug-attach-timeout") == 0)
        {
            char *end = nullptr;
            const long seconds = i + 1 < argc ? std::strtol(argv[i + 1], &end, 10) : 0;
            if (debugAttachTimeout != nullptr || i + 1 >= argc || *end != '\0' || seconds < 1 || seconds > 86400)
            {
                std::cerr << "error: --debug-attach-timeout requires a time in seconds from 1 to 86400, once\n";
                return 1;
            }
            debugAttachTimeout = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--debug-token-file") == 0)
        {
            if (debugTokenFile != nullptr || i + 1 >= argc || argv[i + 1][0] != '/')
            {
                std::cerr << "error: --debug-token-file requires one absolute path, once\n";
                return 1;
            }
            debugTokenFile = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--deploy-size") == 0)
        {
            char *end = nullptr;
            const long mib = i + 1 < argc ? std::strtol(argv[i + 1], &end, 10) : 0;
            if (deploySize != nullptr || i + 1 >= argc || *end != '\0' || mib < 1 || mib > 256)
            {
                std::cerr << "error: --deploy-size requires a size in MiB from 1 to 256, once\n";
                return 1;
            }
            deploySize = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--debug-listen") == 0)
        {
            if (debugListen != nullptr || i + 1 >= argc || argv[i + 1][0] == '\0' ||
                std::strncmp(argv[i + 1], "--", 2) == 0)
            {
                std::cerr << "error: --debug-listen requires one endpoint (unix:/path or [addr:]port), once\n";
                return 1;
            }
            debugListen = argv[++i];
            continue;
        }
        if (std::strcmp(argv[i], "--debug-allow-remote") == 0)
        {
            debugAllowRemote = true;
            continue;
        }
        if (std::strcmp(argv[i], "--wait-for-debugger") == 0)
        {
            waitForDebugger = true;
            continue;
        }
        if (std::strcmp(argv[i], "--debug-after-exit") == 0)
        {
            debugAfterExit = true;
            continue;
        }
#endif
        if (std::strcmp(argv[i], "--ca-bundle") == 0)
        {
#if NANOCLR_USE_HOST_OS_SOCKETS
            if (caBundlePath != nullptr || i + 1 >= argc || argv[i + 1][0] == '\0' ||
                std::strncmp(argv[i + 1], "--", 2) == 0)
            {
                std::cerr << "error: --ca-bundle requires one nonempty CA file path and may only be specified once\n";
                return 1;
            }
            caBundlePath = argv[++i];
            continue;
#else
            std::cerr << "error: --ca-bundle requires the POSIX networking backend\n";
            return 1;
#endif
        }
        if (std::strcmp(argv[i], "--gc-profile") == 0)
        {
#if defined(NANOCLR_GC_INCREMENTAL)
            if (gcProfile != nullptr || i + 1 >= argc || !IsGcProfile(argv[i + 1]))
            {
                std::cerr << "error: --gc-profile requires one of batch, interactive or lowlatency, once\n";
                return 1;
            }
            gcProfile = argv[++i];
            continue;
#else
            std::cerr << "error: --gc-profile requires a build with NANO_POSIX_GC_INCREMENTAL=ON\n";
            return 1;
#endif
        }
        if (std::strcmp(argv[i], "--assemblies") == 0)
            continue; // skip the flag itself

        std::string arg(argv[i]);
        if (arg.size() < 3 || arg.compare(arg.size() - 3, 3, ".pe") != 0)
        {
            std::cerr << "error: unexpected argument '" << arg << "' (expected a .pe file)\n";
            return 1;
        }

        peFiles.push_back(arg);
    }

    if (caBundlePath != nullptr && setenv("NANOCLR_CA_BUNDLE", caBundlePath, 1) != 0)
    {
        std::cerr << "error: cannot configure CA bundle: " << std::strerror(errno) << "\n";
        return 1;
    }

    // Read by the incremental GC build at startup; overrides NANOCLR_GC_PROFILE.
    if (gcProfile != nullptr && setenv("NANOCLR_GC_PROFILE", gcProfile, 1) != 0)
    {
        std::cerr << "error: cannot set the GC profile: " << std::strerror(errno) << "\n";
        return 1;
    }

#if defined(NANOCLR_POSIX_DEBUGGER)
    if ((debugAllowRemote || waitForDebugger || debugAfterExit || deploySize != nullptr || debugTokenFile != nullptr) &&
        debugListen == nullptr)
    {
        std::cerr << "error: --debug-allow-remote, --debug-token-file, --wait-for-debugger, --debug-after-exit and "
                     "--deploy-size need --debug-listen\n";
        return 1;
    }

    if (debugAttachTimeout != nullptr && !waitForDebugger)
    {
        std::cerr << "error: --debug-attach-timeout needs --wait-for-debugger\n";
        return 1;
    }

    // Read by the debugger transport and the deployment region at startup. Only these flags open an endpoint, never
    // the inherited environment.
    const int listenSet =
        debugListen != nullptr ? setenv("NANOCLR_DEBUG_LISTEN", debugListen, 1) : unsetenv("NANOCLR_DEBUG_LISTEN");
    const int remoteSet =
        debugAllowRemote ? setenv("NANOCLR_DEBUG_ALLOW_REMOTE", "1", 1) : unsetenv("NANOCLR_DEBUG_ALLOW_REMOTE");
    const int deploySet = deploySize != nullptr
                              ? setenv("NANOCLR_DEPLOY_SIZE", std::to_string(std::atol(deploySize) << 20).c_str(), 1)
                              : unsetenv("NANOCLR_DEPLOY_SIZE");
    const int tokenSet = debugTokenFile != nullptr ? setenv("NANOCLR_DEBUG_TOKEN_FILE", debugTokenFile, 1)
                                                   : unsetenv("NANOCLR_DEBUG_TOKEN_FILE");
    const int attachSet = debugAttachTimeout != nullptr ? setenv("NANOCLR_DEBUG_ATTACH_TIMEOUT", debugAttachTimeout, 1)
                                                        : unsetenv("NANOCLR_DEBUG_ATTACH_TIMEOUT");
    if (listenSet != 0 || remoteSet != 0 || deploySet != 0 || tokenSet != 0 || attachSet != 0)
    {
        std::cerr << "error: cannot configure the debugger: " << std::strerror(errno) << "\n";
        return 1;
    }
#endif

    // ── Load assemblies into the CLR before starting ─────────────────────────
    for (const auto &path : peFiles)
    {
        std::vector<uint8_t> data;
        if (!ReadFile(path.c_str(), data))
            return 1;

        std::u16string wname = ToChar16(path.c_str());
        int hr = nanoCLR_LoadAssembly(wname.c_str(), data.data(), data.size());
        if (hr != 0)
        {
            std::cerr << "error: failed to load '" << path << "' (hr=0x" << std::hex << hr << ")\n";
            if (data.size() >= 6 && std::memcmp(data.data(), "NFMRK1", 6) == 0)
            {
                std::cerr << "error: legacy NFMRK1 assembly; this runtime requires NFMRK2.\n"
                          << "Rebuild all managed assemblies with the metadata processor and native "
                             "contracts matching this interpreter branch.\n";
            }
            return 1;
        }

        std::cout << "Loaded: " << path << "\n";
    }

    if (!peFiles.empty())
        std::cout << "\n";

    // ── Run the CLR ──────────────────────────────────────────────────────────
    NANO_CLR_SETTINGS settings{};
    settings.MaxContextSwitches = 50;
#if defined(NANOCLR_POSIX_DEBUGGER)
    settings.WaitForDebugger = waitForDebugger;
    settings.EnterDebuggerLoopAfterExit = debugAfterExit;
#else
    settings.WaitForDebugger = false;
    settings.EnterDebuggerLoopAfterExit = false;
#endif
    settings.PerformGarbageCollection = false;
    settings.PerformHeapCompaction = false;

    return nanoCLR_RunWithStatus(settings);
}
