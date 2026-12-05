// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#ifdef VIVORA_WINDOWS

#include "app/chat_bridge.h"
#include "app/file_bridge.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace vivora::win {

// The agent's end of the pipe to the signed-in user's Vivora window
// (VIV-195).  The agent hosts as SYSTEM with no window of its own, so
// chat and file transfers with viewers reach the person at the machine
// through here; see app/service_link_protocol.h for the messages.
//
// Only that user can open the pipe: its DACL names SYSTEM and their SID
// and nobody else, and it is rebuilt whenever someone else signs in.  A
// file the window asks us to send is opened under the caller's own token
// first, so the window cannot use SYSTEM to read what its user can't.
class AgentLink {
public:
    AgentLink(std::shared_ptr<ChatBridge> chat, std::shared_ptr<FileBridge> files,
              const std::atomic<int>* viewers);
    ~AgentLink();
    AgentLink(const AgentLink&) = delete;
    AgentLink& operator=(const AgentLink&) = delete;

    // Pipe name for a session, shared with the GUI side.
    static std::wstring pipe_name(unsigned long session);

    void start(unsigned long session);
    // The user signed in on our session; empty = nobody.  Thread-safe.
    void set_user(const std::wstring& sid);

private:
    void run();
    bool serve(void* pipe, const std::wstring& sid);
    bool user_changed(const std::wstring& sid);

    std::shared_ptr<ChatBridge> chat_;
    std::shared_ptr<FileBridge> files_;
    const std::atomic<int>*     viewers_;
    unsigned long               session_ = 0;
    std::mutex                  mu_;
    std::wstring                sid_;
    std::atomic<bool>           stop_{false};
    std::thread                 thread_;
};

} // namespace vivora::win

#endif // VIVORA_WINDOWS
