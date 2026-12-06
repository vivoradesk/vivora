// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

namespace vivora::win {

// The Windows host as a service (VIV-150).
//
//   vivora.exe --install-service [host options]   elevated: copy, register, start
//   vivora.exe --uninstall-service                elevated: stop and remove
//   vivora.exe --service [host options]           what the SCM runs, as SYSTEM
//   vivora.exe --agent [host options]             what the service runs in the
//                                                 active console session
//
// The service does no streaming itself. It runs in session 0, which has no
// display, so its one job is to keep an agent alive in whatever session owns
// the physical console, started with the service's own SYSTEM token. The agent
// is an ordinary --host run plus three differences: it follows the input
// desktop (lock screen, UAC), it uses the machine identity and trusted-peer
// list from %ProgramData%\Vivora, and it never lets an unknown viewer in --
// with nobody guaranteed to be at the machine, there is nobody to ask.
//
// Host options given to --install-service are stored in the service command
// line and handed on to every agent.
//
// Each returns a process exit code.
int install_service(int argc, char** argv);
int uninstall_service();
int run_service();

// Name of the global event the service sets to ask the agent to stop.
extern const wchar_t* const kAgentStopEvent;

} // namespace vivora::win

#endif // VIVORA_WINDOWS
