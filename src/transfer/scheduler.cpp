#include "ysftp/transfer/scheduler.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <utility>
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

bool IsConnectOrAuthStatus(const absl::Status& status) {
    return absl::IsUnauthenticated(status) || absl::IsUnavailable(status) ||
           absl::IsDeadlineExceeded(status) || absl::IsPermissionDenied(status);
}

bool HasRetryableResult(const std::vector<TransferResult>& results) {
    for (const TransferResult& res : results) {
        if (!res.status.ok() && IsRetryableError(res.status)) {
            return true;
        }
    }
    return false;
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
    res.action = job.action;
    res.local_path = job.action == TransferAction::kUpload ? job.from : job.to;
    res.remote_path = job.action == TransferAction::kUpload ? job.to : job.from;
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
        if (job.create_empty_dir_only) {
            return {conn_.EnsureRemoteDir(job.from, job.to)};
        }
        if (job.action == TransferAction::kUpload) {
            return conn_.PutPath(job.from, job.to, job.transfer_options);
        }
        return conn_.GetPath(job.from, job.to, job.transfer_options);
    }

private:
    SftpConnection conn_;
};

struct ServerQueue {
    int max_connections = defaults::kMaxConnectionsPerServer;
    int active_workers = 0;
    std::deque<std::size_t> pending_indices;
};

struct SchedulerState {
    absl::Mutex mu;
    std::vector<std::string> server_names ABSL_GUARDED_BY(mu);
    absl::flat_hash_map<std::string, ServerQueue> queues ABSL_GUARDED_BY(mu);
    std::size_t remaining_jobs ABSL_GUARDED_BY(mu) = 0;
    std::size_t round_robin_cursor ABSL_GUARDED_BY(mu) = 0;
    bool stop_requested ABSL_GUARDED_BY(mu) = false;
    std::vector<JobOutcome> outcomes ABSL_GUARDED_BY(mu);
};

}  // namespace

bool IsRetryableError(const absl::Status& status) {
    switch (status.code()) {
        case absl::StatusCode::kUnavailable:
        case absl::StatusCode::kDeadlineExceeded:
        case absl::StatusCode::kAborted:
            return true;
        default:
            return false;
    }
}

absl::Duration ComputeRetryBackoff(int attempt, absl::Duration initial_backoff) {
    if (initial_backoff <= absl::ZeroDuration()) {
        return absl::ZeroDuration();
    }
    const int clamped_attempt = std::clamp(attempt, 0, 10);
    const std::int64_t factor = std::int64_t{1} << clamped_attempt;
    return initial_backoff * factor;
}

