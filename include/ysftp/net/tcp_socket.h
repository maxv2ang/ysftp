#pragma once

#include <cstdint>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

#ifdef _WIN32
// Matches Windows SOCKET (UINT_PTR) and libssh2_socket_t without pulling <winsock2.h> into headers.
using SocketHandle = std::uintptr_t;
inline constexpr SocketHandle kInvalidSocket = ~SocketHandle{0};
#else
using SocketHandle = int;
inline constexpr SocketHandle kInvalidSocket = -1;
#endif

enum class IoWaitEvents {
    kRead,
    kWrite,
    kReadWrite,
};

struct SocketOptions {
    absl::Duration connect_timeout = defaults::kConnectTimeout;
    bool tcp_nodelay = defaults::kTcpNoDelay;
    bool keepalive = true;
};

// RAII wrapper for a non-blocking TCP socket (POSIX or Winsock2).
class TcpSocket {
public:
    static absl::StatusOr<TcpSocket> Connect(absl::string_view host, int port,
                                             const SocketOptions& options = {},
                                             const absl::Notification* cancel = nullptr);

    // Waits until fd is ready for the requested I/O direction, respecting timeout and cancel.
    static absl::Status WaitReady(SocketHandle fd, IoWaitEvents events, absl::Duration timeout,
                                  const absl::Notification* cancel = nullptr);

    TcpSocket() = default;
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    SocketHandle fd() const { return fd_; }
    bool is_open() const { return fd_ != kInvalidSocket; }
    // Shuts down both directions without closing the handle (useful to unblock non-blocking
    // teardown).
    void Shutdown() const;
    void Close();

private:
    explicit TcpSocket(SocketHandle fd) : fd_(fd) {}

    SocketHandle fd_ = kInvalidSocket;
};

}  // namespace ysftp
