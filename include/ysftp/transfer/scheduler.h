#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/connection.h"
#include "ysftp/transfer/retry_policy.h"

namespace ysftp {

// Value-semantic Command types representing concrete transfer operations.
struct UploadPathCommand {
    std::string local_path;
    std::string remote_path;
    TransferOptions options;
};

struct DownloadPathCommand {
    std::string remote_path;
    std::string local_path;
    TransferOptions options;
};

struct EnsureRemoteDirCommand {
    std::string local_path;
    std::string remote_path;
};

using TransferCommand =
    std::variant<UploadPathCommand, DownloadPathCommand, EnsureRemoteDirCommand>;

TransferAction CommandAction(const TransferCommand& cmd);
absl::string_view CommandLocalPath(const TransferCommand& cmd);
absl::string_view CommandLocalPath(const TransferCommand&&) = delete;
absl::string_view CommandRemotePath(const TransferCommand& cmd);
absl::string_view CommandRemotePath(const TransferCommand&&) = delete;
std::vector<TransferResult> ExecuteTransferCommand(SftpConnection& conn,
                                                   const TransferCommand& cmd);

struct ScheduledJob {
    std::string task_name;
    const ServerConfig* server = nullptr;
    TransferCommand command;
};

struct SchedulerOptions {
    int max_concurrency = defaults::kConcurrency;
    int max_retries = defaults::kMaxRetries;
    absl::Duration initial_backoff = defaults::kRetryInitialBackoff;
    // Optional custom RetryPolicy strategy; if null, defaults to ExponentialBackoffRetryPolicy
    // constructed from max_retries and initial_backoff.
    const RetryPolicy* retry_policy = nullptr;
    bool fail_fast = defaults::kFailFast;
    const absl::Notification* cancel = nullptr;
};

struct JobOutcome {
    std::size_t job_index = 0;
    std::string task_name;
    std::string server_name;
    bool connect_or_auth_error = false;
    int attempts = 0;
    std::vector<TransferResult> results;
};

// Abstract per-worker session handle for a single server (enables unit testing without real SSH).
class WorkerSession {
public:
    virtual ~WorkerSession() = default;

    virtual absl::Status EnsureConnected() = 0;
    virtual void ResetConnection() = 0;
    virtual std::vector<TransferResult> Execute(const ScheduledJob& job) = 0;
};

// Factory invoked to create a per-worker session for a server. Must be thread-safe
// when SchedulerOptions::max_concurrency > 1.
using WorkerSessionFactory =
    std::function<std::unique_ptr<WorkerSession>(const ServerConfig&, const absl::Notification*)>;

// Optional callback invoked as each job finishes. Must be thread-safe when
// SchedulerOptions::max_concurrency > 1.
using JobCompletionCallback = std::function<void(const JobOutcome&)>;

// Executes jobs using a bounded multi-threaded worker pool respecting both global
// max_concurrency and per-server ServerConfig::max_connections, reusing per-worker sessions
// across jobs targeting the same server and retrying transient errors via RetryPolicy.
// Always returns outcomes in the same order as jobs.
std::vector<JobOutcome> RunScheduledJobs(const std::vector<ScheduledJob>& jobs,
                                         const SchedulerOptions& options,
                                         const WorkerSessionFactory& session_factory,
                                         const JobCompletionCallback& on_complete = nullptr);

// Convenience wrapper that executes jobs using real SftpConnection sessions.
std::vector<JobOutcome> RunSftpJobs(const std::vector<ScheduledJob>& jobs,
                                    const SchedulerOptions& options,
                                    const JobCompletionCallback& on_complete = nullptr);

}  // namespace ysftp
