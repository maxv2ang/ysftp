#pragma once

#ifndef _WIN32
#include <csignal>
#include <thread>
#endif

#include "absl/synchronization/notification.h"

namespace ysftp {

// Cross-platform SIGINT/SIGTERM (POSIX self-pipe) and Ctrl+C/Break/Close (Windows console handler)
// watcher that notifies an absl::Notification immediately on termination request.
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

#ifdef _WIN32
    bool handler_installed_ = false;
    absl::Notification cancel_;
#else
    int read_fd_ = -1;
    int write_fd_ = -1;
    struct sigaction prev_sigint_{};
    struct sigaction prev_sigterm_{};
    bool sigint_installed_ = false;
    bool sigterm_installed_ = false;
    absl::Notification cancel_;

    // Declared last so all fields are initialized before the watcher thread starts (EMC Item 37).
    std::thread watcher_thread_;
#endif
};

}  // namespace ysftp
