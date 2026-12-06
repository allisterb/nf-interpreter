# .NET nanoFramework nanoCLR - POSIX Host Target

This target provides a host build of nanoCLR for macOS and Linux at `targets/posix`. It can also be
cross-compiled for QNX 8.0 (x86_64, aarch64) without networking.

## Status

The target is fully functional as a managed-code execution host:

- Produces `nanoFramework.nanoCLR.dylib` (macOS) / `.so` (Linux) and a standalone application runner `nanoFramework.nanoCLR.test`, matching the architecture of the win32 virtual-device target. The `.test` suffix is part of the runner's name, not a separate test suite.
- The full CLR core (`src/CLR/Core/`), CoreLib (`src/CLR/CorLib/`), GC, type system, execution engine, and thread scheduler are compiled and linked.
- Managed PE assemblies are loaded from memory buffers and executed by the CLR.
- All native assemblies from the win32 target that are applicable to a software host are registered (see [Native Assembly Table](#native-assembly-table) below).
- CMake + Ninja builds are configured in GitHub Actions for macOS and Linux.

## Build

### macOS (Apple Silicon)

```bash
cmake -S targets/posix -B build/posix -G Ninja -DNANO_POSIX_ARCH=arm64
cmake --build build/posix
```

### macOS (Intel)

```bash
cmake -S targets/posix -B build/posix -G Ninja -DNANO_POSIX_ARCH=x86_64
cmake --build build/posix
```

### Linux

```bash
cmake -S targets/posix -B build/posix -G Ninja
cmake --build build/posix
```

### QNX 8.0 (cross-compile)

Requires the QNX SDP 8.0 environment (`QNX_HOST`, `QNX_TARGET`, e.g. from `qnxsdp-env.bat` /
`qnxsdp-env.sh`), CMake 3.24+ and Ninja. Use `toolchain-aarch64-qnx.cmake` for aarch64.

```bash
cmake -S targets/posix -B build/posix-qnx-x86_64 -G Ninja -DCMAKE_TOOLCHAIN_FILE=toolchain-x86_64-qnx.cmake
cmake --build build/posix-qnx-x86_64
```

Networking is not available on QNX (`NANO_POSIX_ENABLE_NETWORKING` is `OFF`). On the target the
runner needs `libc++.so.2` from the QNX image. The QNX runtime linker does not expand `$ORIGIN`, so
the runner carries no RPATH: point `LD_LIBRARY_PATH` at the deployed `lib/` directory.

Both macOS and Linux networking statically link the repository-pinned mbedTLS
(currently 3.6.7); no OpenSSL or system mbedTLS development/runtime packages are
required by the runtime. The first configure fetches its sources using Git.
For an existing checkout, pass `-DMBEDTLS_SOURCE=/absolute/path/to/mbedtls`.
macOS additionally links the system SystemConfiguration and CoreFoundation
frameworks. Xcode command-line tools and an accepted Xcode license are required.

Keep the generated `bin/`, `lib/` and `share/` directories together when deploying.
`share/nanoFramework/` contains third-party licenses. No CA bundle is shipped.

### Local networking validation (macOS and Linux)

Run a managed networking application with matching dependency PEs using the
standalone runner; see [Running Managed Applications](#running-managed-applications)
and the [managed loopback example](#managed-loopback-example-macos-linux-or-wsl).
This exercises the native backend, managed CLR scheduling and `System.Net`
marshalling together. There is no separate native networking test executable.

Use a separate build directory for each OS/architecture. On macOS the architecture
defaults to the host. Compare the application's interfaces and gateway with
`ifconfig` and `route -n get default` on macOS; compare DNS with `scutil --dns`.
VPN/split-DNS configurations can contain more servers than the two system-wide
IPv4 addresses exposed by the managed snapshot.

## Configuration Options

`NANO_POSIX_ARCH` *(macOS only)*
- Default: host architecture (`arm64` on Apple Silicon, `x86_64` on Intel)
- Accepted values: `arm64`, `x86_64`
- Has no effect on Linux (CMake uses the host architecture automatically).

`NANO_POSIX_ENABLE_SMOKE`
- Default: `ON`
- Builds the standalone command-line application runner, including its startup banner/version output.

`NANO_POSIX_ENABLE_NETWORKING`
- Default: `ON` on macOS and Linux, `OFF` elsewhere (e.g. QNX)
- Builds the host-OS sockets, DNS and TLS backend and registers `System.Net`. When `OFF`, mbedTLS is
  not fetched and the runner rejects `--ca-bundle`. Turning it on outside macOS and Linux is a
  configure error.

`NANO_POSIX_GC_TIMING`
- Default: `OFF`
- For measurement builds. Prints one line per garbage collection and per heap compaction to the
  debug output (stdout, or the callback set with `nanoCLR_SetDebugPrintCallback`), in order with
  `Debug.WriteLine` output. Durations are in nanoseconds, timed with `ClockCycles()` on QNX and
  `CLOCK_MONOTONIC` elsewhere:

  ```text
  [GCT] clock=ClockCycles ticks_per_sec=2495974759
  [GCT] gc run=12 total_ns=... prepare_ns=... mark_ns=... markweak_ns=... sweep_ns=... ratio_ns=... pressure_ns=... markslow_passes=0 markstack_chunks=1 markstack_entries=16384 markstack_failed=0 markstack_alloc_ns=... used_bytes=... heap_bytes=...
  [GCT] compact run=3 total_ns=... used_bytes=... heap_bytes=...
  ```

  - `run` is the collector's own counter. The native `System.GC.Run(true)`
    (`Run___STATIC__U4__BOOLEAN`) decrements it after collecting, so numbers can repeat.
  - `markslow_passes` counts full-heap rescans after the mark stack ran out of space.
  - `markstack_*` describe the overflow chunks beyond the 128 mark-stack entries on the C stack:
    chunks allocated, their entries (sentinels included), allocation attempts that failed or were
    refused by the host cap, and the time spent allocating.
  - `heap_bytes` is the sum of the heap clusters' payloads, a little less than the heap size.
  - On a `compact` line, `used_bytes` and `heap_bytes` are as of the last collection, which may be
    well before the compaction.
  - On the `gc` line of an incremental cycle's final pause whose sweep continues after the pause,
    `used_bytes` is still the previous collection's; the cycle's `[GCC]` line has the value at the
    end of its sweep.
  - On QNX x86_64, `ClockCycles()` reads the TSC. If the CPUs' TSCs are not synchronised (possible
    under some hypervisors), a thread that moves between CPUs can record a wrapped, huge duration.
    Pin the process to one CPU if that happens.
  - Also prints a `[QNT]` line every 512 thread runs that ended because their quantum timer fired.
    Times are in µs, as median/p99/max over the batch:

    ```text
    [QNT] batch=1 quanta=512 matched=512 deadline=102 short=103 last_emit_us=241 run_us=21026/34755/36760 timer_us=20984/24093/35776 timer_over_us=1049/4093/15776 notice_us=2/13764/15559 boundary_us=3/38/66 gap_us=0/0/241 short_boundary_us=3/30/80 short_gap_us=0/0/0
    ```

    (A stop-the-world, 40 MiB GC probe on a VMware QNX 8 VM, with deadline quanta: `nf_gcbench` run
    `20261113-114626-dq40qnt`.)

    - `run`: the start of `Execute` to the end of the quantum-boundary work.
    - `deadline`: quanta armed for less than 20 ms, because a deadline was due
      (`NANO_POSIX_DEADLINE_QUANTUM`).
    - `timer`: the start of `Execute` to the quantum timer firing: the armed length (20 ms, or less
      with `deadline`) plus the timer thread's wake-up latency.
    - `timer_over`: that wake-up latency alone, the firing past the armed length. Without
      `NANO_POSIX_QNX_TIMER` it includes starting the per-quantum `std::thread`, sleep overshoot,
      and waiting for a CPU at the CLR thread's priority; with it, the kernel timer's expiry and the
      pulse to the receiver thread.
    - `notice`: the timer firing to `Execute` returning. The flag is checked at branches and
      between frames and native calls, not per opcode. So this is the rest of the stretch without
      a check, such as an allocation, including any GC that the allocation triggers.
    - `boundary`: `Execute` returning to the end of `NANOCLR_GC_ON_QUANTUM()` and `ProcessTimer()`.
    - `gap`: the previous run's end to this one's start. It covers work between runs:
      - heap compaction, which runs outside `ScheduleThreads`;
      - this batch's own `[QNT]` and `[ALC]` output, whose time is `last_emit_us` on the next
        `[QNT]` line;
      - idle waiting, when no thread was ready.
    - `short`: all runs in the batch that ended before their quantum. `short_boundary` and
      `short_gap` cover their first 512.
    - `matched` counts quanta whose firing stamp fell inside the run; only those feed `timer`,
      `timer_over` and `notice`. The timer can set the flag just after `Execute` cancelled it (an
      upstream race), so a few short runs may count as expired with a `notice` near 0.
    - `timer` and `notice` are measured across two threads. Unsynchronised TSCs bias them, but
      pinning the process to one CPU puts the timer thread on the CLR thread's CPU, which inflates
      `timer`.
    - A sleeping thread moves to the ready list only in `ProcessTimer()`. While another thread is
      busy, it wakes at the first quantum boundary after its deadline. It normally runs next,
      because the ready list is ordered by execution counter. Its lateness is therefore the rest of
      that `run` plus the gap before its own run, which is usually a `short_gap`. With
      `NANO_POSIX_DEADLINE_QUANTUM`, that boundary is at the deadline, so the lateness is about
      `timer_over` + `notice` + `boundary`.
  - After each `[QNT]` line, an `[ALC]` line covers the managed-heap allocations
    (`ExtractHeapBlocks`) since the previous one. Nested allocations count as part of the outer one.

    ```text
    [ALC] batch=5 allocs=937444 gc_allocs=0 clusters=1056126 nodes=1017909361 search_us=11845321 init_us=19286 wall_us=11909225 hist=323092/610173/2707/386/615/471 max_us=24198 max_nodes=283204 max_clusters=163 max_length=11 notice_hits=482 run_alloc_us=21785/37447/43101 run_alloc_max_us=14229/20898/24198 notice_alloc_us=3027/18084/19585
    ```

    (The 400 MiB linked GC probe, paced incremental, on the same VM: `nf_gcbench` run
    `20261113-181807-alc400`.)

    - An allocation's cost is the free-list search plus initialising the block (relinking the
      remainder, the GC's allocate hook, including incremental stress steps, and zeroing for most),
      summed over the cluster searches. `search_us`, `init_us` and `wall_us` are batch totals;
      `wall` also covers any collection or on-demand sweep the allocation ran.
    - `gc_allocs`: allocations that ran a full collection. `clusters` and `nodes`: cluster searches
      (a failed retry of the last-used cluster counts twice) and free-list nodes visited.
    - `hist`: allocations by cost, under 1 µs, 10 µs, 100 µs, 1 ms, 10 ms, and above.
    - `max_*`: the costliest allocation, with its nodes, clusters and length in heap blocks
      (`sizeof(CLR_RT_HeapBlock)` each).
    - `run_alloc` and `run_alloc_max`: per expired quantum on the `[QNT]` line, the total and the
      largest allocation cost since the previous run's report. That is mostly the run itself, plus
      its boundary work and the gap before it.
    - `notice_alloc`: per matched quantum, the time from the timer firing to the end of the
      allocation it fired in, else 0; `notice_hits` counts the quanta where it fired in one.
      Allocations that ran a full collection are left out, since `[GCT]` reports those. Compare it
      with `notice`.
    - Timing adds about five clock reads per allocation.

`NANO_POSIX_DEADLINE_QUANTUM`
- Default: `ON`
- Ends a thread's quantum at the next timer or wait deadline instead of after a fixed 20 ms: rounded
  up to whole ms, or exactly (at least 100 µs ahead) with `NANO_POSIX_QNX_TIMER`. Those deadlines
  are `Thread.Sleep`, timed waits and managed `Timer`s, as cached by `ProcessTimer()`.
- Why: a sleeping thread becomes ready only between quanta, so with fixed quanta and another thread
  busy, it woke up to 20 ms late.
- The define is `NANOCLR_DEADLINE_QUANTUM`. At run time, the environment variable of the same name
  set to `0` restores fixed quanta, so one binary can be compared both ways.
- Limits:
  - A deadline created by the running thread itself during its quantum (`Timer.Change`, a new
    `Timer`, `ExecutionConstraint.Install`) is seen only at the end of that quantum, so the first
    callback can still be up to 20 ms late.
  - Wake-up accuracy is still bounded by the host timer and by the next branch check.
- Cost: shorter quanta mean more quantum boundaries. Each boundary costs one host thread for the
  timer (two `timer_settime` calls with `NANO_POSIX_QNX_TIMER`), a `ProcessTimer()` scan, and the
  incremental GC's per-boundary budget. A thread polling with `Sleep(1)` gives every thread 1–2 ms
  quanta, so GC work at boundaries can take up to about 20× its usual share of the CPU.

`NANO_POSIX_ALLOC_FIT_HINTS`
- Default: `ON`
- Each heap cluster keeps search hints over its address-ordered free list: for each length from 1
  to 32 blocks, the first free block that could fit, and a bound on the largest free block. An
  allocation starts its first-fit walk at its length's hint, and skips a cluster whose bound is too
  small without walking it. Blocks are placed exactly where the plain first-fit walk would put them.
- Why: on large heaps the free lists fragment, and the first-fit search walked hundreds of small
  blocks per allocation, plus every cluster's list whenever the last-used cluster had no fit. `[ALC]`
  measured that search at 85–90% of interpreter time with a 400 MiB heap.
- The define is `NANOCLR_ALLOC_FIT_HINTS`. Hints are rebuilt with each cluster's free list after a
  sweep and after compaction. With `NANOCLR_GC_INCREMENTAL_STRESS`, the end-of-sweep check also
  verifies them (`[GCS] sweep check: fit hint ...`). Turn it off for comparisons; the cluster
  header is then as upstream.
- Cost: about 270 bytes per cluster header (64-bit), and up to 32 pointer compares per allocation.

`NANO_POSIX_QNX_TIMER` *(QNX only)*
- Default: `ON`
- Replaces the portable timing code with QNX kernel timers and pulses (`nanoCLR/QnxTimer.cpp`):
  - the quantum timer and the HAL completion timer (`Time_SetCompare`) are two `CLOCK_MONOTONIC`
    `timer_create` timers that send pulses to one receiver thread, instead of a new `std::thread`
    per quantum and per completion timer;
  - the idle wait (`Events_WaitForEvents`, all threads waiting) blocks in `MsgReceivePulse` with an
    absolute `TimerTimeout`, and `Events_Set` wakes it with a pulse, instead of a condition
    variable whose 10 ms re-check could overrun the deadline. It still re-checks the reboot and exit
    flags every 10 ms;
  - the quantum timer and the idle wait take the exact deadline (HAL time) instead of whole ms:
    `Events_SetBoolTimerUntil` and `Events_WaitForEventsUntil` in `nanoPAL_Events.h`;
  - the timers and the idle timeout are high-resolution: QNX fires ordinary timers on the clock
    tick, so a sleeper that woke on a tick and sleeps whole ms was always nearly a tick late.
- The receiver runs at the CLR thread's priority + 1 (the pulses carry it), so on a single CPU it
  preempts the interpreter when a timer expires. If the process may not use a higher priority, it
  runs at the CLR's own and loses that: under `SCHED_FIFO` on one CPU a busy thread's quantum then
  ends only when it blocks, as with the portable timer thread. The idle channel has
  `_NTO_CHF_FIXED_PRIORITY`, so a wake-up pulse never changes the CLR thread's priority.
- The define is `NANOCLR_QNX_TIMER`. At run time:
  - `NANOCLR_QNX_TIMER=0` restores the portable code, so one binary can be compared both ways;
  - `NANOCLR_QNX_TIMER_TOLERANCE_NS=n` sets the timer tolerance (default 1000). Below the clock
    tick it makes the timers high-resolution, which needs the `PROCMGR_AID_HIGH_RESOLUTION_TIMER`
    ability (root has it); without it, a warning is printed and tick timers are used. `0` keeps
    tick timers.
  - Timing builds print `[QNX] kernel timer on, clr_priority=... timer_priority=... tolerance_ns=...`
    to stdout at startup (not through the debug-output callback).
- Independently of this option, the portable idle wait no longer sleeps past its deadline: it
  waited in 10 ms steps and checked the deadline only after each.

`NANO_POSIX_QNX_IPC` *(QNX only)*
- Default: `ON`
- QNX message passing for managed code: the native side of the QClr.Qnx assembly (QCLR `src/QClr.Qnx`,
  native code in `src/QClr.Qnx`): `Channel` (pulses and messages as events, `Reply`/`Error` from any managed
  thread), `Connection` (`Send`, `SendPulse`) and `IpcDiagnostics`.
- **Bridge.** Each channel has a native receive thread in `MsgReceive`. It queues what it receives on the channel
  and sets `SYSTEM_EVENT_FLAG_QNX_IPC`, which the CLR maps to `Event_QnxIpc`. That restarts the channel's managed
  thread, parked in the `Receive` native (`WaitEvents`). `Send` hands the message to a per-connection worker thread
  and parks the same way. The CLR's interrupt queue (`m_HalQueue`, not thread-safe on posix) is not used.
- **Limits.**
  - A channel accepts messages of up to 64 KiB; larger ones fail with `EMSGSIZE`.
  - Messages whose first two bytes are a system type (0–`_IO_MAX`) are handled natively: `_IO_CONNECT` is
    accepted, the rest fail with `ENOSYS`. Application message types must be above 511.
  - Kernel pulses (negative codes) are handled natively: disconnect pulses detach the connection, and an unblock
    pulse fails its pending message with `EINTR`.
  - A channel queues at most 1024 pulses; beyond that the oldest queued pulse is dropped and counted.
  - Sends on one connection run one at a time.
  - A managed thread aborted while parked in `Send` leaks the operation; the worker still completes it.
  - `Connection.Open` (`name_open`), and `Dispose` of a connection that never sent (`name_close`), wait for the
    server on the CLR thread, so every managed thread stops until it answers.
- **Priority.** Channels are created with `_NTO_CHF_UNBLOCK | _NTO_CHF_DISCONNECT`, so the receive thread inherits
  each sender's priority. While messages are pending (queued, or taken and not yet replied), the CLR thread runs at
  the highest pending sender's priority, and never below its base priority (`pthread_setschedprio`). That raises
  all managed code, not just the handler: an approximation of priority inheritance. `ChannelOptions.FixedPriority`
  channels (`_NTO_CHF_FIXED_PRIORITY`) do neither. A `Send` worker runs at the CLR thread's priority when `Send` was
  called. The `NANO_POSIX_QNX_TIMER` receiver keeps its startup priority (CLR base + 1). On a single CPU, a boost
  above it while a managed thread computes can starve it indefinitely: quanta stop expiring, so the handler that
  would reply (and end the boost) may never run. Multi-core targets are not affected in practice.
- **Preemption.** Without it, a post reaches a parked managed thread at the next quantum boundary, up to 20 ms while
  another managed thread computes. With `NANO_POSIX_QNX_TIMER`, a post for a parked thread ends the running quantum
  (`QnxTimer_EndQuantum`; between quanta it ends the next one). `NANOCLR_QNX_IPC_PREEMPT=0` turns that off.
- The define is `NANOCLR_QNX_IPC`; `OFF` leaves no QClr.Qnx code in the binary. Test: QCLR
  `tools/nf_qnx_ipc_test.py`.

`NANO_POSIX_ENABLE_DEBUGGER`
- Default: `OFF`
- The debugger (`Debugger.cpp`, `Messaging.cpp`, the wire protocol) with source-level debugging
  (`NANOCLR_ENABLE_SOURCELEVELDEBUGGING`), over a socket that the runner opens (QCLR task 0010). The profiler stays
  out. The define is `NANOCLR_POSIX_DEBUGGER`; `OFF` builds preprocess exactly as before.
- **Runner flags.** Nothing listens without `--debug-listen`.
  - `--debug-listen unix:/path` is a Unix-domain socket, created mode 0600. Its directory must belong to the user
    and be writable by nobody else. Reach it with `ssh -L 127.0.0.1:PORT:/path`.
  - `--debug-listen [addr:]port` is TCP on `127.0.0.1`, or on `addr`. A non-loopback `addr` needs
    `--debug-allow-remote`, and prints a warning.
  - `--debug-token-file /path` (TCP only) makes every TCP session authenticate before any command but Ping, with
    upstream's `Monitor_Authenticate` and `WireProtocol_Auth.c`. The file must be a regular file of this user that no
    one else can read or write, in a directory only this user can write (as for the socket), holding 1 to 64 bytes
    (one trailing newline is ignored).
    - A new connection authenticates again.
    - Three wrong tokens in a row, over any number of connections, drop the client: anything it queued is discarded,
      and no client is accepted for 1 s (`debugger: client refused (hold-off)` on stderr). The transport keeps this
      count, because upstream's resets with every session.
    - A Ping before authenticating, as a request or as a reply, is answered but changes nothing: it neither starts a
      program held by `--wait-for-debugger` nor turns on output forwarding. Authenticating enables the debugger as
      that Ping would have, and output reaches only an authenticated session.
    - The count is global, so a local process that sends three wrong tokens every second keeps every debugger out,
      the legitimate one included. That denial of service was possible before too; the token only stops the
      process from getting in.

    Without a token file, `Monitor_Authenticate` accepts any token, as upstream does with no token set, and so does a
    Unix-socket session, whose file mode already decides who connects.
  - `--wait-for-debugger` stops before the assemblies load, until a debugger resumes the program. A client that
    connects and leaves before then doesn't start it.
  - `--debug-attach-timeout SECONDS` (1 to 86400, with `--wait-for-debugger`) ends the run with exit code 1 and a
    `debugger: no debugger attached within N s; exiting` line on stderr if no debugger has attached by then. A
    debugger has attached once its session is authenticated (with a token file) and it has sent a command other
    than Ping, or released the held program (a Ping without the stop flag does that when no token is required): a
    probe that only pings to look, or a client with a wrong token, doesn't count. Once one has, the timer is
    gone for the rest of the run. The program hasn't started, so nothing of it is interrupted. For tools that start
    a run for a debugger that may never come (QCLR's `qclr-run --debug`).
  - `--debug-after-exit` keeps serving the debugger after the program ends.
  - `--deploy-size MiB` (1 to 256, default 16) sizes the deployment region below.
- **Transport** (`WireProtocol_HAL_Interface.cpp`):
  - **One client at a time.** A second one is closed at once.
  - **Receiving.** A reader thread frames packets (marker; size at most `WP_PACKET_SIZE`) into a queue of 64
    zero-padded copies. A malformed packet drops the client. There are no CRCs: posix has no Kconfig, so
    `CONFIG_NF_WP_ENABLE_CRC32` is unset, as for the netcore virtual device, and Ping doesn't offer them.
    The reader then sets `SYSTEM_EVENT_FLAG_DEBUGGER_ACTIVITY` (the debugger port is a `DEBUG_TRANSPORT` handle).
  - **Dispatching.** The CLR thread dispatches every queued packet from `CLR_HW_Hardware::ProcessActivity`, so no
    handler races the interpreter or the collector. It checks the queue on every call, not only on the flag: the
    queue, the socket and the reader survive a ClrOnly reboot.
  - **Sending.** Only the CLR thread sends, as whole frames, in order. A reply or event waits up to 2 s to be sent,
    then the client is dropped. `Monitor_Message` text is dropped instead (and counted) once 256 KiB are waiting.
  - **Output.** While a debugger is connected, `CLR_Debug::Emit` output also goes to it as `Monitor_Message`,
    besides stdout.
  - **Tracing.** `NANOCLR_DEBUG_TRACE=1` prints a `debugger: trace in|out` line on stderr for every packet dispatched
    or sent: monotonic time in ms, command, sequence, reply-to, flags, size and the first 16 payload bytes in hex.
    Those bytes can be memory, deployed code or program output; `Monitor_Authenticate` payloads are never printed. For
    diagnosis only.
  - **Disconnecting** clears the breakpoints and the `Stopped`, `Enabled`, `SourceLevelDebugging`, `PauseTimers`
    and `NoCompaction` conditions, and resumes the threads the client suspended (`Debugging_Thread_Suspend`), so a
    stopped program runs on. The exception is `Stopped` under `--wait-for-debugger` before the program starts.
  - The `nanoCLR_WireProtocol*` exports and the transmit/receive callback setters are left out of this build. They
    would run the handlers on the caller's thread. So is upstream's channel dispatcher (`WireProtocol_Transport.c`,
    for lwIP targets), which receives and sends on its own thread; only its token check (`WireProtocol_Auth.c`) is
    built in.
- **Refused.**
  - These commands get a NACK and a `debugger: refused command 0x...` line on stderr: `Monitor_Execute`,
    `Monitor_QueryConfiguration`, `Monitor_ConfigurationOperation`, `Monitor_StorageOperation`,
    `Debugging_UpgradeToSsl`, `Debugging_Execution_Allocate` (its reply would truncate a 64-bit pointer),
    `Debugging_Stack_SetIP` (Set Next Statement: it takes an IL offset and an eval-stack depth unchecked, and the
    opcode walker that could check the offset is built for the virtual device only), `Debugging_Thread_Unwind`
    (intercepting an exception: it writes the thread's innermost exception record, which only asserts say exists)
    and `Messaging_Query`/`Send`/`Reply`.
  - The Monitor memory commands reach block storage only, plus reading the string windows below. Any other RAM
    address answers `PermissionDenied`, because a 32-bit wire address is not a pointer here.
    `Monitor_WriteMemory` checks its length against the packet.
  - `Debugging_Execution_BasePtr` answers 0.
  - A plain `Monitor_Reboot` ends the process. A reboot or exit requested before `Main` starts means `Main` never
    runs.
- **Handles and strings** (`Debugger.cpp`). Heap-block handles from the debugger are dereferenced only if this
  stop handed them out (in a `Debugging_Value`), while the program stays stopped and no collection or compaction
  has run since. A made-up handle, or one kept from an earlier stop, gets a NACK: it could name an interior,
  freed, moved or popped block. Handles also lapse when a thread is killed (`Thread_Kill` may release its frames
  outside a collection) and when the CLR restarts; not on `Thread_CreateEx`, so function evaluation can pass values
  read earlier in the stop as arguments. `Value_GetField` only reaches a field slot inside the object (an
  offset from the wire, or the offset of another class's field, could point past it). A string's text pointer
  doesn't fit the value's 32 bits, so `m_charsInString` is a window address (from `0x40000000`, 1 MiB per string,
  64 per stop) that `Monitor_ReadMemory` serves under the same rule; hosts read strings of 128 bytes or more that
  way. The stock nf-debugger then copies the text into a 128-byte buffer and fails, so long strings need a fixed
  host (QCLR's extension, step 5).
- **Stepping** (QCLR task 0014).
  - No IL inlining while the debugger has set `SourceLevelDebugging` (`CLR_RT_StackFrame::PushInline`), in every
    build with `NANOCLR_ENABLE_SOURCELEVELDEBUGGING`; without a debugger nothing changes, as a .NET Debug build
    doesn't inline either. An inlined call shares its caller's `CLR_RT_StackFrame` (`m_depth` goes up by one and the
    callee's state is swapped in), and the stepper can't follow that:
    - `PopInline` calls `Breakpoint_StackFrame_Pop(this)` with the outer frame, so the pop is checked against the
      outer frame's caller. For an inlined call in `Main` that caller has no `Prev()`, and a step out of the inlined
      method, or over its last line, never stops; deeper down it stops, but reports the outer frame's caller (method
      and IP) while the thread is still in the outer frame.
    - `Debugging_Thread_Stack` lists the inlined method as an entry of its own, but marks it only when
      `NANOCLR_APPDOMAINS` sends frame flags, so a debugger can't tell which entries are inlined and step around it.

    Frames inlined before a debugger attached unwind as before, so a debugger that attaches to a running program
    can still meet one until it returns. nanoCLR inlines a call only when the caller's evaluation stack has room, so
    a test must make the call from a small frame (`nf_debug_test.py`'s `SumOf`).
  - `Debugging_Info_SetJMC` for an assembly or a type now marks the type's static methods too. It counted
    `staticFieldsCount` in their place, so `Main` and other static methods stayed outside Just My Code.
  - A Just My Code step (`c_STEP_JMC` with `c_STEP_OUT`) that reaches an exception handler checks the handler's frame,
    where it stops (`Breakpoint_StackFrame_Pop` with `stepEH`). It checked that frame's caller: the wrong method,
    and for a handler in a thread's outermost frame (a `catch` in `Main`) the stack list's head, not a frame, whose
    `m_call` read crashed the runner (SIGSEGV).
- **Device identity.** On QNX the target is `QCLR-QNX`, the platform `QNX-x86_64` or `QNX-aarch64`, and TargetInfo
  adds `uname`. Managed code sees the same names (`SystemInfo`), so they differ between ON and OFF builds.
- **Unix socket.** The directory must belong to the user and be writable by it only. Every directory and symbolic
  link on the way to it, as given and as resolved, must belong to root or the user, and only sticky directories may
  be writable by others: so `/tmp -> /data/var/tmp` (root's) is fine. The socket is bound at the resolved path. A
  socket left there by an earlier run of the same user is replaced; a live one is not. The socket's mode is checked
  after `bind`.
- **Cost while idle.** Source-level debugging adds checks to the interpreter loop. On the QEMU guest (probe40,
  3 repetitions) an idle ON build ran 5.6% fewer operations stop-the-world (pauses unchanged) and 8.9% fewer
  incremental with allocation pacing, with more aborted cycles (24–36 against 4–9 per run). Measure the GC with
  the option OFF.
- **Security model.** Whoever is let in can deploy code, create threads and evaluate functions, so they run
  arbitrary managed code with the process's rights: as root on QNX, including message passing, I2C and GPIO. Access
  to the endpoint is the boundary, plus the token on TCP. Use the Unix socket, or loopback plus an SSH tunnel with
  pinned host keys; on loopback TCP, any local process can connect unless `--debug-token-file` is given. The token
  travels in clear text: it keeps other local processes out, not someone who can read the connection.
- **Not yet.**
  - Set Next Statement (`Debugging_Stack_SetIP`) is refused, see above.
  - Strings can't be changed from the debugger (hosts write them through `Monitor_WriteMemory`), so function
    evaluation with string arguments doesn't work either, and `Debugging_Value_SetBlock` (editing a local) does
    nothing, as upstream (`SetBlockHelper` is commented out).
  - A client that half-closes its connection is disconnected; requests it sent before are dropped.
- **Deployment** (`Target_BlockStorage_Deploy.cpp`, in place of the block storage stubs). A run with
  `--debug-listen` has one RAM deployment region, so a debugger deploys as it does to an MCU's flash:
  - `Monitor_FlashSectorMap` reports it as deployment blocks of 64 KiB at addresses from 0 (offsets into the
    region, not pointers), and `Monitor_MemoryMap` as flash.
  - `Monitor_EraseMemory` fills a block with 0xFF; `Monitor_WriteMemory` and `Monitor_CheckMemory` (CRC32) work on
    the region. A range that runs past its end is refused whole (upstream stops at the end and reports success).
    Reading it stays refused, as upstream does for deployment blocks.
  - The region is not XIP: the CLR copies each deployed assembly into the managed heap when it loads it, so
    rewriting the region never touches running code.
  - A ClrOnly reboot (`Monitor_Reboot` with `c_ClrOnly`, as the host sends after deploying) restarts the CLR in
    this process. The client stays connected and gets the Ping the CLR sends on start. The command-line
    assemblies are kept; the deployed ones load first and replace any of the same name (the host deploys
    mscorlib and the program too), and the run says so (`<name>: the deployed assembly replaces the command
    line's`).
  - On that reboot (`NANO_POSIX_QNX_IPC`) the program's QNX channels and connections are closed as `Close` and
    `Dispose` would: pending senders get `EBADF`, and the names are detached (waited for, up to 2 s), so the next
    program can attach them again. I2C and GPIO descriptors the program left open stay open until the process ends.
    Without the debugger option a ClrOnly reboot does neither, as before.
  - Loading stops at the first deployed assembly that fails (for example a native contract mismatch), as upstream:
    the later ones are not loaded, and the command line's copies run instead.
  - The region lives as long as the process, and starts erased. Allocating it can fail (QNX commits it at once):
    the run then says so and has no deployment region.
- **Stack frames** are numbered from the outermost (`Main` is 0); a breakpoint hit's `m_depth` is its frame's
  number, and `Thread_Stack` lists the frames outermost first.
- Test: QCLR `tools/nf_debug_test.py`.

`NANO_POSIX_GC_HOST_MARK_STACK`
- Default: `ON`
- When marking outgrows its 128-entry stack, take further stack chunks of 16384 entries (about
  256 KiB on 64-bit, 128 KiB on 32-bit) from `platform_malloc` instead of from the managed heap.
  Chunks are freed when the mark ends. Host memory held during one mark is capped at the managed
  heap's size; past that, marking falls back to full-heap rescans as before.
- Why: collections usually run because the managed heap is full. Carving mark-stack chunks out of
  it then degrades to many tiny allocations, or fails into repeated full-heap rescans. With deep
  object graphs (linked lists, trees) that took GC pauses from milliseconds to seconds. On QNX
  8.0 x86_64, allocation-triggered collections with a 6 MiB linked list live went from 0.65 s
  (10 MiB heap) and 2.25 s (40 MiB heap) to 5–9 ms (medians).
- `OFF` restores the upstream behaviour.

`NANO_POSIX_GC_NOGC_REGION`
- Default: `ON`
- No-GC regions, GC statistics and the run-time profile. Also the native side of the QClr.Device assembly (QCLR
  `src/QClr.Device`), which exposes them as `GcPolicy`:
  - `TryStartNoGcRegion(bytes)`, `EndNoGcRegion()` and `InNoGcRegion`;
  - `GetStats()`, `ResetPauseStats()` and `GcWorkCount`;
  - `Profile`, which can be read and set.
- **Statistics:**
  - Every collection, compaction and incremental step is counted.
  - A pause is the time a thread waits for the GC work at one point (a quantum boundary, an idle share, an
    allocation, or a collection), timed with `CLOCK_MONOTONIC`.
  - Allocation is counted where the allocator hands out blocks.
- **Profile switching:** setting `Profile` at run time applies a preset. `Batch` stops any incremental cycle. The
  incremental profiles set their trigger; the other `NANOCLR_GC_INCREMENTAL_*` values keep their startup values,
  which are now parsed even when the collector starts stop-the-world. A build without
  `NANO_POSIX_GC_INCREMENTAL` accepts only `Batch`.
- **What a region stops:** while a region is active, no GC work of any kind runs on any managed thread. That covers:
  - stop-the-world collection;
  - incremental cycle starts, slices, pace steps, sweep steps and final pauses;
  - idle work;
  - heap compaction, which is deferred to the next safe point after the region ends.
- **Start:** `TryStartNoGcRegion` collects, runs pending finalizers, finishes any sweep, and starts the
  region only if `bytes` are free.
- **Allocation:** inside a region allocation never collects.
  - A full heap throws the preallocated `OutOfMemoryException`, whose `Message` ("Out of memory.") is set at
    startup, so throwing and reading it allocate nothing.
  - End the region in the handler before allocating there.
- **Budget:** soft. Allocation past `bytes` still succeeds while memory lasts, and `EndNoGcRegion()` returns
  false. It also returns false if a requested collection (`GC.Collect`, `GC.GetTotalMemory`, or a debug forced
  GC) ended the region early.
- `NANOCLR_GC_NOGC_TRACE=1` prints a `[GCN]` line at each start and end.
- On QEMU, with a thread allocating about 8 KB/ms, 20 regions of 50 ms ran no GC work under the `batch`,
  `lowlatency` and `interactive` profiles. Without a region, `lowlatency` ran 28 units of GC work per 50 ms.
  Filling a 10 MiB heap ran 3–7 units of GC work before the OOM outside a region, and none inside one. Test:
  QCLR `tools/nf_nogc_test.py`.
- `OFF` removes the hooks and the assembly.

`NANO_POSIX_GC_INCREMENTAL`
- Default: `OFF`
- Experimental incremental, snapshot-at-the-beginning (SATB) collector. When `ON`, the build contains:
  - a deletion write barrier in the `CLR_RT_HeapBlock` setters and at raw heap copies;
  - keep-alive shading where weak pointers are read;
  - object-start, event-start, block-end, allocated-this-cycle and marked bitmaps in host memory,
    one bit per heap block each;
  - an incremental mark cycle, which is off unless `NANOCLR_GC_INCREMENTAL=1` is set or a profile
    turns it on (below);
  - free-memory accounting during the sweep. Every collection takes its free-byte count from the
    free runs the sweep rebuilds the free lists from, instead of walking every free-list node
    afterwards. Barrier stress and verify modes also do the walk and print
    `[GCI] free count mismatch ...` if the two differ.

  When `OFF`, every hook compiles to nothing.
- **Profiles:** `NANOCLR_GC_PROFILE`, or the runner's `--gc-profile NAME` (which overrides it), picks a
  preset. Names are case-insensitive; an unknown name prints a warning and is treated as `batch`.

  | Profile | Collector | Default trigger | For |
  |---|---|---|---|
  | unset | stop-the-world unless `NANOCLR_GC_INCREMENTAL=1` | 1% paced, 25% unpaced | earlier behaviour |
  | `batch` | stop-the-world on allocation failure | – | throughput |
  | `interactive` | incremental | 15% | apps with idle time: fewer cycles, less idle CPU |
  | `lowlatency` | incremental | 1% paced, 25% unpaced | allocation-bound loops with little idle time |

  A profile only supplies defaults. Any `NANOCLR_GC_INCREMENTAL*` variable that is set wins; a set
  `NANOCLR_GC_INCREMENTAL` decides the collector even when empty or `0`. A trigger of 0 or a
  non-number still means "the default", which is the profile's. The startup line reports
  `profile=...` (`unset` without one), and `[GCC] profile=NAME: stop-the-world` is printed when a
  profile is set and the collector is stop-the-world. `--gc-profile` is rejected by a build without
  `NANO_POSIX_GC_INCREMENTAL`.

  On QEMU with a 40 MiB heap, `batch` paused about 24 ms per collection (sleeper p99 17–21 ms),
  where both incremental profiles kept sleeper p99 under 0.2 ms. With the probe idle about half the
  time, `interactive` ran 167 cycles and spent 2.5 s of 32 s on idle work, while `lowlatency` ran 620
  and 9.5 s, for 9% more throughput. With no idle time, `interactive` matched `lowlatency` at 40 MiB.
  At 400 MiB, one of its two runs fell behind: 21 cycles aborted, and a forced stop-the-world
  collection took 281 ms. `lowlatency` aborted none, so keep it for allocation-bound programs.
- `NANOCLR_GC_INCREMENTAL=1` turns on incremental cycles.
  - **Start:** once `NANOCLR_GC_INCREMENTAL_TRIGGER` percent of the heap (1–100; default 1 with
    allocation pacing, 25 without) has been allocated since the last collection, the initial pause
    runs. It runs inside the allocator with allocation pacing, and at the next thread-quantum boundary
    without it. The pause snapshots the roots and turns the barrier on.
  - **Slices:** each later quantum boundary scans about `NANOCLR_GC_INCREMENTAL_SLICE` slots of grey
    objects (default 4096). This is a soft target: an object is scanned whole, except that
    reference arrays longer than 1024 elements are scanned in chunks.
  - **Allocation pacing** (`NANOCLR_GC_INCREMENTAL_PACE=P`, default 50; `0` turns it off).
    - Between slices, the allocator also marks in steps of about `NANOCLR_GC_INCREMENTAL_PACE_STEP`
      slots (default 512). The steps are sized so the cycle's estimated mark work W is done by the time
      P percent of the free memory F at the cycle's start has been allocated.
    - W is the heap in use at the start, or 5/4 of the last cycle's scan if that is smaller. A cycle
      that scans past W with grey work left doubles W, up to the heap in use, and catches up.
    - A step that falls behind scans at most 16 steps' worth.
    - This is Siebert's P(F) pacing: one setting keeps up from 40 to 400 MiB, while fixed quantum
      slices do so only at one heap size and allocation rate.
    - The low default trigger matters. Snapshot marking keeps everything allocated during a cycle
      until the next one, so a late start leaves too little free memory to pace over. At 40 MiB with
      a 25% trigger, half the cycles aborted into stop-the-world collections; with 1%, none did.
    - `[GCC]` lines report `pace_steps`, `pace_max_us`, `pace_work` (the final W) and `pace_budget`
      (P% of F, in slots).
  - **Finish:** when no grey work is left, a full collection runs with the cycle's mark in place of
    the stop-the-world mark. That final pause no longer sweeps the heap: it starts the sweep.
  - **Bitmap sweep:** the free lists are rebuilt from the bitmaps instead of walking every block
    header. The bitmaps hold object starts, event-block starts and block ends, and the sweep writes
    only the first header of each free run.
    - It sweeps one heap cluster (about 1.5 MiB) at a time, after the final pause:
      - at each quantum boundary for up to `NANOCLR_GC_INCREMENTAL_SWEEP_US` microseconds (default
        100). A step sweeps at least one cluster, then another only while one as long as the last
        would still fit. `0` sweeps the whole heap inside the final pause instead;
      - once the next cycle's trigger has fired, at each quantum boundary for up to
        `NANOCLR_GC_INCREMENTAL_SWEEP_CATCHUP_US` (default 400, never below the normal budget). The
        new cycle starts at the quantum boundary where the sweep ends, since it reuses the sweep's
        bitmaps. Memory allocated while it waits isn't reclaimed before that cycle's sweep, so a long
        wait leaves the cycle less headroom: on a 40 MiB heap, a 100 µs catch-up budget made about
        44% of cycles abort into a stop-the-world collection;
      - on a failed allocation, before the allocator would collect: cluster by cluster for an
        object, trying it in each one swept; all of them for an event block, which then goes back
        to front as usual;
      - all at once (a forced finish) before anything that needs the whole heap swept: a
        collection or a compaction. In GC-stress mode a cycle is not started from the allocator
        while a sweep runs.

      Until a cluster is swept, the mutator allocates from its old free list. Such a block gets a
      live bit, which keeps it through that cluster's sweep. While all threads wait, no quantum
      boundary runs, so the sweep waits too. A heap dump (`Profiler::DumpHeap`) taken meanwhile
      lists the dead objects of unswept clusters, whose references may point into reused memory.
    - Each cluster's bitmaps are checked against themselves before any of its memory is written.
      A cluster whose bitmaps disagree falls back to the header walk on its own, printing
      `[GCS] self-check: ...` and
      `[GCS] run=... cluster at slot ...: ...; header sweep instead`. So does a cluster holding a
      block marked alive that is not an object start; if there are more than 8 of those, or one
      off the block grid, the whole collection uses the header walk.
    - `NANOCLR_GC_INCREMENTAL_SWEEP_FALLBACK=N` sends every Nth cluster the bitmap sweep would
      take to the header walk instead, to test the fallback. These are counted in
      `fallback_clusters` but not printed. The startup line shows the setting as `fallback_every`.
    - `NANOCLR_GC_INCREMENTAL_HEADER_SWEEP=1` always uses the header walk.
    - Collections without a cycle, and cycles under verify mode, always use the header walk.
    - Blocks alive only through a stale `HB_Alive`, such as the slots `SetReflection` cuts off an
      object, are freed one collection earlier than by the header walk.
    - With `NANOCLR_GC_BARRIER_STRESS=1`, every bitmap sweep is first compared with what the header
      walk would free, cluster by cluster. Any disagreement other than such blocks is printed
      (`[GCS] split: ...`, `kept-dead` or `freed-live`) and that cluster takes the header walk
      instead. `strays_freed`, `orphans_kept` and `alive_kept` count only the clusters the bitmap
      sweep kept; `free_blocks` counts the free blocks of every cluster. At the end of each sweep,
      the cycle bitmaps must be clear, each cluster's header walk must end at its payload end, and
      its free list must be address-ordered free blocks carrying no bits. Any failure prints
      `[GCS] sweep check: ...`. The free lists must also hold what the sweep counted, less what was
      allocated from swept clusters since; otherwise it prints `[GCI] free count mismatch ...`.
      Each sweep then prints:

      ```text
      [GCS] run=12 runs=... free_blocks=... dead_objects=... strays_freed=... orphans_kept=0 alive_kept=0 fallback_clusters=0
      ```

      `orphans_kept` and `alive_kept` should be 0. `orphans_kept` counts slots cut off an object by a
      truncation the bitmaps missed. `alive_kept` counts kept non-event blocks still carrying
      `HB_Alive`, which no bitmap sweep clears.
  - **Deadline boundaries** (`NANOCLR_GC_INCREMENTAL_DEFER`, default on; `0` turns it off). With
    `NANO_POSIX_DEADLINE_QUANTUM`, a quantum that a timer or wait deadline cut short ends because a
    thread is due, and that thread is made ready only after the boundary's GC work. So such a
    boundary defers its GC work (slice, sweep step, cycle start, final pause and `[GCC]` print) to
    the next boundary. That one comes after the woken thread has run, and does both shares. No two
    boundaries in a row defer, so a deadline boundary right after a deferred one does double work.
    Under the paced GC this cut a sleeper's median lateness from 0.40 ms to 43 µs (p99 0.45 ms to
    about 0.1 ms) at both 40 and 400 MiB, with the collector itself unchanged: the same cycles,
    sweep span, aborts (none) and throughput. A first version dropped the deferred share instead;
    each sweep then took a boundary longer, and a 40 MiB heap ran full enough for alternate cycles to
    abort. `[GCC]` lines count the deferred boundaries in `deferred`; `sweep_steps`, `slices` and
    their `*_max_us` count shares, so a boundary that does both can take twice `step_max_us`.
    Idle work (below) that does cycle work stands in for a deferred share.
  - **Idle work** (`NANOCLR_GC_INCREMENTAL_IDLE`, default on; `0` turns it off). When no thread is
    ready, the scheduler runs boundary shares (sweep steps, cycle starts, mark slices, the final
    pause, the `[GCC]` print) before it sleeps. It stops once the next timer or wait deadline is
    within `NANOCLR_GC_INCREMENTAL_IDLE_GUARD_US` (default: the catch-up sweep budget plus 100 µs,
    so 500 µs), after 1 ms, or when a thread becomes ready, then rechecks timers and threads. A
    share can still overrun the guard: a mark slice is bounded by slots, not time (1.1–1.6 ms at
    most on QEMU, with idle work on or off), a sweep step finishes its cluster, and a grey-stack
    overflow collects stop-the-world.
    - On QEMU, with the probe's Hammer sleeping 5 ms after every 3,000 operations (about half the
      CPU idle), the paced collector's mark steps in the allocator fell from about 850 to 62 per
      cycle at 40 MiB and from 8,340 to 42 at 400 MiB. The sweep span fell from 46 to 1 ms and
      from 450 to 28 ms. Throughput rose 2% and 5%, heap in use fell from 28 to 23 MB and from 281
      to 233 MB. Sleeper lateness was a 41–44 µs median (44–51 off) and about 0.17 ms p99.
    - Cycles finish sooner, so with the 1% trigger they run back to back: 3.8× as many at 40 MiB,
      with about 30% of the run's time spent on idle GC work. That time is idle for nanoCLR but
      not necessarily for QNX: lower-priority processes lose it. A higher
      `NANOCLR_GC_INCREMENTAL_TRIGGER` keeps the gains for less work. At 40 MiB, 15% with idle work
      gave about as many cycles as idle work off at 1%, with 8% of the time spent on idle work. In
      the same run, it gave 6.5% more throughput than 15% with idle work off, and 23 rather than
      32 MB in use. One of its 600 samples was 4.3 ms late, with no GC step over 0.54 ms in that
      run, most likely the VM. A workload with no idle time still needs the low trigger to pace.
      The `interactive` profile uses 15%, `lowlatency` 1%.
    - `[GCC]` lines count the cycle's idle shares in `idle`, and their time in `idle_us`.
  - **Requested collections:** a collection requested mid-cycle, for example on allocation failure
    or `GC.Collect`, discards the cycle and marks stop-the-world. This gives the exact result: the
    cycle's snapshot would keep everything reachable at its start or allocated since. Such a cycle
    shows up as `aborted: collection requested mid-cycle`. If that happens often, cycles start too
    late or the slices are too small.
  - **GC-stress mode:** `NANOCLR_GC_INCREMENTAL_STRESS=N` also starts a cycle or runs one slice
    every N object allocations, from inside the allocator. This interleaves marking with native
    code as well as with IL. The final pause still waits for the next quantum boundary or idle
    work. Combine it with `NANOCLR_GC_VERIFY=1`.
    - The `[GCC]` line's `slices` and `slice_max_us` include slices run from the allocator.
    - A miss reported in this mode is not necessarily a barrier hole. It can also be an upstream
      native that holds an object only in a C++ local across an allocation, which
      `NANOCLR_FORCE_GC_BEFORE_EVERY_ALLOCATION` would expose too.
  - **Weak delegate lists** are traced as strong during a cycle. While cycles keep running, their
    targets are collected only by a collection that runs without a cycle.
  - **Aborts:** compaction aborts a cycle. A lost grey push (host memory exhausted) aborts it too,
    and a stop-the-world collection runs in its place.
  - With `NANOCLR_GC_INCREMENTAL_STATS=1`, each finished cycle prints one line. It is printed at the
    next quantum boundary rather than in the final pause, because a write to stdout is a message to
    the filesystem manager on QNX and cost about 60 µs of every pause. The running thread still pays
    that cost at the quantum boundary, so leave stats off where latency matters.
    - With idle work off, the line waits while every thread is blocked. It is lost if the program
      ends before another quantum or idle work. A soft reboot prints it first.
    - The startup line `[GCC] incremental on: ...` shows `stats=1`.
    - `[GCC] cycle=N aborted: ...` lines print whatever the setting, inside the collection that
      aborts the cycle. That collection is a stop-the-world one, which costs far more than the print.

    ```text
    [GCC] cycle=3 run=7 slices=2 initial_us=4 slice_max_us=... final_mark_us=... live_us=... sweep_us=... bitmap_sweep=1 total_ms=... roots=... scanned=... slots=... final_scanned=... allocated_black=... grey_max=... pre_us=... heap_us=... clear_us=... mask_us=... apply_us=... post_us=... free_runs=... dead_objects=... fallback_clusters=... sweep_steps=... step_max_us=... sweep_span_ms=... swept_on_alloc=... catchup_steps=... trigger_wait_us=... forced=none forced_clusters=0 forced_us=0 used_bytes=... deferred=... idle=... idle_us=...
    ```

    - `final_mark_us` is the final pause's marking: draining what is still grey, the finalizer
      pass, and `live_us`, which publishes the live bitmap. Objects allocated during the cycle are
      marked as they are allocated, so `live_us` is close to 0.
    - `sweep_us` is the rest of the final pause: weak references and the sweep's part in the pause,
      which reads liveness from the live bitmap rather than from a heap walk that copies it into
      `HB_Alive`. With `NANOCLR_GC_VERIFY=1` it includes verify mode's second mark.
    - `sweep_us` splits into `pre_us` (verify mode's second mark, weak references and
      `RecoverEventsFromGC`), `heap_us` (the heap sweep's part in the pause: close to 0 unless
      `NANOCLR_GC_INCREMENTAL_SWEEP_US=0` or a header walk) and `post_us` (clearing the cycle's
      bitmaps after a header walk).
    - The bitmap sweep's work, summed over its clusters wherever they were swept and measured with
      stats on: `mask_us` (every cluster's free mask and its self-check, plus the shadow check
      under barrier stress), `apply_us` (clearing the freed slots' start, event and end bits in one
      pass over the cluster's bitmap words, then writing the free runs, or the header walk for a
      cluster that fell back) and `clear_us` (clearing the cluster's range of the cycle bitmaps).
      With the `free_runs` it wrote, the `dead_objects` it freed, and the `fallback_clusters` that
      took the header walk. These are 0 after a header walk. Each part is truncated to whole
      microseconds on its own, so the parts can add up to a microsecond or two less than the whole.
    - After the pause: `sweep_steps` quantum-boundary steps, the longest of them or of a failed
      allocation's step (`step_max_us`), `sweep_span_ms` from the end of the pause to the last
      cluster swept, and `swept_on_alloc`, the failed allocations swept as a step.
    - `catchup_steps` counts the steps at the catch-up budget, and `trigger_wait_us` is the time
      from the next cycle's trigger to the sweep's end (0 if the trigger did not fire mid-sweep).
    - `forced` names what last made several clusters be swept at once: `collection`, `compaction`,
      a failed `event` allocation, or a failed object `allocation` that swept the rest of the heap
      without finding room, or took longer than a catch-up step. Any other failed allocation is a
      sweep step. `forced_clusters` and `forced_us` sum all of them; `none` if nothing did.
    - `used_bytes` is the heap in use when a sweep after the pause ends, and 0 when the sweep ended
      in the pause (the `[GCT]` line is exact then).
    - `deferred` counts the boundaries, from the cycle's start to the end of its sweep, whose work
      was deferred to the next boundary because a deadline ended the quantum.
    - `idle` counts the boundary shares the cycle ran while no thread was ready, and `idle_us` their
      time, less a share that ended the sweep or started the cycle.
    - The line is kept when the sweep ends and printed at the next quantum boundary or idle work.
    - `total_ms` runs from the initial pause to the end of the sweep, wherever it ends.
    - Free memory (`m_freeBytes`) stays at the previous collection's value until the sweep ends,
      then counts every cluster's free runs less what was allocated from swept clusters since.
    - `bitmap_sweep` is 1 when the bitmap sweep ran, even if some clusters fell back, and 0 when
      the header walk did for the whole heap.
    - `final_scanned` counts the objects still grey at that point. It is 0 when the slices kept up.
- `NANOCLR_GC_BARRIER_STRESS=1` in the environment turns the barrier on for the whole run. Shades are
  validated and counted but never marked, and each collection checks the object-start bitmap against
  a heap walk and prints one line:

  ```text
  [GCI] full-mark run=12 prewrite=... shade_bytes=... weak=... pushed=... black=... rejected=... grey_dropped=... alloc_dirty=0 bitmap_missing=0 bitmap_orphans=... bitmap_stale=0 bitmap_interior=0 bitmap_blocks=0
  ```

  Any non-zero `alloc_dirty`, `bitmap_missing`, `bitmap_stale`, `bitmap_interior` or
  `bitmap_blocks` count is a bug: a heap path that allocates, frees or reshapes a block without
  updating the bitmaps. `bitmap_blocks` counts blocks whose event-start and end bits disagree with
  their header. `alloc_dirty` counts allocations
  (since the last collection) whose memory still carried a bit, which allocation relies on never
  happening. `bitmap_orphans` counts size-1 value slots standing alone in the heap walk. On posix
  these are the field slots left behind when `SetReflection` restamps an object header to one block.
  They are expected.
  The check walks the whole heap at the start of every collection, so do not combine stress mode
  with `NANO_POSIX_GC_TIMING` measurements.
- `NANOCLR_GC_VERIFY=1` turns on verify mode, which checks each mark against a second
  stop-the-world mark:
  1. It snapshots the marked objects and unmarks them.
  2. It marks again from the roots.
  3. It counts the objects the second mark finds live that the snapshot lacks (misses), and the
     reverse (floating).
  4. It keeps the union of both marks, so a miss never frees a live object.

  It prints up to five misses and three floating objects per collection, then one line:

  ```text
  [GCV] run=12 objects=... marked=... injected=0 misses=0 dropped_dead=0 floating=... stray_alive=0
  ```

  - After an incremental cycle, the mark under test is the cycle's. Otherwise it is the
    stop-the-world mark itself. `misses` must be 0 either way.
  - `stray_alive` must be 0. After a cycle, it counts blocks that carried `HB_Alive` outside the
    cycle's mark and hold something the marker traces (class and value-type fields, reference
    arrays, delegates, reference slots). Blocks that hold nothing traced are not counted: the
    stand-alone slots described below, and `System.Type` objects, which `Type.GetTypeFromHandle`
    fills by copying a whole slot, flags included. Verify after a cycle frees stand-alone slots at
    once rather than one collection later. With verify off, the sweep
    would keep such an object without its references having been traced. Verify unmarks it first,
    so a reachable one is also counted in `misses`. Without a cycle it is always 0.
  - Without a cycle, `floating` counts unreachable blocks that were already `HB_Alive` before
    `Mark()` ran (created since the previous collection).
    - In practice these are size-1 slots that stand alone in the heap, for example field slots left
      behind when `SetReflection` restamps an object header to one block.
    - The union keeps them for one more collection, the same lifetime as with verify off.
  - After a cycle, `floating` is the cycle's floating garbage: objects unreachable by the end of the
    cycle that it marked anyway. These include objects allocated during the cycle and the targets of
    weak delegate lists.
  - `NANOCLR_GC_VERIFY_INJECT=N` drops every Nth marked object from the snapshot, which tests the
    detector.
    - A dropped object that is still reachable must come back as a miss.
    - A dropped object that lands on one of those unreachable blocks counts as `dropped_dead`, so
      `misses + dropped_dead == injected` on every collection.
  - Verify mode marks twice per collection, so `NANO_POSIX_GC_TIMING` mark times are not
    comparable while it is on.

## POSIX Networking (macOS and Linux, including WSL)

The socket scheduler, resolver, managed networking bridge and mbedTLS
implementation live in [`src/PAL/Network`](../../src/PAL/Network).
They are also compiled by the
[Windows netcore virtual device](../netcore/README.md), using Winsock and Windows
adapter enumeration. macOS and Linux use their native sockets and resolvers.

macOS and Linux builds register `System.Net` and use native BSD/POSIX sockets directly. No plugin,
embedded TCP/IP stack, desktop .NET relay, root privileges, or network-interface
configuration is required. The application uses the host's network namespace,
routing, DNS configuration, permissions and firewall rules.

Supported in this first implementation:

- IPv4 TCP client/server: connect, bind, listen, accept, send/receive, half-close,
  local/remote endpoints and EOF.
- IPv4 UDP, including connected UDP, one-message-per-call boundaries, source
  endpoints and zero-length datagrams.
- Nonblocking native descriptors with managed waits and timeouts handled by the
  CLR scheduler. A one-shot `poll` worker wakes the CLR's existing socket event;
  idle sockets are not repeatedly polled for writable readiness.
- Native DNS (`getaddrinfo`, including `/etc/hosts`) on a worker thread, returning
  IPv4 results. The CLR remains schedulable while resolution is pending. Each
  managed lookup has a 30-second deadline; up to 16 lookups can be outstanding.
- Numeric IPv4 parsing/formatting and `NetworkInterface.GetIsNetworkAvailable()`.
  Availability means an up/running, non-loopback/non-point-to-point IPv4 interface exists, not that
  an Internet service or DNS server is reachable. On macOS only Ethernet-compatible
  interfaces (including Wi-Fi) qualify.
- Read-only `NetworkInterface.GetAllNetworkInterfaces()`: actual host interfaces,
  sorted by native interface index. Linux includes loopback and currently
  unconfigured links. macOS exposes the main IPv4 loopback interface (`127.0.0.1`,
  normally `lo0`) and up/running Ethernet-compatible interfaces (including Wi-Fi)
  with a nonzero IPv4 address, excluding point-to-point/VPN tunnels, other
  non-Ethernet links and unused adapters. Loopback alone does not make
  `GetIsNetworkAvailable()` return true. Entries are grouped by native
  interface index, not merged by MAC or IP address; distinct adapters remain distinct.
  This filters discovery only: sockets still use the host's routing policy,
  including VPNs, and loopback sockets remain usable.
  Reports one IPv4 address/subnet per link, a default IPv4 gateway, hardware
  address and up to two system-wide IPv4 DNS entries. Linux reads gateways from
  `/proc/net/route` (lowest metric per interface), hardware addresses from
  `AF_PACKET`, and DNS from `/etc/resolv.conf`. macOS reads gateways from the
  Darwin routing table via `sysctl`, hardware addresses from `AF_LINK`, and DNS
  from SystemConfiguration's active global DNS state, not `/etc/resolv.conf`.
  If the macOS DNS store cannot be opened, the failure is logged and adapters
  remain available with DNS addresses reported as `0.0.0.0`.
  The resolver itself still uses the host's native resolver, including split-DNS
  and macOS scoped resolver policy.
- Common integer socket options: reuse address, keepalive, broadcast, don't route,
  inline out-of-band data, send/receive buffer sizes, accept status, socket error,
  TCP no-delay, IPv4 TTL/TOS; `FIONREAD`/`Socket.Available`.
- `Linger`/`DontLinger` socket options translated to Linux `SO_LINGER`.
  Scalar `Linger` values are timeouts in seconds; zero enables an abortive close
  (including when passed as `false` through the managed Boolean overload).
  Set `DontLinger` to `true` to disable lingering. Getting `Linger` returns the
  timeout, while getting `DontLinger` reports whether lingering is disabled.
  The `Linger` byte-array overload also accepts the two 32-bit fields
  (enabled flag, timeout in seconds). Negative timeouts are rejected.
- TLS clients and HTTPS servers using statically linked mbedTLS, TLS 1.2/1.3, configurable CA trust
  or explicit managed CA certificates/bundles; see [POSIX TLS](#posix-tls).

The native socket table is limited to 128 live sockets. CLR handles are independent
of OS descriptor numbers. All descriptors are nonblocking and close-on-exec;
closed handles cannot accidentally identify newly opened sockets. Connections and
resolver requests are discarded on runtime cleanup/soft reboot. Final shutdown
joins both workers before unloading native code.

### Managed loopback example (macOS, Linux or WSL)

Build a nanoFramework console application referencing `System.Net` and using the
following entry point. Use CoreLibrary/System.Net assemblies and the metadata
processor matching this branch's native contracts and PE format; arbitrary
released NuGet assemblies may not match. Deploy the dependency PEs before the
application PE, as in [Running Managed Applications](#running-managed-applications).

All relative PE paths are resolved against the shell's current working directory,
not against the runner's directory. Use absolute paths if launching from elsewhere.
Error `0x9b000000` means an unsupported assembly format: this branch requires
`NFMRK2`, not the `NFMRK1` files produced by older metadata processors. Rebuild all
managed dependencies with matching tools/contracts; renaming files or changing
their format marker does not convert them.

In another terminal on the **same host/network namespace**, start a
one-connection TCP echo server from Bash using `socat` (install on Ubuntu/WSL
with `sudo apt install socat`):

```bash
socat TCP4-LISTEN:9090,bind=127.0.0.1,reuseaddr EXEC:/bin/cat
```

On macOS, install `socat` with `brew install socat` and use the same command.

Run the following client as the **nanoFramework application**:

```csharp
using System;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;

public class Program
{
    public static void Main()
    {
        IPHostEntry localhost = Dns.GetHostEntry("localhost");
        if (localhost.AddressList.Length == 0)
        {
            throw new Exception("DNS returned no IPv4 addresses.");
        }

        using (Socket socket = new Socket(
            AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp))
        {
            socket.ReceiveTimeout = 3000;
            socket.SendTimeout = 3000;
            socket.Connect(new IPEndPoint(IPAddress.Parse("127.0.0.1"), 9090));
            byte[] message = new byte[] { 80, 73, 78, 71 };
            socket.Send(message);
            byte[] reply = new byte[message.Length];
            int received = 0;
            while (received < reply.Length)
            {
                int count = socket.Receive(
                    reply, received, reply.Length - received, SocketFlags.None);
                if (count == 0)
                {
                    throw new Exception("Unexpected TCP EOF.");
                }
                received += count;
            }
            for (int i = 0; i < message.Length; ++i)
            {
                if (reply[i] != message[i])
                {
                    throw new Exception("Incorrect echo.");
                }
            }
        }
        Debug.WriteLine("DNS lookup and TCP echo completed.");
    }
}
```

Loopback refers to the namespace of the process running nanoCLR: a Docker
container's loopback is not the WSL host's loopback. Run both peers together, or
deliberately expose/use a reachable host endpoint. Reaching services on Windows
depends on the WSL networking mode and Windows firewall; that is host setup, not
virtual-device driver configuration.

### Deliberately unsupported

IPv6, mutual TLS, multicast-specific options, Wi-Fi provisioning,
SNTP and interface reconfiguration are not implemented here. Native
blocking mode and unmapped flags/options fail explicitly. Network-change events
are not raised. `NetworkHelper`/DHCP/static-IP operations should not be used to
configure the host; the host OS already owns that configuration.

Interface objects are snapshots; a new enumeration refreshes them. Native refresh
after a rejected managed configuration change uses the stored native interface
index, not its position in the enumeration. The count/enumerate pair uses one
snapshot so link changes cannot shift entries mid-enumeration. Loopback and
non-Ethernet links report `Unknown`; Ethernet-compatible links report `Ethernet`,
without claiming wireless provisioning capabilities. DHCP and automatic-DNS
flags are false because a snapshot cannot determine the host's configuration
policy, not because the host must be statically configured. Missing addresses or
default gateways are `0.0.0.0`; no adapter or connectivity is fabricated.

The OS resolver cannot be forcibly cancelled safely: a managed timeout/cancel
discards the request, but an active native lookup may finish later. A slow lookup
delays subsequent queued lookups, and final shutdown waits for that active OS
call. Readiness waiting remains independent of DNS.

For Windows netcore networking support, see the
[Windows networking documentation](../netcore/README.md). Application sockets do
not provide or enable debugger/wire-protocol transport.

## POSIX TLS

macOS and Linux TLS use the repository-pinned mbedTLS, the host clock and operating-system
entropy. It does not automatically load the host's certificate store.
In particular, macOS Keychain trust is not imported.
For outgoing client connections, chain verification, validity dates and the
requested DNS hostname/IP identity are checked by default. SNI is sent for DNS names.
`SslProtocols.None` negotiates TLS 1.2/1.3; TLS 1.0/1.1 are unsupported.

Explicitly setting `SslStream.SslVerification = SslVerification.NoVerification`
before `AuthenticateAsClient` disables certificate chain, date and hostname/IP
verification for that context only. This mode does not load or require CA roots,
and ignores managed CA certificates/bundles and configured CA files. DNS SNI is
still sent. **Use this only for testing or deliberately unauthenticated TLS: the
connection remains encrypted but is vulnerable to impersonation and man-in-the-middle
attacks.** The default and all other supported verification modes still require
valid trust; errors never automatically switch to `NoVerification`.
Transport failures during TLS reads/writes retain their socket error codes and
raise `SocketException`; TLS protocol/cryptographic failures raise `CryptographicException`.

Trust selection, in order:

1. A CA passed through `HttpWebRequest.HttpsAuthentCert` or
   `SslStream.AuthenticateAsClient(..., ca, ...)` is the **exclusive** trust store
   for that TLS context. It is not appended to any default roots.
2. If no per-connection CA is supplied and
   `CertificateManager.AddCaCertificateBundle(byte[])` was called, the supplied
   process-local bundle is the exclusive default for subsequently created contexts.
   It is cleared on runtime cleanup/soft reboot and is not persisted on disk.
3. Otherwise the runner's **`--ca-bundle <path>` option** selects a CA file,
   overriding `NANOCLR_CA_BUNDLE` for that process.
4. Without the option, **`NANOCLR_CA_BUNDLE`** selects a CA file. This also works
   when another application loads the native runtime library.

The CA path is optional. With neither option nor environment variable, only
certificates supplied by managed code (per connection or through the global
bundle) can be used. Without any trust source, verified outgoing TLS fails explicitly;
certificate verification is only disabled by explicit `NoVerification`. No CA roots are embedded or shipped,
and the host store is not used automatically. HTTPS servers do not require a CA
path; they use their supplied server certificate and private key.

For example, configure a PEM CA bundle using the environment:

```bash
export NANOCLR_CA_BUNDLE=/absolute/path/to/company-ca.pem
```

Or add the option before the PE arguments in your launch command:

```bash
./build/posix/bin/nanoFramework.nanoCLR.test --ca-bundle /absolute/path/to/company-ca.pem \
    mscorlib.pe \
    nanoFramework.Runtime.Events.pe \
    <additional dependency PEs...> \
    MyApplication.pe
```

The option is supported on both macOS and Linux. Relative custom
paths are resolved against the process's working directory. CA files may contain
a PEM bundle or one DER certificate, up to 1 MiB. A missing, empty, malformed or
unreadable selected file fails TLS explicitly: it never falls back to another
file or the host store. Per-request certificates and the managed global bundle
take precedence over file configuration. File changes affect newly created TLS
contexts; existing contexts retain their original trust.

To opt into a host-provided PEM bundle, explicitly set `NANOCLR_CA_BUNDLE` to its
path. `SSL_CERT_FILE` and `SSL_CERT_DIR` are not used. In a container, any configured
path must exist inside the container.

Explicit certificates accept a PEM certificate/bundle or one DER certificate.
Empty/malformed certificates and verification failures are errors: they never
fall back to default trust. Existing TLS contexts retain their original trust when
the process-wide default changes.

For example:

```csharp
using (HttpWebRequest request = (HttpWebRequest)WebRequest.Create("https://www.bing.com/"))
{
    request.SslProtocols = SslProtocols.Tls12;
    request.SslVerification = SslVerification.VerifyPeer;
    request.Timeout = 30000;
    request.ReadWriteTimeout = 30000;

    // Optional: the PEM contents of the CA certificate(s), not a file path.
    // Omit only if a CA file or managed global bundle is configured.
    request.HttpsAuthentCert = new X509Certificate(caPem);

    using (HttpWebResponse response = (HttpWebResponse)request.GetResponse())
    {
        // Consume the response stream as usual.
    }
}
```

The certificate parameter above is a trust anchor, not a client identity or
certificate pin. Outgoing client certificates, mutual TLS, stored device
certificates, and revocation fetching/OCSP are not implemented. X509Certificate
issuer/subject/validity metadata and X509Certificate2 private keys are parsed
using mbedTLS.

TLS uses nonblocking send/receive callbacks and the existing one-shot socket event worker.
Handshakes and reads/writes yield to the CLR on either WANT_READ or WANT_WRITE,
including when a read needs to write TLS protocol traffic. Decrypted buffered
bytes are available without waiting for another socket event. Handshakes have
a 30-second deadline; I/O uses the existing managed stream timeout. Contexts
are limited to 16, are invalidated on cleanup, and are freed on managed disposal.
TLS errors are logged with mbedTLS diagnostics and surfaced as managed
cryptographic exceptions (HTTP may wrap these in `WebException`).

### HTTPS servers

`nanoFramework.WebServer` and `SslStream.AuthenticateAsServer` can serve HTTPS.
Supply an `X509Certificate2` containing the server certificate and its matching
private key. Certificate chains use PEM with the leaf first, followed by
intermediates; a single DER certificate is also accepted. Private keys accept
PEM or DER, including encrypted formats supported by mbedTLS, with the password
passed to `X509Certificate2`. Missing keys, malformed keys, incorrect passwords
and certificate/key mismatches fail explicitly.

For a local development certificate, run this Bash command on the host
(OpenSSL is only a certificate-generation tool here, not a runtime dependency):

```bash
openssl req -x509 -newkey rsa:2048 -sha256 -days 7 -nodes \
    -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" \
    -addext "basicConstraints=critical,CA:FALSE" \
    -addext "extendedKeyUsage=serverAuth" \
    -keyout server-key.pem -out server-cert.pem
```

Provide the generated PEM **contents**, not their file paths, to your application,
for example through private development resources. Managed filesystem access
is not implemented on this target. Do not commit private keys or publish them
with application packages.

```csharp
using System;
using System.Net.Security;
using System.Security.Cryptography.X509Certificates;
using System.Threading;
using nanoFramework.WebServer;

public static class HttpsHost
{
    public static void Run(string certificatePem, string privateKeyPem, string password = null)
    {
        var identity = new X509Certificate2(certificatePem, privateKeyPem, password);
        using (var server = new WebServer(8443, HttpProtocol.Https))
        {
            server.HttpsCert = identity;
            server.SslProtocols = SslProtocols.None;
            server.CommandReceived += (sender, e) =>
            {
                e.Context.Response.ContentType = "text/plain";
                WebServer.OutputAsStream(e.Context.Response, "Hello from nanoFramework HTTPS");
            };
            if (!server.Start())
            {
                throw new Exception("HTTPS server failed to start.");
            }
            Thread.Sleep(Timeout.Infinite);
        }
    }
}
```

Use compatible managed `nanoFramework.WebServer` and
`nanoFramework.System.Net.Http.Server` assemblies plus their dependencies.
The HTTP server package provides `System.Net.Http`; do not deploy the client-only
assembly in its place. All assemblies must match this branch's runtime/PE format.
WebServer sources targeting the older `SpanByte` API need porting to
`Span<byte>` when rebuilt against the 2.0 CoreLibrary.

From the same WSL distribution/network namespace, verify the server without
disabling certificate checks:

```bash
curl --cacert server-cert.pem https://localhost:8443/
```

The hostname/IP must match the server certificate's SAN, and clients must trust
its issuing CA (or the self-signed certificate for this local example). Port
8443 does not require root. Limit network exposure using the host firewall;
reachability from Windows or another machine depends on WSL networking.

The outgoing CA bundle setting does **not** supply a server identity or configure
which clients can connect. Servers do not request client certificates; mutual
TLS requests are rejected rather than silently downgraded. For direct SslStream
use, call `AuthenticateAsServer(identity, false, SslProtocols.None)`.
Client-side certificate verification remains the default; only an explicit
`SslVerification.NoVerification` setting disables it.

## Running Managed Applications

The runner exits with a nonzero status if host networking initialization fails,
instead of reporting success without starting the CLR. It uses the POSIX
`nanoCLR_RunWithStatus` export; the existing `void nanoCLR_Run` export remains
unchanged for managed hosts. This status does not report managed application
failures.

Pass the application's PE file and all matching dependency PEs directly to the
standalone runner, with dependencies before the application:

```bash
./build/posix/bin/nanoFramework.nanoCLR.test \
    mscorlib.pe \
    nanoFramework.Runtime.Events.pe \
    <additional dependency PEs...> \
    MyApplication.pe
```

Include only the dependencies your application references. For networking/HTTPS,
these may include `System.Net`, `System.Net.Http`, `System.IO.Streams`,
`nanoFramework.System.Text`, `nanoFramework.System.Collections` and
`System.Threading`, plus their dependencies. All PEs must match this runtime's
native contracts and assembly format.

The managed heap is 10 MiB. Set `NANOCLR_HEAP_SIZE` to a size in decimal bytes (1 MiB to 1 GiB) to
change it; an invalid value prints a warning and keeps the default. The heap never grows, and it is
filled when allocated, so all of it is committed at startup.

## POSIX Shim Headers

`targets/posix/Include/` contains shim headers searched **before** the shared CLR/HAL/PAL paths. They shadow headers that would otherwise pull in Windows-only content (e.g. `nanoPAL.h`, `nanoHAL_Boot.h`) and provide no-op replacements for optional subsystems not present on a POSIX host.

The macro `PLATFORM_POSIX_HOST` is defined by the build system and gates POSIX-specific branches in the shared headers.

## Native Assembly Table

The interop table in `posix_stubs.cpp` registers the same portable set as the win32 virtual-device target. Hardware assemblies (GPIO, I2C, SPI, IO.Ports) are included with `NotImplementedStub()` bodies — they satisfy the PE checksum check at load time so applications referencing these assemblies can load, but calling their native methods throws `NotImplementedException`. Both macOS and Linux additionally register the socket-backed `System.Net` assembly described above.

| Assembly | Notes |
|---|---|
| `mscorlib` | Full native implementation |
| `nanoFramework.Runtime.Native` | Full |
| `nanoFramework.System.Collections` | Full |
| `nanoFramework.System.Text` | Full |
| `System.Math` | Full |
| `System.Runtime.Serialization` | Full |
| `nanoFramework.ResourceManager` | Full |
| `nanoFramework.System.IO.Hashing` | Full (CRC32) |
| `nanoFramework.Runtime.Events` | Full |
| `nanoFramework.Runtime.Events_EventSink_DriverProcs` | Full |
| `System.Device.Gpio` | Stubs — `NotImplementedException` |
| `System.Device.I2c` | Stubs — `NotImplementedException` |
| `System.Device.Spi` | Stubs — `NotImplementedException` |
| `System.IO.Ports` | Stubs — `NotImplementedException` |
| `System.Net` | macOS and Linux: native IPv4 sockets/DNS, read-only interfaces, TLS clients and HTTPS servers; other APIs remain unsupported |
| `QClr.Device` | QCLR: `GcPolicy` (`NANO_POSIX_GC_NOGC_REGION`) |
| `QClr.Qnx` | QCLR, QNX only: message passing (`NANO_POSIX_QNX_IPC`) |

Not included (require a network stack or platform filesystem not present on the host):
`nanoFramework.Networking.Sntp`, `System.IO.FileSystem`.

**`native_assemblies.json` (QCLR).** Configuring a build writes this file into the build folder, in the schema
`FindNF_NativeAssemblies.cmake` writes for the other targets (`schemaVersion` 1: `target`, `nanoCLRVersion`, and
`nativeAssemblies` entries `{name, contractHash, variant}`). The generator is `nanoCLR/NativeAssembliesManifest.cmake`.
- It lists the table's entries whose definition is in a source file the build compiles, so the options decide which
  assemblies appear (`QClr.Qnx` only with `NANO_POSIX_QNX_IPC`).
- `mscorlib` is the `reflection` variant.
- `EventSink_DriverProcs`, a driver hook rather than an assembly, is left out as upstream leaves it out. Any other
  entry without a literal hash fails configure.
- Commented-out table lines don't count.
- Configuring fails if an unconditional table entry has no definition in the compiled sources.
- `posix_stubs.cpp` and every source holding a listed definition are configure dependencies. A changed hash
  (regenerated stubs, an upstream sync) reconfigures the build, so the manifest can't go stale beside a rebuilt
  binary.

QCLR's SDK (`src/QClr.Sdk`) checks every `.pe` it would deploy against this file. A listed hash only means nanoCLR
will load the assembly: the stub assemblies above match their hashes, then throw when called.

## Known Limitations

- macOS and Linux networking is IPv4-only; TLS clients and HTTPS servers are supported with the limitations above.
- No managed filesystem (`System.IO.FileSystem`) — PAL filesystem calls are no-ops.
- `System.Device.Gpio/I2c/Spi` and `System.IO.Ports` native methods throw `NotImplementedException`.
- Wire Protocol transport and deployment over it exist only with `NANO_POSIX_ENABLE_DEBUGGER` (see above).
