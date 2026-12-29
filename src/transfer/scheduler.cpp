#include "ysftp/transfer/scheduler.h"

#include <algorithm>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_format.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "ysftp/util/logger.h"

namespace ysftp {

namespace {

using SessionMap = absl::flat_hash_map<std::string, std::unique_ptr<WorkerSession>>;

template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

bool IsConnectOrAuthStatus(const absl::Status& status) {
    return absl::IsUnauthenticated(status) || absl::IsUnavailable(status) ||
           absl::IsDeadlineExceeded(status) || absl::IsPermissionDenied(status);
}

absl::Status FirstRetryableError(const std::vector<TransferResult>& results) {
    for (const TransferResult& res : results) {
        if (!res.status.ok() && IsRetryableError(res.status)) {
            return res.status;
        }
    }
    return absl::OkStatus();
}

bool HasAnyFailure(const std::vector<TransferResult>& results) {
    for (const TransferResult& res : results) {
        if (!res.status.ok()) {
            return true;
        }
    }
    return false;
}

bool HasCancellation(const std::vector<TransferResult>& results) {
    for (const TransferResult& res : results) {
        if (absl::IsCancelled(res.status)) {
            return true;
        }
    }
    return false;
}

TransferResult MakeJobStatusResult(absl::string_view server_name, const ScheduledJob& job,
                                   absl::Status status, absl::Duration elapsed = {}) {
    TransferResult res;
    res.server_name = std::string(server_name);
    res.action = CommandAction(job.command);
    res.local_path = std::string(CommandLocalPath(job.command));
    res.remote_path = std::string(CommandRemotePath(job.command));
    res.elapsed = elapsed;
    res.status = std::move(status);
    return res;
}

class RealSftpWorkerSession final : public WorkerSession {
public:
    RealSftpWorkerSession(const ServerConfig& server, const absl::Notification* cancel)
        : conn_(server, cancel) {}

    absl::Status EnsureConnected() override { return conn_.EnsureConnected(); }
    void ResetConnection() override { conn_.Close(); }
    std::vector<TransferResult> Execute(const ScheduledJob& job) override {
        return ExecuteTransferCommand(conn_, job.command);
    }

private:
    SftpConnection conn_;
};

struct AcquiredJob {
    std::size_t index = 0;
    std::string server_name;
};

// Monitor Object encapsulating all shared scheduler queues, per-server concurrency slots,
// and result collection behind a single mutex. Workers interact only via thread-safe methods.
class JobDispatcher {
public:
    JobDispatcher(const std::vector<ScheduledJob>& jobs, const absl::Notification* cancel,
                  bool fail_fast)
        : cancel_(cancel), fail_fast_(fail_fast) {
        absl::MutexLock lock(mu_);
        outcomes_.resize(jobs.size());
        remaining_jobs_ = jobs.size();
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const ScheduledJob& job = jobs[i];
            const std::string srv_name = job.server != nullptr ? job.server->name : "";
            outcomes_[i].job_index = i;
            outcomes_[i].task_name = job.task_name;
            outcomes_[i].server_name = srv_name;

            auto [it, inserted] = queues_.try_emplace(srv_name);
            if (inserted) {
                server_names_.push_back(srv_name);
                it->second.max_connections =
                    job.server != nullptr ? std::max(1, job.server->max_connections) : 1;
            }
            it->second.pending_indices.push_back(i);
        }
        for (const std::string& name : server_names_) {
            const ServerQueue& q = queues_.at(name);
            total_server_slots_ +=
                std::min<int>(q.max_connections, static_cast<int>(q.pending_indices.size()));
        }
    }

    int ComputeWorkerCount(int global_limit, std::size_t total_jobs) const {
        return std::max(1, std::min({std::max(1, global_limit), total_server_slots_,
                                     static_cast<int>(total_jobs)}));
    }

    std::optional<AcquiredJob> AcquireNext(const SessionMap& warm_sessions) {
        auto has_work_or_done = [this]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
            if (stop_requested_ || remaining_jobs_ == 0) {
                return true;
            }
            if (cancel_ != nullptr && cancel_->HasBeenNotified()) {
                return true;
            }
            for (const std::string& name : server_names_) {
                const ServerQueue& q = queues_.at(name);
                if (!q.pending_indices.empty() && q.active_workers < q.max_connections) {
                    return true;
                }
            }
            return false;
        };

