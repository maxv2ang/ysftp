#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/types/span.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

struct LocalWalkOptions {
    absl::Span<const std::string> include;
    absl::Span<const std::string> exclude;
    bool follow_symlinks = defaults::kFollowSymlinks;
    const absl::Notification* cancel = nullptr;
};

struct LocalWalkEntry {
    std::filesystem::path full_path;
    std::string rel_posix;
    bool is_empty_dir = false;
};

struct LocalWalkError {
    std::filesystem::path path;
    absl::Status status;
};

struct LocalWalkResult {
    std::vector<LocalWalkEntry> entries;
    std::vector<LocalWalkError> errors;
    bool cancelled = false;
};

// Deterministically walks a local directory in BFS order, applying include/exclude glob
// filters, directory subtree pruning, symlink policy, and symlink-cycle protection.
LocalWalkResult WalkLocalDirectory(const std::filesystem::path& root_dir,
                                   const LocalWalkOptions& options);

}  // namespace ysftp
