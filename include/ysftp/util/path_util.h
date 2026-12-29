#pragma once

#include <string>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace ysftp {

enum class DestinationKind {
    kAuto,
    kDirectory,
};

// Expands a leading '~' or '~/' to the local user's $HOME directory.
std::string ExpandLocalTilde(absl::string_view path);

// Infers a safe remote directory basename from an expanded local directory path.
// Returns an empty string if no safe directory name can be inferred (e.g. "/").
std::string InferLocalDirFallbackName(absl::string_view expanded_local);

// Normalizes a POSIX remote path (collapses redundant '/', removes trailing '/' except for root).
std::string NormalizeRemotePath(absl::string_view path);

// Joins two POSIX remote path components cleanly.
std::string JoinRemotePath(absl::string_view base, absl::string_view child);

// Returns the final component of a local path (handles both '/' and '\\' separators).
absl::string_view LocalBasename(absl::string_view path);

// Returns the final component of a POSIX remote path.
absl::string_view RemoteBasename(absl::string_view path);

// Returns the parent directory of a POSIX remote path.
absl::string_view RemoteDirname(absl::string_view path);

// Returns true if name is a safe single-segment filename/directory name across POSIX and Windows
// (non-empty, not "." or "..", no '/', '\\', '\0', and no Windows drive prefix like "C:").
bool IsSafePathComponent(absl::string_view name);

// Returns true if a relative path attempts directory traversal ('..' segment, absolute root,
// backslash separator, embedded NUL, or Windows drive prefix).
bool HasPathTraversal(absl::string_view relative_path);

// Expands {server}, {host}, and {basename} placeholders in a destination path pattern.
std::string ExpandPathTemplate(absl::string_view pattern, absl::string_view server_name,
                               absl::string_view host, absl::string_view basename);

// Resolves final remote file path for an upload given local source and optional remote destination.
absl::StatusOr<std::string> ResolveUploadRemotePath(absl::string_view local_src,
                                                    absl::string_view remote_dst,
                                                    absl::string_view remote_home,
                                                    DestinationKind dst_kind);

// Resolves final local file path for a download given remote source and optional local destination.
absl::StatusOr<std::string> ResolveDownloadLocalPath(absl::string_view remote_src,
                                                     absl::string_view local_dst,
                                                     DestinationKind dst_kind);

}  // namespace ysftp