        absl::MutexLock lock(mu_);
        for (;;) {
            while (!mu_.AwaitWithTimeout(absl::Condition(&has_work_or_done),
                                         absl::Milliseconds(100))) {
                // Periodic wakeup ensures external cancel notification is noticed promptly.
            }
            if (stop_requested_ || remaining_jobs_ == 0 ||
                (cancel_ != nullptr && cancel_->HasBeenNotified())) {
                return std::nullopt;
            }
            if (auto picked = PickNextLocked(warm_sessions); picked.has_value()) {
                return picked;
            }
        }
    }

    void ReleaseSlot(const std::string& server_name) {
        absl::MutexLock lock(mu_);
        auto it = queues_.find(server_name);
        if (it != queues_.end() && it->second.active_workers > 0) {
            --it->second.active_workers;
        }
    }

    void CompleteJob(std::size_t job_idx, JobOutcome outcome, bool failed, bool cancelled) {
        absl::MutexLock lock(mu_);
        outcomes_[job_idx] = std::move(outcome);
        if (cancelled || (fail_fast_ && failed)) {
            stop_requested_ = true;
        }
    }

    void RecordException(const std::exception_ptr& ex) {
        absl::MutexLock lock(mu_);
        if (!first_exception_) {
            first_exception_ = ex;
        }
        stop_requested_ = true;
    }

    void RethrowIfException() {
        std::exception_ptr ex;
        {
            absl::MutexLock lock(mu_);
            ex = first_exception_;
        }
        if (ex) {
            std::rethrow_exception(ex);
        }
    }

    std::vector<JobOutcome> TakeOutcomes() {
        absl::MutexLock lock(mu_);
        return std::move(outcomes_);
    }

private:
    struct ServerQueue {
        int max_connections = defaults::kMaxConnectionsPerServer;
        int active_workers = 0;
        std::deque<std::size_t> pending_indices;
    };

    std::optional<AcquiredJob> PickNextLocked(const SessionMap& warm_sessions)
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
        // Prefer a server for which this worker already holds a warm session.
        for (const auto& [srv_name, sess] : warm_sessions) {
            auto it = queues_.find(srv_name);
            if (it != queues_.end() && !it->second.pending_indices.empty() &&
                it->second.active_workers < it->second.max_connections) {
                const std::size_t idx = it->second.pending_indices.front();
                it->second.pending_indices.pop_front();
                ++it->second.active_workers;
                --remaining_jobs_;
                return AcquiredJob{idx, srv_name};
            }
        }

        // Otherwise pick next eligible server in round-robin order.
        const std::size_t n = server_names_.size();
        for (std::size_t offset = 0; offset < n; ++offset) {
            const std::size_t pos = (round_robin_cursor_ + offset) % n;
            const std::string& srv_name = server_names_[pos];
            ServerQueue& q = queues_.at(srv_name);
            if (!q.pending_indices.empty() && q.active_workers < q.max_connections) {
                const std::size_t idx = q.pending_indices.front();
                q.pending_indices.pop_front();
                ++q.active_workers;
                --remaining_jobs_;
                round_robin_cursor_ = (pos + 1) % n;
                return AcquiredJob{idx, srv_name};
            }
        }
        return std::nullopt;
    }

    const absl::Notification* cancel_ = nullptr;
    bool fail_fast_ = false;
    int total_server_slots_ = 0;

    absl::Mutex mu_;
    std::vector<std::string> server_names_ ABSL_GUARDED_BY(mu_);
    absl::flat_hash_map<std::string, ServerQueue> queues_ ABSL_GUARDED_BY(mu_);
    std::size_t remaining_jobs_ ABSL_GUARDED_BY(mu_) = 0;
    std::size_t round_robin_cursor_ ABSL_GUARDED_BY(mu_) = 0;
    bool stop_requested_ ABSL_GUARDED_BY(mu_) = false;
    std::exception_ptr first_exception_ ABSL_GUARDED_BY(mu_);
    std::vector<JobOutcome> outcomes_ ABSL_GUARDED_BY(mu_);
};

