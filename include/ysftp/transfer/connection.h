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
#include "ysftp/transfer/progress.h"

namespace ysftp {

struct TransferOptions {
    ConflictPolicy on_exists = defaults::kConflictPolicy;
    bool atomic_write = defaults::kAtomicWrite;
    bool preserve_mtime = defaults::kPreserveMtime;
    bool preserve_mode = defaults::kPreserveMode;
    bool follow_symlinks = defaults::kFollowSymlinks;
    bool compute_sha256 = false;
    // Internal hint set by directory expansion: remote_path is already an exact destination file
    // path (never an existing directory to upload into). With on_exists=overwrite this lets the
    // upload skip the remote destination Stat round-trip entirely.
    bool remote_is_exact_file = false;
    // Internal hint set by remote directory expansion: local_path is already an exact local file
    // path (never expand '~' again or descend into an existing directory of the same name).
    bool local_is_exact_file = false;
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    ProgressReporter* progress = nullptr;  // Optional non-owning observer.
};

struct TransferResult {
    std::string server_name;
    TransferAction action = TransferAction::kUpload;
    std::string local_path;
    std::string remote_path;
    std::uint64_t total_bytes = 0;
    std::uint64_t bytes_transferred = 0;
    std::uint64_t resumed_from = 0;
    bool skipped = false;
    std::string skip_reason;
    std::string sha256;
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
    SftpConnection& operator=(SftpConnection&& other) noexcept;

    const ServerConfig& server() const { return server_; }
    bool is_connected() const { return ssh_ != nullptr && sftp_ != nullptr; }

    absl::Status EnsureConnected();
    void Close();

    // Uploads a single local file to the remote destination (empty or directory path supported).
    TransferResult PutFile(absl::string_view local_path, absl::string_view remote_path,
                           const TransferOptions& options = {});

    // Downloads a single remote file to the local destination (empty or directory path supported).
    TransferResult GetFile(absl::string_view remote_path, absl::string_view local_path,
                           const TransferOptions& options = {});

    // Ensures a remote directory exists (resolving relative/'~' paths against remote home).
    TransferResult EnsureRemoteDir(absl::string_view local_path, absl::string_view remote_path);

    // Automatically uploads either a single file or a directory recursively (applying filters).
    std::vector<TransferResult> PutPath(absl::string_view local_path, absl::string_view remote_path,
                                        const TransferOptions& options = {});

    // Automatically downloads either a single file or a directory recursively (applying filters).
    std::vector<TransferResult> GetPath(absl::string_view remote_path, absl::string_view local_path,
                                        const TransferOptions& options = {});

private:
    friend class FileTransferAccess;

    std::string ResolveRemoteDirectoryRoot(absl::string_view remote_path,
                                           absl::string_view fallback_dir_name) const;

    ServerConfig server_;
    const absl::Notification* cancel_ = nullptr;
    std::string remote_home_;
    std::vector<char> io_buffer_;

    // Member declaration order matters: sftp_ must be destroyed before ssh_.
    std::unique_ptr<SshSession> ssh_;
    std::unique_ptr<SftpClient> sftp_;
};

}  // namespace ysftp
