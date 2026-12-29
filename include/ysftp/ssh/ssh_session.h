#pragma once

#include <libssh2.h>

#include <string>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/net/tcp_socket.h"

namespace ysftp {

// RAII wrapper for a non-blocking libssh2 SSH session (not thread-safe; one per worker).
class SshSession {
public:
    static absl::StatusOr<SshSession> Connect(const ServerConfig& server,
                                              const absl::Notification* cancel = nullptr);

    SshSession() = default;
    ~SshSession();

    SshSession(const SshSession&) = delete;
    SshSession& operator=(const SshSession&) = delete;

    SshSession(SshSession&& other) noexcept;
    SshSession& operator=(SshSession&& other) noexcept;

    LIBSSH2_SESSION* raw() const { return session_; }
    SocketHandle socket_fd() const { return socket_.fd(); }
    absl::Duration io_timeout() const { return io_timeout_; }
    const absl::Notification* cancel_token() const { return cancel_; }

    // Waits on the underlying socket in the direction libssh2 currently requires.
    absl::Status WaitSocket(absl::Duration timeout) const;

    // Sends a keepalive packet if due (best-effort for long transfers).
    void MaybeSendKeepalive() const;

    void Close();

private:
    SshSession(TcpSocket socket, LIBSSH2_SESSION* session, absl::Duration io_timeout,
               const absl::Notification* cancel);

    TcpSocket socket_;
    LIBSSH2_SESSION* session_ = nullptr;
    absl::Duration io_timeout_ = defaults::kIoTimeout;
    const absl::Notification* cancel_ = nullptr;
};

}  // namespace ysftp
