#include "ysftp/transfer/scheduler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/synchronization/mutex.h"
#include "absl/synchronization/notification.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace {

ysftp::ServerConfig MakeServer(const std::string& name, int max_connections) {
    ysftp::ServerConfig s;
    s.name = name;
    s.host = "127.0.0.1";
    s.user = "tester";
    s.max_connections = max_connections;
    return s;
}

ysftp::ScheduledJob MakeJob(const std::string& task_name, const ysftp::ServerConfig* server,
                            const std::string& from) {
    ysftp::ScheduledJob job;
    job.task_name = task_name;
    job.server = server;
    job.command = ysftp::UploadPathCommand{from, "/remote/" + from, {}};
    return job;
}

TEST(SchedulerTest, ClassifiesRetryableAndNonRetryableErrors) {
    EXPECT_TRUE(ysftp::IsRetryableError(absl::UnavailableError("reset by peer")));
    EXPECT_TRUE(ysftp::IsRetryableError(absl::DeadlineExceededError("timeout")));
    EXPECT_TRUE(ysftp::IsRetryableError(absl::AbortedError("lock conflict")));

    EXPECT_FALSE(ysftp::IsRetryableError(absl::OkStatus()));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::UnauthenticatedError("bad key")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::PermissionDeniedError("denied")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::NotFoundError("missing file")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::InvalidArgumentError("bad path")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::ResourceExhaustedError("disk full")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::InternalError("local fwrite error")));
    EXPECT_FALSE(ysftp::IsRetryableError(absl::CancelledError("ctrl-c")));
}

TEST(SchedulerTest, ComputesExponentialBackoffWithCap) {
    EXPECT_EQ(ysftp::ComputeRetryBackoff(0, absl::Seconds(1)), absl::Seconds(1));
    EXPECT_EQ(ysftp::ComputeRetryBackoff(1, absl::Seconds(1)), absl::Seconds(2));
    EXPECT_EQ(ysftp::ComputeRetryBackoff(2, absl::Seconds(1)), absl::Seconds(4));
    EXPECT_EQ(ysftp::ComputeRetryBackoff(3, absl::Seconds(1)), absl::Seconds(8));
    EXPECT_EQ(ysftp::ComputeRetryBackoff(100, absl::Seconds(1)), absl::Seconds(1024));
    EXPECT_EQ(ysftp::ComputeRetryBackoff(0, absl::ZeroDuration()), absl::ZeroDuration());
}

