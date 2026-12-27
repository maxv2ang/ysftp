#include "ysftp/net/tcp_socket.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"

namespace ysftp {

namespace {

constexpr int kCancelPollSliceMs = 100;

absl::Status SetNonBlockingAndCloexec(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return absl::InternalError(absl::StrCat("fcntl(F_GETFL) failed: ", std::strerror(errno)));
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return absl::InternalError(absl::StrCat("fcntl(F_SETFL) failed: ", std::strerror(errno)));
    }
    const int fd_flags = fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        (void)fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    return absl::OkStatus();
}

void ApplySocketOptions(int fd, const SocketOptions& options) {
    if (options.tcp_nodelay) {
        const int one = 1;
        (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    }
    if (options.keepalive) {
        const int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
    }
#ifdef SO_NOSIGPIPE
    {
        const int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
}

}  // namespace

TcpSocket::~TcpSocket() {
    Close();
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
    if (this != &other) {
        Close();
        fd_ = other.fd_;
        other.fd_ = -1;
    }
    return *this;
}

void TcpSocket::Close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

absl::Status TcpSocket::WaitReady(int fd, IoWaitEvents events, absl::Duration timeout,
                                  const absl::Notification* cancel) {
    if (fd < 0) {
        return absl::FailedPreconditionError("Socket is not open");
    }

    const absl::Time deadline = absl::Now() + timeout;
    for (;;) {
        if (cancel != nullptr && cancel->HasBeenNotified()) {
            return absl::CancelledError("Operation cancelled");
        }

        const absl::Duration remaining = deadline - absl::Now();
        if (remaining <= absl::ZeroDuration()) {
            return absl::DeadlineExceededError("Socket I/O timed out");
        }

        int wait_ms =
            static_cast<int>(std::min<std::int64_t>(absl::ToInt64Milliseconds(remaining), 60000));
        if (wait_ms <= 0) {
            wait_ms = 1;
        }
        if (cancel != nullptr) {
            wait_ms = std::min(wait_ms, kCancelPollSliceMs);
        }

        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = 0;
        switch (events) {
            case IoWaitEvents::kRead:
                pfd.events = POLLIN;
                break;
            case IoWaitEvents::kWrite:
                pfd.events = POLLOUT;
                break;
            case IoWaitEvents::kReadWrite:
                pfd.events = POLLIN | POLLOUT;
                break;
        }

        const int rc = ::poll(&pfd, 1, wait_ms);
        if (rc > 0) {
            if ((pfd.revents & POLLNVAL) != 0) {
                return absl::InternalError("Invalid socket descriptor in poll()");
            }
            return absl::OkStatus();
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return absl::UnavailableError(absl::StrCat("poll() failed: ", std::strerror(errno)));
        }
    }
}

absl::StatusOr<TcpSocket> TcpSocket::Connect(absl::string_view host, int port,
                                             const SocketOptions& options,
                                             const absl::Notification* cancel) {
    if (host.empty() || port <= 0 || port > 65535) {
        return absl::InvalidArgumentError(absl::StrCat("Invalid TCP target ", host, ":", port));
    }

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const std::string host_str(host);
    const std::string port_str = absl::StrCat(port);

    struct addrinfo* res = nullptr;
    const int gai_rc = ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &res);
    if (gai_rc != 0 || res == nullptr) {
        return absl::UnavailableError(absl::StrCat("DNS resolution failed for ", host, ":", port,
                                                   ": ", gai_strerror(gai_rc)));
    }
    auto free_res = absl::MakeCleanup([res] { ::freeaddrinfo(res); });

    const absl::Time deadline = absl::Now() + options.connect_timeout;
    absl::Status last_error =
        absl::UnavailableError(absl::StrCat("Failed to connect to ", host, ":", port));

    for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        if (cancel != nullptr && cancel->HasBeenNotified()) {
            return absl::CancelledError("Connection cancelled");
        }

        const absl::Duration remaining = deadline - absl::Now();
        if (remaining <= absl::ZeroDuration()) {
            return absl::DeadlineExceededError(
                absl::StrCat("Timed out connecting to ", host, ":", port));
        }

        const int fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            last_error =
                absl::UnavailableError(absl::StrCat("socket() failed: ", std::strerror(errno)));
            continue;
        }
        TcpSocket sock(fd);

        absl::Status nb_status = SetNonBlockingAndCloexec(sock.fd());
        if (!nb_status.ok()) {
            last_error = nb_status;
            continue;
        }
        ApplySocketOptions(sock.fd(), options);

        const int rc = ::connect(sock.fd(), rp->ai_addr, rp->ai_addrlen);
        if (rc == 0) {
            return sock;
        }
        if (errno != EINPROGRESS) {
            last_error = absl::UnavailableError(
                absl::StrCat("connect() to ", host, ":", port, " failed: ", std::strerror(errno)));
            continue;
        }

        absl::Status wait_status = WaitReady(sock.fd(), IoWaitEvents::kWrite, remaining, cancel);
        if (!wait_status.ok()) {
            if (absl::IsCancelled(wait_status)) {
                return wait_status;
            }
            last_error = wait_status;
            continue;
        }

        int so_error = 0;
        socklen_t so_len = sizeof(so_error);
        if (::getsockopt(sock.fd(), SOL_SOCKET, SO_ERROR, &so_error, &so_len) < 0) {
            last_error = absl::UnavailableError(
                absl::StrCat("getsockopt(SO_ERROR) failed: ", std::strerror(errno)));
            continue;
        }
        if (so_error != 0) {
            last_error = absl::UnavailableError(absl::StrCat("connect() to ", host, ":", port,
                                                             " failed: ", std::strerror(so_error)));
            continue;
        }

        return sock;
    }

    return last_error;
}

}  // namespace ysftp
