#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/ssh/sftp_client.h"
#include "ysftp/ssh/ssh_session.h"

namespace ysftp {

struct TransferResult {
    std::string server_name;
    TransferAction action = TransferAction::kUpload;
    std::string local_path;
    std::string remote_path;
    std::uint64_t bytes_transferred = 0;
    absl::Duration elapsed = absl::ZeroDuration();
    absl::Status status;
};

// Fabric-inspired SFTP connection: lazily connects on first operation and reuses
// the underlying SSH/SFTP session and I/O buffer across multiple transfers.
class SftpConnection {
public:
    explicit SftpConnection(ServerConfig server, const absl::Notification* cancel = nullptr);
    ~SftpConnection();

    SftpConnection(const SftpConnection&) = delete;
    SftpConnection& operator=(const SftpConnection&) = delete;

    SftpConnection(SftpConnection&&) noexcept = default;
    SftpConnection& operator=(SftpConnection&&) noexcept = default;

    const ServerConfig& server() const { return server_; }
    bool is_connected() const { return ssh_ != nullptr && sftp_ != nullptr; }

    absl::Status EnsureConnected();
    void Close();

    // Uploads a single local file to the remote destination (empty or directory path supported).
    TransferResult PutFile(absl::string_view local_path, absl::string_view remote_path);

    // Downloads a single remote file to the local destination (empty or directory path supported).
    TransferResult GetFile(absl::string_view remote_path, absl::string_view local_path);

private:
    std::vector<char>& AcquireIoBuffer();

    ServerConfig server_;
    const absl::Notification* cancel_ = nullptr;
    std::string remote_home_;
    std::vector<char> io_buffer_;

    // Member declaration order matters: sftp_ must be destroyed before ssh_.
    std::unique_ptr<SshSession> ssh_;
    std::unique_ptr<SftpClient> sftp_;
};

}  // namespace ysftp