TEST(SchedulerTest, EnforcesGlobalAndPerServerConcurrencyLimits) {
    const ysftp::ServerConfig s1 = MakeServer("srv1", /*max_connections=*/2);
    const ysftp::ServerConfig s2 = MakeServer("srv2", /*max_connections=*/1);

    std::vector<ysftp::ScheduledJob> jobs;
    for (int i = 0; i < 6; ++i) {
        jobs.push_back(MakeJob("t1", &s1, "a" + std::to_string(i)));
    }
    for (int i = 0; i < 4; ++i) {
        jobs.push_back(MakeJob("t2", &s2, "b" + std::to_string(i)));
    }

    struct Tracker {
        absl::Mutex mu;
        int global_active ABSL_GUARDED_BY(mu) = 0;
        int global_peak ABSL_GUARDED_BY(mu) = 0;
        absl::flat_hash_map<std::string, int> srv_active ABSL_GUARDED_BY(mu);
        absl::flat_hash_map<std::string, int> srv_peak ABSL_GUARDED_BY(mu);
        int sessions_created ABSL_GUARDED_BY(mu) = 0;
    } tracker;

    class ConcurrencyFakeSession final : public ysftp::WorkerSession {
    public:
        ConcurrencyFakeSession(std::string srv, Tracker* t) : srv_(std::move(srv)), tracker_(t) {}

        absl::Status EnsureConnected() override { return absl::OkStatus(); }
        void ResetConnection() override {}

        std::vector<ysftp::TransferResult> Execute(const ysftp::ScheduledJob& job) override {
            {
                absl::MutexLock lock(tracker_->mu);
                ++tracker_->global_active;
                tracker_->global_peak = std::max(tracker_->global_peak, tracker_->global_active);
                const int active = ++tracker_->srv_active[srv_];
                tracker_->srv_peak[srv_] = std::max(tracker_->srv_peak[srv_], active);
            }
            absl::SleepFor(absl::Milliseconds(15));
            {
                absl::MutexLock lock(tracker_->mu);
                --tracker_->global_active;
                --tracker_->srv_active[srv_];
            }

            ysftp::TransferResult res;
            res.server_name = srv_;
            res.action = ysftp::CommandAction(job.command);
            res.local_path = std::string(ysftp::CommandLocalPath(job.command));
            res.remote_path = std::string(ysftp::CommandRemotePath(job.command));
            res.bytes_transferred = 100;
            res.status = absl::OkStatus();
            return {std::move(res)};
        }

    private:
        std::string srv_;
        Tracker* tracker_;
    };

    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 3;
    opts.max_retries = 0;

    const auto outcomes = ysftp::RunScheduledJobs(
        jobs, opts, [&tracker](const ysftp::ServerConfig& srv, const absl::Notification*) {
            {
                absl::MutexLock lock(tracker.mu);
                ++tracker.sessions_created;
            }
            return std::make_unique<ConcurrencyFakeSession>(srv.name, &tracker);
        });

    ASSERT_EQ(outcomes.size(), jobs.size());
    for (std::size_t i = 0; i < outcomes.size(); ++i) {
        EXPECT_EQ(outcomes[i].job_index, i);
        ASSERT_EQ(outcomes[i].results.size(), 1U);
        EXPECT_TRUE(outcomes[i].results[0].status.ok());
    }

    absl::MutexLock lock(tracker.mu);
    EXPECT_LE(tracker.global_peak, 3);
    EXPECT_LE(tracker.srv_peak["srv1"], 2);
    EXPECT_LE(tracker.srv_peak["srv2"], 1);
    // Sessions should be reused across the 10 jobs rather than creating 10 separate sessions.
    EXPECT_LT(tracker.sessions_created, static_cast<int>(jobs.size()));
}

TEST(SchedulerTest, RetriesTransientErrorsWithReconnectAndStopsOnFatalErrors) {
    const ysftp::ServerConfig srv = MakeServer("web1", 1);
    const std::vector<ysftp::ScheduledJob> jobs = {
        MakeJob("flaky", &srv, "flaky.bin"),
        MakeJob("auth_fail", &srv, "secret.bin"),
    };

    std::atomic<int> flaky_calls{0};
    std::atomic<int> auth_calls{0};
    std::atomic<int> reset_calls{0};

    class RetryFakeSession final : public ysftp::WorkerSession {
    public:
        RetryFakeSession(std::atomic<int>* flaky, std::atomic<int>* auth, std::atomic<int>* resets)
            : flaky_(flaky), auth_(auth), resets_(resets) {}

        absl::Status EnsureConnected() override { return absl::OkStatus(); }
        void ResetConnection() override { resets_->fetch_add(1); }

        std::vector<ysftp::TransferResult> Execute(const ysftp::ScheduledJob& job) override {
            ysftp::TransferResult res;
            res.server_name = job.server->name;
            res.action = ysftp::CommandAction(job.command);
            res.local_path = std::string(ysftp::CommandLocalPath(job.command));
            res.remote_path = std::string(ysftp::CommandRemotePath(job.command));

            if (job.task_name == "flaky") {
                const int n = flaky_->fetch_add(1) + 1;
                res.status =
                    (n < 3) ? absl::UnavailableError("connection reset") : absl::OkStatus();
            } else {
                auth_->fetch_add(1);
                res.status = absl::PermissionDeniedError("permission denied");
            }
            return {std::move(res)};
        }

    private:
        std::atomic<int>* flaky_;
        std::atomic<int>* auth_;
        std::atomic<int>* resets_;
    };

    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 1;
    opts.max_retries = 3;
    opts.initial_backoff = absl::Milliseconds(5);

    const auto outcomes = ysftp::RunScheduledJobs(
        jobs, opts,
        [&flaky_calls, &auth_calls, &reset_calls](const ysftp::ServerConfig&,
                                                  const absl::Notification*) {
            return std::make_unique<RetryFakeSession>(&flaky_calls, &auth_calls, &reset_calls);
        });

    ASSERT_EQ(outcomes.size(), 2U);
    EXPECT_EQ(outcomes[0].attempts, 3);
    EXPECT_TRUE(outcomes[0].results[0].status.ok());
    EXPECT_EQ(flaky_calls.load(), 3);
    EXPECT_EQ(reset_calls.load(), 2);

    // Non-retryable permission error must fail on first attempt with zero retries.
    EXPECT_EQ(outcomes[1].attempts, 1);
    EXPECT_TRUE(absl::IsPermissionDenied(outcomes[1].results[0].status));
    EXPECT_EQ(auth_calls.load(), 1);
}

