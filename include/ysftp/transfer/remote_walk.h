#pragma once

#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "ysftp/ssh/sftp_client.h"

namespace ysftp {

struct RemoteWalkOptions {
    std::vector<std::string> include;
    std::vector<std::string> exclude;
    bool follow_symlinks = false;
    const absl::Notification* cancel = nullptr;
};

struct RemoteWalkEntry {
    std::string remote_path;
    std::string rel_posix;
    FileAttributes attrs;
    bool is_empty_dir = false;
};

struct RemoteWalkError {
    std::string remote_path;
    absl::Status status;
};

struct RemoteWalkResult {
    std::vector<RemoteWalkEntry> entries;
    std::vector<RemoteWalkError> errors;
    bool cancelled = false;
    bool transport_broken = false;
};

// Recursively walks a remote SFTP directory tree (BFS) with glob filtering, directory pruning,
// path-traversal protection, optional symlink-cycle detection, and empty-directory preservation.
RemoteWalkResult WalkRemoteDirectory(SftpClient& sftp, absl::string_view remote_root,
                                     const RemoteWalkOptions& options);

}  // namespace ysftp
