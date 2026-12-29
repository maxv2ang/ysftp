#include "ysftp/transfer/remote_walk.h"

#include <deque>
#include <string>
#include <utility>

#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "ysftp/transfer/retry_policy.h"
#include "ysftp/util/glob.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

enum class RemoteEntryKind {
    kSkip,
    kDirectory,
    kRegularFile,
    kError,
};

struct ResolvedRemoteEntry {
    RemoteEntryKind kind = RemoteEntryKind::kSkip;
    std::string rel_posix;
    std::string child_remote;
    FileAttributes attrs;
    absl::Status error;
};

ResolvedRemoteEntry ResolveRemoteDirEntry(SftpClient& sftp, absl::string_view parent_remote,
                                          absl::string_view parent_rel, const DirEntry& entry,
                                          const RemoteWalkOptions& options,
                                          absl::flat_hash_set<std::string>* visited_remote_dirs) {
    ResolvedRemoteEntry out;
    if (!IsSafePathComponent(entry.name)) {
        out.kind = RemoteEntryKind::kError;
        out.error = absl::PermissionDeniedError(
            absl::StrCat("Rejected unsafe remote entry name: ", entry.name));
        return out;
    }

    out.rel_posix = parent_rel.empty() ? entry.name : absl::StrCat(parent_rel, "/", entry.name);
    if (HasPathTraversal(out.rel_posix)) {
        out.kind = RemoteEntryKind::kError;
        out.error = absl::PermissionDeniedError(
            absl::StrCat("Rejected path traversal in remote entry: ", out.rel_posix));
        return out;
    }

    out.child_remote = JoinRemotePath(parent_remote, entry.name);
    FileAttributes attrs = entry.attrs;
    if (attrs.is_symlink) {
        if (!options.follow_symlinks) {
            YSFTP_LOG_DEBUG << "Skipping remote symlink: " << out.child_remote;
            return out;
        }
        auto target_st = sftp.Stat(out.child_remote);
        if (!target_st.ok()) {
            if (IsTransportBroken(target_st.status())) {
                out.kind = RemoteEntryKind::kError;
                out.error = target_st.status();
                return out;
            }
            YSFTP_LOG_DEBUG << "Skipping broken/unreadable remote symlink " << out.child_remote
                            << ": " << target_st.status();
            return out;
        }
        attrs = *target_st;
    }

    if (attrs.is_dir) {
        if (IsDirectoryExcluded(out.rel_posix, options.exclude)) {
            return out;
        }
        if (options.follow_symlinks && visited_remote_dirs != nullptr) {
            auto real = sftp.RealPath(out.child_remote);
            if (!real.ok()) {
                if (IsTransportBroken(real.status())) {
                    out.kind = RemoteEntryKind::kError;
                    out.error = real.status();
                    return out;
                }
                YSFTP_LOG_DEBUG << "Skipping unresolved remote directory " << out.child_remote
                                << ": " << real.status();
                return out;
            }
            if (!visited_remote_dirs->insert(*real).second) {
                YSFTP_LOG_DEBUG << "Skipping cyclic remote directory symlink: " << out.child_remote
                                << " -> " << *real;
                return out;
            }
        }
        out.kind = RemoteEntryKind::kDirectory;
        return out;
    }

    if (attrs.is_regular && MatchesPathFilters(out.rel_posix, options.include, options.exclude)) {
        out.kind = RemoteEntryKind::kRegularFile;
        out.attrs = attrs;
    }
    return out;
}

}  // namespace

RemoteWalkResult WalkRemoteDirectory(SftpClient& sftp, absl::string_view remote_root,
                                     const RemoteWalkOptions& options) {
    RemoteWalkResult result;

    absl::flat_hash_set<std::string> visited_remote_dirs;
    if (options.follow_symlinks) {
        auto root_real = sftp.RealPath(remote_root);
        if (root_real.ok()) {
            visited_remote_dirs.insert(std::move(*root_real));
        } else if (absl::IsCancelled(root_real.status())) {
            result.cancelled = true;
            result.transport_broken = true;
            return result;
        } else if (IsTransportBroken(root_real.status())) {
            result.errors.push_back(RemoteWalkError{std::string(remote_root), root_real.status()});
            result.transport_broken = true;
            return result;
        } else {
            visited_remote_dirs.insert(std::string(remote_root));
        }
    }

    struct PendingRemoteDir {
        std::string remote_dir;
        std::string rel_posix;
    };
    std::deque<PendingRemoteDir> queue;
    queue.push_back(PendingRemoteDir{std::string(remote_root), ""});

    while (!queue.empty()) {
        if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
            result.cancelled = true;
            return result;
        }

        PendingRemoteDir current = std::move(queue.front());
        queue.pop_front();

        auto entries = sftp.ListDir(current.remote_dir);
        if (!entries.ok()) {
            if (absl::IsCancelled(entries.status())) {
                result.cancelled = true;
                result.transport_broken = true;
                return result;
            }
            const bool broken = IsTransportBroken(entries.status());
            result.errors.push_back(RemoteWalkError{current.remote_dir, entries.status()});
            if (broken) {
                result.transport_broken = true;
                return result;
            }
            continue;
        }

        bool has_children = false;
        for (const DirEntry& entry : *entries) {
            if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
                result.cancelled = true;
                return result;
            }

            ResolvedRemoteEntry resolved = ResolveRemoteDirEntry(
                sftp, current.remote_dir, current.rel_posix, entry, options, &visited_remote_dirs);
            switch (resolved.kind) {
                case RemoteEntryKind::kSkip:
                    break;
                case RemoteEntryKind::kError: {
                    if (absl::IsCancelled(resolved.error)) {
                        result.cancelled = true;
                        result.transport_broken = true;
                        return result;
                    }
                    const bool broken = IsTransportBroken(resolved.error);
                    const std::string err_remote =
                        resolved.child_remote.empty() ? current.remote_dir : resolved.child_remote;
                    result.errors.push_back(RemoteWalkError{err_remote, std::move(resolved.error)});
                    if (broken) {
                        result.transport_broken = true;
                        return result;
                    }
                    break;
                }
                case RemoteEntryKind::kDirectory:
                    has_children = true;
                    queue.push_back(PendingRemoteDir{std::move(resolved.child_remote),
                                                     std::move(resolved.rel_posix)});
                    break;
                case RemoteEntryKind::kRegularFile:
                    has_children = true;
                    result.entries.push_back(RemoteWalkEntry{std::move(resolved.child_remote),
                                                             std::move(resolved.rel_posix),
                                                             resolved.attrs,
                                                             /*is_empty_dir=*/false});
                    break;
            }
        }

        if (!has_children && !current.rel_posix.empty() && options.include.empty()) {
            result.entries.push_back(RemoteWalkEntry{std::move(current.remote_dir),
                                                     std::move(current.rel_posix), FileAttributes{},
                                                     /*is_empty_dir=*/true});
        }
    }

    return result;
}

}  // namespace ysftp