JobOutcome ExecuteJobWithRetries(std::size_t job_idx, const ScheduledJob& job,
                                 const std::string& server_name, SessionMap* local_sessions,
                                 const WorkerSessionFactory& session_factory,
                                 const RetryPolicy& retry_policy,
                                 const absl::Notification* cancel) {
    JobOutcome outcome;
    outcome.job_index = job_idx;
    outcome.task_name = job.task_name;
    outcome.server_name = server_name;

    if (job.server == nullptr) {
        outcome.results.push_back(MakeJobStatusResult(
            server_name, job, absl::InvalidArgumentError("Scheduled job has null server config")));
        return outcome;
    }

    auto& session = (*local_sessions)[server_name];
    if (!session) {
        session = session_factory(*job.server, cancel);
    }
    if (!session) {
        outcome.results.push_back(MakeJobStatusResult(
            server_name, job, absl::InternalError("Worker session factory returned null")));
        return outcome;
    }

    for (int attempt = 0;; ++attempt) {
        if (cancel != nullptr && cancel->HasBeenNotified()) {
            outcome.connect_or_auth_error = false;
            outcome.results = {
                MakeJobStatusResult(server_name, job, absl::CancelledError("Transfer cancelled"))};
            return outcome;
        }

        outcome.attempts = attempt + 1;
        outcome.connect_or_auth_error = false;

        const absl::Time attempt_start = absl::Now();
        absl::Status conn_st = session->EnsureConnected();
        if (!conn_st.ok()) {
            outcome.results = {
                MakeJobStatusResult(server_name, job, conn_st, absl::Now() - attempt_start)};
            outcome.connect_or_auth_error = IsConnectOrAuthStatus(conn_st);

            if (retry_policy.ShouldRetry(attempt, conn_st)) {
                const absl::Duration backoff = retry_policy.NextDelay(attempt);
                YSFTP_LOG_WARN << absl::StrFormat(
                    "[RETRY] [%s] %s connect failed (%s); retrying in %.1fs (%d/%d)", server_name,
                    job.task_name, conn_st.message(), absl::ToDoubleSeconds(backoff), attempt + 1,
                    retry_policy.max_retries());
                session->ResetConnection();
                if (!WaitForRetryBackoff(backoff, cancel)) {
                    outcome.connect_or_auth_error = false;
                    outcome.results = {MakeJobStatusResult(
                        server_name, job, absl::CancelledError("Transfer cancelled"))};
                    return outcome;
                }
                continue;
            }
            if (IsRetryableError(conn_st)) {
                session->ResetConnection();
            }
            return outcome;
        }

        std::vector<TransferResult> results = session->Execute(job);
        const bool cancelled = HasCancellation(results);
        const absl::Status retryable_err =
            cancelled ? absl::OkStatus() : FirstRetryableError(results);
        outcome.results = std::move(results);

        if (!retryable_err.ok() && retry_policy.ShouldRetry(attempt, retryable_err)) {
            const absl::Duration backoff = retry_policy.NextDelay(attempt);
            YSFTP_LOG_WARN << absl::StrFormat(
                "[RETRY] [%s] %s transient transfer error; reconnecting in %.1fs (%d/%d)",
                server_name, job.task_name, absl::ToDoubleSeconds(backoff), attempt + 1,
                retry_policy.max_retries());
            session->ResetConnection();
            if (!WaitForRetryBackoff(backoff, cancel)) {
                outcome.results = {MakeJobStatusResult(server_name, job,
                                                       absl::CancelledError("Transfer cancelled"))};
                return outcome;
            }
            continue;
        }
        if (!retryable_err.ok()) {
            session->ResetConnection();
        }
        return outcome;
    }
}

void RunWorkerLoop(const std::vector<ScheduledJob>& jobs, JobDispatcher* dispatcher,
                   const WorkerSessionFactory& session_factory, const RetryPolicy& retry_policy,
                   const absl::Notification* cancel, const JobCompletionCallback& on_complete) {
    SessionMap local_sessions;

    while (auto acquired = dispatcher->AcquireNext(local_sessions)) {
        const std::string server_name = std::move(acquired->server_name);
        absl::Cleanup release_slot = [dispatcher, &server_name] {
            dispatcher->ReleaseSlot(server_name);
        };

        JobOutcome outcome =
            ExecuteJobWithRetries(acquired->index, jobs[acquired->index], server_name,
                                  &local_sessions, session_factory, retry_policy, cancel);
        if (on_complete) {
            on_complete(outcome);
        }

        const bool failed = HasAnyFailure(outcome.results);
        const bool cancelled = HasCancellation(outcome.results);
        dispatcher->CompleteJob(acquired->index, std::move(outcome), failed, cancelled);
    }
}

}  // namespace

TransferAction CommandAction(const TransferCommand& cmd) {
    return std::visit(Overloaded{
                          [](const UploadPathCommand&) { return TransferAction::kUpload; },
                          [](const DownloadPathCommand&) { return TransferAction::kDownload; },
                          [](const EnsureRemoteDirCommand&) { return TransferAction::kUpload; },
                      },
                      cmd);
}

