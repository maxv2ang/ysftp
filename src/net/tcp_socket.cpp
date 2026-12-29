#include "ysftp/net/tcp_socket.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

constexpr int kCancelPollSliceMs = 100;

#ifdef _WIN32

static_assert(std::is_same_v<SocketHandle, SOCKET>, "SocketHandle must match Windows SOCKET");
static_assert(kInvalidSocket == INVALID_SOCKET, "kInvalidSocket must match INVALID_SOCKET");

std::once_flag g_wsa_init_once;
int g_wsa_init_rc = 0;

absl::Status EnsureSocketsInitialized() {
    std::call_once(g_wsa_init_once, [] {
        WSADATA wsa{};
        g_wsa_init_rc = ::WSAStartup(MAKEWORD(2, 2), &wsa);
    });
    if (g_wsa_init_rc != 0) {
        return absl::InternalError(absl::StrCat("WSAStartup() failed with error ", g_wsa_init_rc));
    }
    return absl::OkStatus();
}

int LastSocketError() {
    return ::WSAGetLastError();
}

std::string FormatSocketError(int err) {
    return absl::StrCat("WSA error ", err);
}

std::string FormatGaiError(int gai_rc) {
    return absl::StrCat("WSA getaddrinfo error ", gai_rc);
}

bool IsConnectInProgress(int err) {
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
}

bool IsInterruptedError(int err) {
    return err == WSAEINTR;
}

void ShutdownSocketHandle(SocketHandle fd) {
    (void)::shutdown(fd, SD_BOTH);
}

void CloseSocketHandle(SocketHandle fd) {
    ::closesocket(fd);
}

absl::Status SetNonBlocking(SocketHandle fd) {
    u_long mode = 1;
    if (::ioctlsocket(fd, FIONBIO, &mode) != 0) {
        return absl::InternalError(
            absl::StrCat("ioctlsocket(FIONBIO) failed: ", FormatSocketError(LastSocketError())));
    }
    return absl::OkStatus();
}

int PollSocket(WSAPOLLFD* pfd, int timeout_ms) {
    return ::WSAPoll(pfd, 1, timeout_ms);
}

using PollFd = WSAPOLLFD;
using SockLen = int;

#else

absl::Status EnsureSocketsInitialized() {
    return absl::OkStatus();
}

int LastSocketError() {
    return errno;
}

std::string FormatSocketError(int err) {
    return FormatErrno(err);
}

std::string FormatGaiError(int gai_rc) {
    return ::gai_strerror(gai_rc);
}

bool IsConnectInProgress(int err) {
    return err == EINPROGRESS || err == EINTR;
}

bool IsInterruptedError(int err) {
    return err == EINTR;
}

void ShutdownSocketHandle(SocketHandle fd) {
    (void)::shutdown(fd, SHUT_RDWR);
}

void CloseSocketHandle(SocketHandle fd) {
    ::close(fd);
}

absl::Status SetNonBlocking(SocketHandle fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return absl::InternalError(absl::StrCat("fcntl(F_GETFL) failed: ", FormatErrno(errno)));
    }
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return absl::InternalError(absl::StrCat("fcntl(F_SETFL) failed: ", FormatErrno(errno)));
    }
    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags >= 0) {
        (void)::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
    }
    return absl::OkStatus();
}

int PollSocket(struct pollfd* pfd, int timeout_ms) {
    return ::poll(pfd, 1, timeout_ms);
}

using PollFd = struct pollfd;
using SockLen = socklen_t;

#endif

void ApplySocketOptions(SocketHandle fd, const SocketOptions& options) {
    if (options.tcp_nodelay) {
        const int one = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
                           sizeof(one));
    }
    if (options.keepalive) {
        const int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one),
                           sizeof(one));
    }
#ifdef SO_NOSIGPIPE
    {
        const int one = 1;
        (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&one),
                           sizeof(one));
    }
#endif
}

}  // namespace