TEST(SchedulerTest, CancelsImmediatelyDuringRetryBackoff) {
    const ysftp::ServerConfig srv = MakeServer("slow", 1);
    const std::vector<ysftp::ScheduledJob> jobs = {MakeJob("retry_wait", &srv, "big.bin")};

    absl::Notification cancel;
    std::thread canceller([&cancel] {
        absl::SleepFor(absl::Milliseconds(40));
        cancel.Notify();
    });
    auto join_canceller = absl::MakeCleanup([&canceller] {
        if (canceller.joinable()) {
            canceller.join();
        }
    });

    class AlwaysUnavailableSession final : public ysftp::WorkerSession {
    public:
        absl::Status EnsureConnected() override {
            return absl::UnavailableError("network unreachable");
        }
        void ResetConnection() override {}
        std::vector<ysftp::TransferResult> Execute(const ysftp::ScheduledJob&) override {
            return {};
        }
    };

    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 1;
    opts.max_retries = 3;
    opts.initial_backoff = absl::Seconds(10);  // Very long backoff; cancel must abort quickly.
    opts.cancel = &cancel;

    const absl::Time start = absl::Now();
    const auto outcomes = ysftp::RunScheduledJobs(
        jobs, opts, [](const ysftp::ServerConfig&, const absl::Notification*) {
            return std::make_unique<AlwaysUnavailableSession>();
        });
    const absl::Duration elapsed = absl::Now() - start;

    ASSERT_EQ(outcomes.size(), 1U);
    EXPECT_EQ(outcomes[0].attempts, 1);
    ASSERT_EQ(outcomes[0].results.size(), 1U);
    EXPECT_TRUE(absl::IsCancelled(outcomes[0].results[0].status));
    EXPECT_LT(elapsed, absl::Seconds(2));
}

