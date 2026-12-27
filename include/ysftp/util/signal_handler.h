#pragma once

#include <csignal>
#include <thread>

#include "absl/synchronization/notification.h"

namespace ysftp {

// Async-signal-safe POSIX SIGINT/SIGTERM watcher backed by a self-pipe.
// Notifies an absl::Notification immediately when the process receives SIGINT or SIGTERM.
class SignalInterruptWatcher {
public:
    SignalInterruptWatcher();
    ~SignalInterruptWatcher();

    SignalInterruptWatcher(const SignalInterruptWatcher&) = delete;
    SignalInterruptWatcher& operator=(const SignalInterruptWatcher&) = delete;
    SignalInterruptWatcher(SignalInterruptWatcher&&) = delete;
    SignalInterruptWatcher& operator=(SignalInterruptWatcher&&) = delete;

    const absl::Notification* cancel_token() const { return &cancel_; }
    bool interrupted() const { return cancel_.HasBeenNotified(); }

private:
    void Stop();

    int read_fd_ = -1;
    int write_fd_ = -1;
    struct sigaction prev_sigint_{};
    struct sigaction prev_sigterm_{};
    bool sigint_installed_ = false;
    bool sigterm_installed_ = false;
    absl::Notification cancel_;

    // Declared last so all fields are initialized before the watcher thread starts (EMC Item 37).
    std::thread watcher_thread_;
};

}  // namespace ysftp