TcpSocket::~TcpSocket() {
    Close();
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept : fd_(other.fd_) {
    other.fd_ = kInvalidSocket;
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
    if (this != &other) {
        Close();
        fd_ = other.fd_;
        other.fd_ = kInvalidSocket;
    }
    return *this;
}

void TcpSocket::Shutdown() const {
    if (fd_ != kInvalidSocket) {
        ShutdownSocketHandle(fd_);
    }
}

void TcpSocket::Close() {
    if (fd_ != kInvalidSocket) {
        CloseSocketHandle(fd_);
        fd_ = kInvalidSocket;
    }
}

absl::Status TcpSocket::WaitReady(SocketHandle fd, IoWaitEvents events, absl::Duration timeout,
                                  const absl::Notification* cancel) {
    if (fd == kInvalidSocket) {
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

        PollFd pfd{};
        pfd.fd = fd;
        pfd.events = 0;
        switch (events) {
            case IoWaitEvents::kRead:
                pfd.events = static_cast<decltype(pfd.events)>(POLLIN);
                break;
            case IoWaitEvents::kWrite:
                pfd.events = static_cast<decltype(pfd.events)>(POLLOUT);
                break;
            case IoWaitEvents::kReadWrite:
                pfd.events = static_cast<decltype(pfd.events)>(POLLIN | POLLOUT);
                break;
        }

        const int rc = PollSocket(&pfd, wait_ms);
        if (rc > 0) {
            if ((pfd.revents & POLLNVAL) != 0) {
                return absl::InternalError("Invalid socket descriptor in poll()");
            }
            return absl::OkStatus();
        }
        if (rc < 0) {
            const int err = LastSocketError();
            if (IsInterruptedError(err)) {
                continue;
            }
            return absl::UnavailableError(absl::StrCat("poll() failed: ", FormatSocketError(err)));
        }
    }
}

absl::StatusOr<TcpSocket> TcpSocket::Connect(absl::string_view host, int port,
                                             const SocketOptions& options,
                                             const absl::Notification* cancel) {
    if (host.empty() || port <= 0 || port > 65535) {
        return absl::InvalidArgumentError(absl::StrCat("Invalid TCP target ", host, ":", port));
    }

    absl::Status init_st = EnsureSocketsInitialized();
    if (!init_st.ok()) {
        return init_st;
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
                                                   ": ", FormatGaiError(gai_rc)));
    }
    absl::Cleanup free_res = [res] { ::freeaddrinfo(res); };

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

        const SocketHandle fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd == kInvalidSocket) {
            last_error = absl::UnavailableError(
                absl::StrCat("socket() failed: ", FormatSocketError(LastSocketError())));
            continue;
        }
        TcpSocket sock(fd);

        absl::Status nb_status = SetNonBlocking(sock.fd());
        if (!nb_status.ok()) {
            last_error = nb_status;
            continue;
        }
        ApplySocketOptions(sock.fd(), options);

        const int rc = ::connect(sock.fd(), rp->ai_addr, static_cast<SockLen>(rp->ai_addrlen));
        if (rc == 0) {
            return sock;
        }
        const int conn_err = LastSocketError();
        if (!IsConnectInProgress(conn_err)) {
            last_error = absl::UnavailableError(absl::StrCat(
                "connect() to ", host, ":", port, " failed: ", FormatSocketError(conn_err)));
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
        SockLen so_len = sizeof(so_error);
        if (::getsockopt(sock.fd(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_error),
                         &so_len) < 0) {
            last_error = absl::UnavailableError(absl::StrCat("getsockopt(SO_ERROR) failed: ",
                                                             FormatSocketError(LastSocketError())));
            continue;
        }
        if (so_error != 0) {
            last_error = absl::UnavailableError(absl::StrCat(
                "connect() to ", host, ":", port, " failed: ", FormatSocketError(so_error)));
            continue;
        }

        return sock;
    }

    return last_error;
}

}  // namespace ysftp
