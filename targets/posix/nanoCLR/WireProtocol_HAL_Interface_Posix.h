//
// Copyright (c) .NET Foundation and Contributors
// See LICENSE file in the project root for full license information.
//

// The posix debugger transport (NANO_POSIX_ENABLE_DEBUGGER), implemented in WireProtocol_HAL_Interface.cpp.

#ifndef WIREPROTOCOL_HAL_INTERFACE_POSIX_H
#define WIREPROTOCOL_HAL_INTERFACE_POSIX_H

#include <cstddef>

// Called on the CLR thread before ClrStartup. Opens the endpoint named by NANOCLR_DEBUG_LISTEN, if set
// (unix:/path or [addr:]port), and starts the reader thread. False on an invalid or unusable endpoint.
// waitForDebugger: the run waits for a debugger before Main, and a client leaving before then doesn't start it.
bool PosixDebugger_Start(bool waitForDebugger);

// Process exit: closes the client and the endpoint, and joins the reader thread.
void PosixDebugger_Stop();

// CLR thread, from CLR_HW_Hardware::ProcessActivity: sends pending output and dispatches every queued packet.
void PosixDebugger_ProcessQueue();

// CLR thread: sends text to the connected debugger as Monitor_Message. Does nothing on any other thread.
void PosixDebugger_ForwardOutput(const char *text, size_t len);

// The heap handles and string windows handed to the debugger lapse (Debugger.cpp): the program runs on, or the
// client is gone.
void PosixDebugger_InvalidateHandles();

// The CLR has (re)started (CLR_DBG_Debugger::CreateInstance): thread pids start over, so the transport forgets the
// threads the client suspended.
void PosixDebugger_ClrStarted();

#endif // WIREPROTOCOL_HAL_INTERFACE_POSIX_H