absl::string_view CommandLocalPath(const TransferCommand& cmd) {
    return std::visit(
        Overloaded{
            [](const UploadPathCommand& c) -> absl::string_view { return c.local_path; },
            [](const DownloadPathCommand& c) -> absl::string_view { return c.local_path; },
            [](const EnsureRemoteDirCommand& c) -> absl::string_view { return c.local_path; },
        },
        cmd);
}

absl::string_view CommandRemotePath(const TransferCommand& cmd) {
    return std::visit(
        Overloaded{
            [](const UploadPathCommand& c) -> absl::string_view { return c.remote_path; },
            [](const DownloadPathCommand& c) -> absl::string_view { return c.remote_path; },
            [](const EnsureRemoteDirCommand& c) -> absl::string_view { return c.remote_path; },
        },
        cmd);
}

std::vector<TransferResult> ExecuteTransferCommand(SftpConnection& conn,
                                                   const TransferCommand& cmd) {
    return std::visit(Overloaded{
                          [&conn](const UploadPathCommand& c) {
                              return conn.PutPath(c.local_path, c.remote_path, c.options);
                          },
                          [&conn](const DownloadPathCommand& c) {
                              return conn.GetPath(c.remote_path, c.local_path, c.options);
                          },
                          [&conn](const EnsureRemoteDirCommand& c) {
                              return std::vector<TransferResult>{
                                  conn.EnsureRemoteDir(c.local_path, c.remote_path)};
                          },
                      },
                      cmd);
}

std::vector<JobOutcome> RunScheduledJobs(const std::vector<ScheduledJob>& jobs,
                                         const SchedulerOptions& options,
                                         const WorkerSessionFactory& session_factory,
                                         const JobCompletionCallback& on_complete) {
    if (jobs.empty()) {
        return {};
    }

    if (!session_factory) {
        std::vector<JobOutcome> error_outcomes;
        error_outcomes.reserve(jobs.size());
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const ScheduledJob& job = jobs[i];
            const std::string srv_name = job.server != nullptr ? job.server->name : "";
            JobOutcome outcome;
            outcome.job_index = i;
            outcome.task_name = job.task_name;
            outcome.server_name = srv_name;
            outcome.results.push_back(MakeJobStatusResult(
                srv_name, job, absl::InvalidArgumentError("Worker session factory is null")));
            if (on_complete) {
                on_complete(outcome);
            }
            error_outcomes.push_back(std::move(outcome));
        }
        return error_outcomes;
    }

    const ExponentialBackoffRetryPolicy default_retry_policy(options.max_retries,
                                                             options.initial_backoff);
    const RetryPolicy& retry_policy =
        options.retry_policy != nullptr ? *options.retry_policy : default_retry_policy;

    JobDispatcher dispatcher(jobs, options.cancel, options.fail_fast);
    const int worker_count = dispatcher.ComputeWorkerCount(options.max_concurrency, jobs.size());

    if (worker_count == 1) {
        RunWorkerLoop(jobs, &dispatcher, session_factory, retry_policy, options.cancel,
                      on_complete);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(static_cast<std::size_t>(worker_count));
        absl::Cleanup join_workers = [&workers] {
            for (std::thread& t : workers) {
                if (t.joinable()) {
                    t.join();
                }
            }
        };
        for (int i = 0; i < worker_count; ++i) {
            workers.emplace_back([&jobs, &dispatcher, &session_factory, &retry_policy,
                                  cancel = options.cancel, &on_complete] {
                try {
                    RunWorkerLoop(jobs, &dispatcher, session_factory, retry_policy, cancel,
                                  on_complete);
                } catch (...) {
                    dispatcher.RecordException(std::current_exception());
                }
            });
        }
    }

    dispatcher.RethrowIfException();
    return dispatcher.TakeOutcomes();
}

std::vector<JobOutcome> RunSftpJobs(const std::vector<ScheduledJob>& jobs,
                                    const SchedulerOptions& options,
                                    const JobCompletionCallback& on_complete) {
    WorkerSessionFactory factory = [](const ServerConfig& server,
                                      const absl::Notification* cancel) {
        return std::make_unique<RealSftpWorkerSession>(server, cancel);
    };
    return RunScheduledJobs(jobs, options, factory, on_complete);
}

}  // namespace ysftp
