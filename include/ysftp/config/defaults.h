#pragma once

#include <cstddef>
#include <cstdint>

#include "absl/strings/string_view.h"
#include "absl/time/time.h"

namespace ysftp {

enum class HostKeyPolicy {
    kAcceptNew,
    kStrict,
    kSkip,
};

enum class ConflictPolicy {
    kOverwrite,
    kSkip,
    kResume,
    kNewer,
};

enum class TransferAction {
    kUpload,
    kDownload,
};

namespace defaults {

inline constexpr int kPort = 22;
inline constexpr absl::Duration kConnectTimeout = absl::Seconds(10);
inline constexpr absl::Duration kIoTimeout = absl::Seconds(30);
inline constexpr int kKeepaliveIntervalSec = 15;
inline constexpr bool kTcpNoDelay = true;
inline constexpr bool kEnableCompression = false;

inline constexpr HostKeyPolicy kHostKeyPolicy = HostKeyPolicy::kAcceptNew;
inline constexpr absl::string_view kKnownHostsPath = "~/.ssh/known_hosts";

inline constexpr int kConcurrency = 4;
inline constexpr int kMaxConnectionsPerServer = 4;
// Per-connection transfer buffer. Uploads keep at least half of it in flight (libssh2 only
// pipelines the bytes passed to each sftp_write call), so 4 MiB keeps >= 2 MiB outstanding and
// saturates OpenSSH's default 2 MiB channel window on high-latency links.
inline constexpr std::size_t kBufferSizeBytes = std::size_t{4} * 1024 * 1024;

inline constexpr ConflictPolicy kConflictPolicy = ConflictPolicy::kOverwrite;
inline constexpr bool kAtomicWrite = true;
inline constexpr absl::string_view kPartFileSuffix = ".ysftp.part";
inline constexpr bool kAutoCreateDirs = true;
inline constexpr bool kPreserveMtime = true;
inline constexpr bool kPreserveMode = true;
inline constexpr bool kFailFast = false;
inline constexpr bool kFollowSymlinks = false;

inline constexpr int kMaxRetries = 3;
inline constexpr absl::Duration kRetryInitialBackoff = absl::Seconds(1);

inline constexpr std::uint32_t kDefaultRemoteFileMode = 0644;
inline constexpr std::uint32_t kDefaultRemoteDirMode = 0755;

}  // namespace defaults

absl::string_view ToString(HostKeyPolicy policy);
absl::string_view ToString(ConflictPolicy policy);
absl::string_view ToString(TransferAction action);

}  // namespace ysftp
