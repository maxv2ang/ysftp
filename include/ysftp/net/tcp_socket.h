#pragma once

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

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

// RAII wrapper for a non-blocking POSIX TCP socket.
class TcpSocket {
public:
    static absl::StatusOr<TcpSocket> Connect(absl::string_view host, int port,
                                             const SocketOptions& options = {},
                                             const absl::Notification* cancel = nullptr);

    // Waits until fd is ready for the requested I/O direction, respecting timeout and cancel.
    static absl::Status WaitReady(int fd, IoWaitEvents events, absl::Duration timeout,
                                  const absl::Notification* cancel = nullptr);

    TcpSocket() = default;
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    int fd() const { return fd_; }
    bool is_open() const { return fd_ >= 0; }
    void Close();

private:
    explicit TcpSocket(int fd) : fd_(fd) {}

    int fd_ = -1;
};

}  // namespace ysftp