bool WaitForRetryBackoff(absl::Duration delay, const absl::Notification* cancel) {
    if (cancel != nullptr && cancel->HasBeenNotified()) {
        return false;
    }
    if (delay <= absl::ZeroDuration()) {
        return true;
    }
    if (cancel != nullptr) {
        return !cancel->WaitForNotificationWithTimeout(delay);
    }
    absl::SleepFor(delay);
    return true;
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

    const int max_retries = std::max(0, options.max_retries);
    const int global_limit = std::max(1, options.max_concurrency);

    SchedulerState state;
    int total_server_slots = 0;
    {
        absl::MutexLock lock(state.mu);
        state.outcomes.resize(jobs.size());
        state.remaining_jobs = jobs.size();
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            const ScheduledJob& job = jobs[i];
            const std::string srv_name = job.server != nullptr ? job.server->name : "";
            state.outcomes[i].job_index = i;
            state.outcomes[i].task_name = job.task_name;
            state.outcomes[i].server_name = srv_name;

            auto [it, inserted] = state.queues.try_emplace(srv_name);
            if (inserted) {
                state.server_names.push_back(srv_name);
                it->second.max_connections =
                    job.server != nullptr ? std::max(1, job.server->max_connections) : 1;
            }
            it->second.pending_indices.push_back(i);
        }
        for (const std::string& name : state.server_names) {
            const ServerQueue& q = state.queues.at(name);
            total_server_slots +=
                std::min<int>(q.max_connections, static_cast<int>(q.pending_indices.size()));
        }
    }

    const int worker_count =
        std::max(1, std::min({global_limit, total_server_slots, static_cast<int>(jobs.size())}));

    auto worker_fn = [&jobs, &options, &session_factory, &on_complete, &state, max_retries]() {
        absl::flat_hash_map<std::string, std::unique_ptr<WorkerSession>> local_sessions;

        auto has_work_or_done = [&state, &options]() ABSL_EXCLUSIVE_LOCKS_REQUIRED(state.mu) {
            if (state.stop_requested || state.remaining_jobs == 0) {
                return true;
            }
            if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
                return true;
            }
            for (const std::string& name : state.server_names) {
                const ServerQueue& q = state.queues.at(name);
                if (!q.pending_indices.empty() && q.active_workers < q.max_connections) {
                    return true;
                }
            }
            return false;
        };

        for (;;) {
            std::size_t job_idx = 0;
            std::string picked_server;
            bool got_job = false;

            {
                absl::MutexLock lock(state.mu);
                while (!state.mu.AwaitWithTimeout(absl::Condition(&has_work_or_done),
                                                  absl::Milliseconds(100))) {
                    // Periodic wakeup ensures external cancel notification is noticed promptly.
                }

                if (state.stop_requested || state.remaining_jobs == 0 ||
                    (options.cancel != nullptr && options.cancel->HasBeenNotified())) {
                    break;
                }

                // Prefer a server for which this worker already holds a warm session.
                for (const auto& [srv_name, sess] : local_sessions) {
                    auto it = state.queues.find(srv_name);
                    if (it != state.queues.end() && !it->second.pending_indices.empty() &&
                        it->second.active_workers < it->second.max_connections) {
                        job_idx = it->second.pending_indices.front();
                        it->second.pending_indices.pop_front();
                        ++it->second.active_workers;
                        --state.remaining_jobs;
                        picked_server = srv_name;
                        got_job = true;
                        break;
                    }
                }

                // Otherwise pick next eligible server in round-robin order.
                if (!got_job && !state.server_names.empty()) {
                    const std::size_t n = state.server_names.size();
                    for (std::size_t offset = 0; offset < n; ++offset) {
                        const std::size_t pos = (state.round_robin_cursor + offset) % n;
                        const std::string& srv_name = state.server_names[pos];
                        ServerQueue& q = state.queues.at(srv_name);
                        if (!q.pending_indices.empty() && q.active_workers < q.max_connections) {
                            job_idx = q.pending_indices.front();
                            q.pending_indices.pop_front();
                            ++q.active_workers;
                            --state.remaining_jobs;
                            state.round_robin_cursor = (pos + 1) % n;
                            picked_server = srv_name;
                            got_job = true;
                            break;
                        }
                    }
                }
            }

            if (!got_job) {
                continue;
            }

            // Guarantee active_workers is decremented on every exit path.
            auto release_slot = absl::MakeCleanup([&state, &picked_server] {
                absl::MutexLock lock(state.mu);
                auto it = state.queues.find(picked_server);
                if (it != state.queues.end() && it->second.active_workers > 0) {
                    --it->second.active_workers;
                }
            });

            const ScheduledJob& job = jobs[job_idx];
            JobOutcome outcome;
            outcome.job_index = job_idx;
            outcome.task_name = job.task_name;
            outcome.server_name = picked_server;

            if (job.server == nullptr) {
                outcome.results.push_back(MakeJobStatusResult(
                    picked_server, job,
                    absl::InvalidArgumentError("Scheduled job has null server config")));
            } else {
                auto& session = local_sessions[picked_server];
                if (!session) {
                    session = session_factory(*job.server, options.cancel);
                }

                if (!session) {
                    outcome.results.push_back(MakeJobStatusResult(
                        picked_server, job,
                        absl::InternalError("Worker session factory returned null")));
                } else {
                    for (int attempt = 0; attempt <= max_retries; ++attempt) {
                        if (options.cancel != nullptr && options.cancel->HasBeenNotified()) {
                            outcome.connect_or_auth_error = false;
                            outcome.results = {MakeJobStatusResult(
                                picked_server, job, absl::CancelledError("Transfer cancelled"))};
                            break;
                        }

                        outcome.attempts = attempt + 1;
                        outcome.connect_or_auth_error = false;

                        const absl::Time attempt_start = absl::Now();
                        absl::Status conn_st = session->EnsureConnected();
                        if (!conn_st.ok()) {
                            outcome.results = {MakeJobStatusResult(picked_server, job, conn_st,
                                                                   absl::Now() - attempt_start)};
                            outcome.connect_or_auth_error = IsConnectOrAuthStatus(conn_st);

                            if (attempt < max_retries && IsRetryableError(conn_st)) {
                                const absl::Duration backoff =
                                    ComputeRetryBackoff(attempt, options.initial_backoff);
                                YSFTP_LOG_WARN << absl::StrFormat(
                                    "[RETRY] [%s] %s connect failed (%s); retrying in %.1fs "
                                    "(%d/%d)",
                                    picked_server, job.task_name, conn_st.message(),
                                    absl::ToDoubleSeconds(backoff), attempt + 1, max_retries);
                                session->ResetConnection();
                                if (!WaitForRetryBackoff(backoff, options.cancel)) {
                                    outcome.connect_or_auth_error = false;
                                    outcome.results = {MakeJobStatusResult(
                                        picked_server, job,
                                        absl::CancelledError("Transfer cancelled"))};
                                    break;
                                }
                                continue;
                            }
                            if (IsRetryableError(conn_st)) {
                                session->ResetConnection();
                            }
                            break;
                        }

                        std::vector<TransferResult> results = session->Execute(job);
                        const bool cancelled = HasCancellation(results);
                        const bool retryable = !cancelled && HasRetryableResult(results);
                        outcome.results = std::move(results);

                        if (retryable && attempt < max_retries) {
                            const absl::Duration backoff =
                                ComputeRetryBackoff(attempt, options.initial_backoff);
                            YSFTP_LOG_WARN << absl::StrFormat(
                                "[RETRY] [%s] %s transient transfer error; reconnecting in %.1fs "
                                "(%d/%d)",
                                picked_server, job.task_name, absl::ToDoubleSeconds(backoff),
                                attempt + 1, max_retries);
                            session->ResetConnection();
                            if (!WaitForRetryBackoff(backoff, options.cancel)) {
                                outcome.results = {MakeJobStatusResult(
                                    picked_server, job,
                                    absl::CancelledError("Transfer cancelled"))};
                                break;
                            }
                            continue;
                        }
                        if (retryable) {
                            session->ResetConnection();
                        }
                        break;
                    }
                }
            }

            if (on_complete) {
                on_complete(outcome);
            }

            const bool failed = HasAnyFailure(outcome.results);
            const bool cancelled = HasCancellation(outcome.results);
            {
                absl::MutexLock lock(state.mu);
                state.outcomes[job_idx] = std::move(outcome);
                if (cancelled || (options.fail_fast && failed)) {
                    state.stop_requested = true;
                }
            }
        }
    };

    if (worker_count == 1) {
        worker_fn();
    } else {
        std::vector<std::thread> workers;
        workers.reserve(static_cast<std::size_t>(worker_count));
        auto join_workers = absl::MakeCleanup([&workers] {
            for (std::thread& t : workers) {
                if (t.joinable()) {
                    t.join();
                }
            }
        });
        for (int i = 0; i < worker_count; ++i) {
            workers.emplace_back(worker_fn);
        }
        // Destructor of join_workers joins all threads before returning.
    }

    std::vector<JobOutcome> final_outcomes;
    {
        absl::MutexLock lock(state.mu);
        final_outcomes = std::move(state.outcomes);
    }
    return final_outcomes;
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
