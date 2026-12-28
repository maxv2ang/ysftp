#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/connection.h"

namespace ysftp {

// Returns true for transient transport/I/O failures eligible for exponential backoff retry.
// Auth, permission, config, cancellation, and not-found errors return false.
bool IsRetryableError(const absl::Status& status);

// Computes exponential backoff delay for 0-based retry attempt (1s, 2s, 4s, ...), safely capped.
absl::Duration ComputeRetryBackoff(int attempt,
                                   absl::Duration initial_backoff = defaults::kRetryInitialBackoff);

// Waits for delay or returns false immediately if cancel is notified.
bool WaitForRetryBackoff(absl::Duration delay, const absl::Notification* cancel);

struct ScheduledJob {
    std::string task_name;
    const ServerConfig* server = nullptr;
    TransferAction action = TransferAction::kUpload;
    std::string from;
    std::string to;
    bool create_empty_dir_only = false;
    TransferOptions transfer_options;
};

struct SchedulerOptions {
    int max_concurrency = defaults::kConcurrency;
    int max_retries = defaults::kMaxRetries;
    absl::Duration initial_backoff = defaults::kRetryInitialBackoff;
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
// across jobs targeting the same server and retrying transient errors with exponential backoff.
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