TEST(SchedulerTest, FailFastStopsRemainingQueuedJobsAndPreservesMetadata) {
    const ysftp::ServerConfig srv = MakeServer("web1", 1);
    const std::vector<ysftp::ScheduledJob> jobs = {
        MakeJob("first_fail", &srv, "a.bin"),
        MakeJob("second_skipped", &srv, "b.bin"),
        MakeJob("third_skipped", &srv, "c.bin"),
    };

    std::atomic<int> executed{0};

    class FailFirstSession final : public ysftp::WorkerSession {
    public:
        explicit FailFirstSession(std::atomic<int>* count) : count_(count) {}
        absl::Status EnsureConnected() override { return absl::OkStatus(); }
        void ResetConnection() override {}
        std::vector<ysftp::TransferResult> Execute(const ysftp::ScheduledJob& job) override {
            count_->fetch_add(1);
            ysftp::TransferResult res;
            res.server_name = job.server->name;
            res.action = ysftp::CommandAction(job.command);
            res.status = absl::PermissionDeniedError("denied");
            return {std::move(res)};
        }

    private:
        std::atomic<int>* count_;
    };

    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 1;
    opts.max_retries = 0;
    opts.fail_fast = true;

    const auto outcomes = ysftp::RunScheduledJobs(
        jobs, opts, [&executed](const ysftp::ServerConfig&, const absl::Notification*) {
            return std::make_unique<FailFirstSession>(&executed);
        });

    EXPECT_EQ(executed.load(), 1);
    ASSERT_EQ(outcomes.size(), 3U);
    EXPECT_EQ(outcomes[0].job_index, 0U);
    EXPECT_EQ(outcomes[0].server_name, "web1");
    ASSERT_EQ(outcomes[0].results.size(), 1U);
    EXPECT_TRUE(absl::IsPermissionDenied(outcomes[0].results[0].status));

    // Unstarted jobs retain job_index, task_name, and server_name with empty results.
    EXPECT_EQ(outcomes[1].job_index, 1U);
    EXPECT_EQ(outcomes[1].server_name, "web1");
    EXPECT_TRUE(outcomes[1].results.empty());
    EXPECT_EQ(outcomes[2].job_index, 2U);
    EXPECT_EQ(outcomes[2].server_name, "web1");
    EXPECT_TRUE(outcomes[2].results.empty());
}

TEST(SchedulerTest, HandlesNullSessionFactoryAndNullSessionGracefully) {
    const ysftp::ServerConfig srv = MakeServer("web1", 1);
    const std::vector<ysftp::ScheduledJob> jobs = {MakeJob("j1", &srv, "a.bin")};

    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 2;
    opts.max_retries = 0;

    // Empty factory returns InvalidArgumentError without throwing.
    const auto empty_factory_outcomes = ysftp::RunScheduledJobs(jobs, opts, {});
    ASSERT_EQ(empty_factory_outcomes.size(), 1U);
    ASSERT_EQ(empty_factory_outcomes[0].results.size(), 1U);
    EXPECT_TRUE(absl::IsInvalidArgument(empty_factory_outcomes[0].results[0].status));

    // Factory returning nullptr produces InternalError without dereferencing null.
    const auto null_session_outcomes = ysftp::RunScheduledJobs(
        jobs, opts, [](const ysftp::ServerConfig&, const absl::Notification*) { return nullptr; });
    ASSERT_EQ(null_session_outcomes.size(), 1U);
    ASSERT_EQ(null_session_outcomes[0].results.size(), 1U);
    EXPECT_TRUE(absl::IsInternal(null_session_outcomes[0].results[0].status));
}

TEST(SchedulerTest, SupportsCustomRetryPolicyStrategy) {
    const ysftp::ServerConfig srv = MakeServer("web1", 1);
    const std::vector<ysftp::ScheduledJob> jobs = {MakeJob("no_retry", &srv, "a.bin")};

    std::atomic<int> connect_calls{0};
    class CountingUnavailableSession final : public ysftp::WorkerSession {
    public:
        explicit CountingUnavailableSession(std::atomic<int>* calls) : calls_(calls) {}
        absl::Status EnsureConnected() override {
            calls_->fetch_add(1);
            return absl::UnavailableError("down");
        }
        void ResetConnection() override {}
        std::vector<ysftp::TransferResult> Execute(const ysftp::ScheduledJob&) override {
            return {};
        }

    private:
        std::atomic<int>* calls_;
    };

    const ysftp::NoRetryPolicy no_retry;
    ysftp::SchedulerOptions opts;
    opts.max_concurrency = 1;
    opts.max_retries = 5;  // Overridden by custom RetryPolicy strategy.
    opts.retry_policy = &no_retry;

    const auto outcomes = ysftp::RunScheduledJobs(
        jobs, opts, [&connect_calls](const ysftp::ServerConfig&, const absl::Notification*) {
            return std::make_unique<CountingUnavailableSession>(&connect_calls);
        });

    ASSERT_EQ(outcomes.size(), 1U);
    EXPECT_EQ(outcomes[0].attempts, 1);
    EXPECT_EQ(connect_calls.load(), 1);
}

}  // namespace
