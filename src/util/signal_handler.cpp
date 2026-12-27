#include "ysftp/util/signal_handler.h"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>

namespace ysftp {

namespace {

std::atomic<int> g_signal_pipe_write_fd{-1};

void HandleTerminationSignal(int sig) {
    const int fd = g_signal_pipe_write_fd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        const auto byte = static_cast<unsigned char>(sig);
        const ssize_t ignored = ::write(fd, &byte, 1);
        (void)ignored;
    }
}

void SetCloexecAndNonblock(int fd, bool nonblock) {
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    if (nonblock) {
        const int fl = ::fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }
    }
}

}  // namespace

SignalInterruptWatcher::SignalInterruptWatcher() {
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return;
    }
    read_fd_ = fds[0];
    write_fd_ = fds[1];
    SetCloexecAndNonblock(read_fd_, /*nonblock=*/false);
    SetCloexecAndNonblock(write_fd_, /*nonblock=*/true);

    g_signal_pipe_write_fd.store(write_fd_, std::memory_order_release);

    struct sigaction sa{};
    sa.sa_handler = &HandleTerminationSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigint_installed_ = (::sigaction(SIGINT, &sa, &prev_sigint_) == 0);
    sigterm_installed_ = (::sigaction(SIGTERM, &sa, &prev_sigterm_) == 0);

    watcher_thread_ = std::thread([this] {
        unsigned char buf = 0;
        for (;;) {
            const ssize_t n = ::read(read_fd_, &buf, 1);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n > 0 && !cancel_.HasBeenNotified()) {
                cancel_.Notify();
            }
            break;
        }
    });
}

SignalInterruptWatcher::~SignalInterruptWatcher() {
    Stop();
}

void SignalInterruptWatcher::Stop() {
    g_signal_pipe_write_fd.exchange(-1, std::memory_order_acq_rel);

    if (sigint_installed_) {
        (void)::sigaction(SIGINT, &prev_sigint_, nullptr);
        sigint_installed_ = false;
    }
    if (sigterm_installed_) {
        (void)::sigaction(SIGTERM, &prev_sigterm_, nullptr);
        sigterm_installed_ = false;
    }

    if (write_fd_ >= 0) {
        ::close(write_fd_);
        write_fd_ = -1;
    }
    if (watcher_thread_.joinable()) {
        watcher_thread_.join();
    }
    if (read_fd_ >= 0) {
        ::close(read_fd_);
        read_fd_ = -1;
    }
}

}  // namespace ysftp
