#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>
#include <variant>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/flags/usage.h"
#include "absl/strings/str_format.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/connection.h"
#include "ysftp/transfer/planner.h"
#include "ysftp/transfer/progress.h"
#include "ysftp/transfer/scheduler.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/signal_handler.h"
#include "ysftp/version.h"

ABSL_FLAG(std::string, config, "", "Path to YAML configuration file.");
ABSL_FLAG(std::string, task, "", "Optional: run only the task with this name.");
ABSL_FLAG(std::string, server, "", "Optional: run only tasks targeting this server.");
ABSL_FLAG(bool, dry_run, false, "Preview planned transfers without connecting or writing files.");
ABSL_FLAG(int, concurrency, ysftp::defaults::kConcurrency,
          "Maximum concurrent transfers across worker threads.");
ABSL_FLAG(bool, no_progress, false, "Disable live transfer progress display.");
ABSL_FLAG(bool, sha256, false, "Compute and display streaming SHA-256 digest for full transfers.");
ABSL_FLAG(std::string, log_level, "info", "Log verbosity level: debug, info, warn, or error.");
ABSL_FLAG(std::string, log_file, "", "Optional path to append formatted log entries.");
ABSL_FLAG(bool, show_version, false, "Print version and dependency banner.");

namespace {

constexpr int kExitOk = 0;
constexpr int kExitConfigError = 1;
constexpr int kExitConnectAuthError = 2;
constexpr int kExitTransferError = 3;
constexpr int kExitInterrupted = 130;

struct ServerSummary {
    int succeeded = 0;
    int skipped = 0;
    int failed = 0;
    std::uint64_t bytes_transferred = 0;
    absl::Duration elapsed = absl::ZeroDuration();
};

absl::StatusOr<ysftp::ScopedLogger> InitCliLogger(bool show_version, bool dry_run) {
    auto parsed_level = ysftp::ParseLogLevel(absl::GetFlag(FLAGS_log_level));
    if (!parsed_level.ok()) {
        auto fallback = ysftp::ScopedLogger::Init({});
        if (fallback.ok()) {
            YSFTP_LOG_ERROR << parsed_level.status().message();
        }
        return parsed_level.status();
    }

    ysftp::LogOptions log_opts;
    log_opts.level = *parsed_level;
    // Explicit query/preview modes always require at least INFO output so results aren't hidden.
    if ((show_version || dry_run) && log_opts.level > ysftp::LogLevel::kInfo) {
        log_opts.level = ysftp::LogLevel::kInfo;
    }
    log_opts.log_file = absl::GetFlag(FLAGS_log_file);

    auto logger = ysftp::ScopedLogger::Init(log_opts);
    if (!logger.ok()) {
        auto fallback = ysftp::ScopedLogger::Init({});
        if (fallback.ok()) {
            YSFTP_LOG_ERROR << logger.status().message();
        }
    }
    return logger;
}

void LogJobOutcome(const ysftp::JobOutcome& outcome) {
    for (const ysftp::TransferResult& res : outcome.results) {
        if (absl::IsCancelled(res.status)) {
            continue;
        }
        if (res.status.ok()) {
            const std::string& src_display =
                res.action == ysftp::TransferAction::kUpload ? res.local_path : res.remote_path;
            const std::string& dst_display =
                res.action == ysftp::TransferAction::kUpload ? res.remote_path : res.local_path;
            if (res.skipped) {
                YSFTP_LOG_INFO << absl::StrFormat("[SKIP] [%s] %s: %s -> %s (%s)", res.server_name,
                                                  ysftp::ToString(res.action), src_display,
                                                  dst_display, res.skip_reason);
            } else {
                const double secs = absl::ToDoubleSeconds(res.elapsed);
                std::string extra;
                if (res.resumed_from > 0) {
                    absl::StrAppendFormat(&extra, ", resumed from %s",
                                          ysftp::FormatBytes(res.resumed_from));
                }
                if (!res.sha256.empty()) {
                    absl::StrAppendFormat(&extra, ", sha256=%s", res.sha256);
                }
                if (outcome.attempts > 1) {
                    absl::StrAppendFormat(&extra, ", attempts=%d", outcome.attempts);
                }
                YSFTP_LOG_INFO << absl::StrFormat(
                    "[OK] [%s] %s: %s -> %s (%s in %.2fs%s)", res.server_name,
                    ysftp::ToString(res.action), src_display, dst_display,
                    ysftp::FormatBytes(res.bytes_transferred), secs, extra);
            }
        } else {
            const absl::string_view phase =
                outcome.connect_or_auth_error ? "connect" : ysftp::ToString(res.action);
            YSFTP_LOG_ERROR << absl::StrFormat("[FAIL] [%s] %s (%s): %s", res.server_name,
                                               outcome.task_name, phase, res.status.message());
        }
    }
}

void LogPerServerSummary(const std::vector<std::string>& server_order,
                         const absl::flat_hash_map<std::string, ServerSummary>& per_server) {
    if (per_server.size() <= 1) {
        return;
    }
    YSFTP_LOG_INFO << "Per-server summary:";
    for (const std::string& name : server_order) {
        const auto it = per_server.find(name);
        if (it == per_server.end()) {
            continue;
        }
        const ServerSummary& s = it->second;
        YSFTP_LOG_INFO << absl::StrFormat(
            "  %-16s ok=%d  skip=%d  fail=%d  bytes=%s  time=%.2fs", name, s.succeeded, s.skipped,
            s.failed, ysftp::FormatBytes(s.bytes_transferred), absl::ToDoubleSeconds(s.elapsed));
    }
}

int SummarizeAndComputeExitCode(const ysftp::AppConfig& config,
                                const std::vector<ysftp::PlanError>& preflight_errors,
                                const std::vector<ysftp::JobOutcome>& outcomes, bool interrupted) {
    absl::flat_hash_map<std::string, ServerSummary> per_server;
    int succeeded = 0;
    int skipped = 0;
    int failed = static_cast<int>(preflight_errors.size());
    bool saw_connect_auth_error = false;
    bool saw_transfer_error = !preflight_errors.empty();

    for (const ysftp::PlanError& err : preflight_errors) {
        ++per_server[err.server_name].failed;
    }

    for (const ysftp::JobOutcome& outcome : outcomes) {
        if (outcome.results.empty() || outcome.server_name.empty()) {
            continue;
        }
        ServerSummary& srv_summary = per_server[outcome.server_name];
        for (const ysftp::TransferResult& res : outcome.results) {
            if (absl::IsCancelled(res.status)) {
                continue;
            }
            srv_summary.elapsed += res.elapsed;
            if (res.status.ok()) {
                if (res.skipped) {
                    ++skipped;
                    ++srv_summary.skipped;
                } else {
                    ++succeeded;
                    ++srv_summary.succeeded;
                    srv_summary.bytes_transferred += res.bytes_transferred;
                }
            } else {
                ++failed;
                ++srv_summary.failed;
                if (outcome.connect_or_auth_error) {
                    saw_connect_auth_error = true;
                } else {
                    saw_transfer_error = true;
                }
            }
        }
    }

    LogPerServerSummary(config.server_order, per_server);

    if (interrupted) {
        YSFTP_LOG_WARN << absl::StrFormat(
            "Interrupted by signal. Summary: %d succeeded, %d skipped, %d failed", succeeded,
            skipped, failed);
        return kExitInterrupted;
    }

    YSFTP_LOG_INFO << absl::StrFormat("Summary: %d succeeded, %d skipped, %d failed", succeeded,
                                      skipped, failed);
    if (failed == 0) {
        return kExitOk;
    }
    if (saw_connect_auth_error && !saw_transfer_error) {
        return kExitConnectAuthError;
    }
    return kExitTransferError;
}

int RunMain(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    const std::string banner = ysftp::BuildVersionBanner();
    absl::SetProgramUsageMessage(banner);
    const std::vector<char*> positional_args = absl::ParseCommandLine(argc, argv);

    const bool show_version = absl::GetFlag(FLAGS_show_version);
    const bool dry_run = absl::GetFlag(FLAGS_dry_run);
    auto logger = InitCliLogger(show_version, dry_run);
    if (!logger.ok()) {
        return kExitConfigError;
    }

    if (positional_args.size() > 1) {
        YSFTP_LOG_ERROR << "Unexpected positional argument '" << positional_args[1]
                        << "'. Use --config=<path> to specify the YAML config file.";
        return kExitConfigError;
    }
    if (show_version) {
        YSFTP_LOG_INFO << banner;
        return kExitOk;
    }

    const int concurrency = absl::GetFlag(FLAGS_concurrency);
    if (concurrency <= 0) {
        YSFTP_LOG_ERROR << "--concurrency must be a positive integer.";
        return kExitConfigError;
    }

    const std::string config_path = absl::GetFlag(FLAGS_config);
    if (config_path.empty()) {
        YSFTP_LOG_ERROR << "--config=<path> is required. Run with --show_version or --help.";
        return kExitConfigError;
    }

    auto config = ysftp::LoadConfigFromFile(config_path);
    if (!config.ok()) {
        YSFTP_LOG_ERROR << "Config error: " << config.status().message();
        return kExitConfigError;
    }
    YSFTP_LOG_DEBUG << '\n' << ysftp::RedactedConfigSummary(*config);

    const ysftp::PlanFilter filter{absl::GetFlag(FLAGS_task), absl::GetFlag(FLAGS_server)};
    const std::vector<ysftp::PlannedTask> plan = ysftp::TransferPlanner::BuildPlan(*config, filter);
    if (plan.empty()) {
        YSFTP_LOG_ERROR << "No tasks matched the specified filters.";
        return kExitConfigError;
    }
    if (dry_run) {
        ysftp::TransferPlanner::LogDryRunPreview(plan);
        return kExitOk;
    }

    ysftp::SignalInterruptWatcher signal_watcher;
    ysftp::ProgressReporter progress(/*enabled=*/!absl::GetFlag(FLAGS_no_progress));

    ysftp::JobBuildOptions build_opts;
    build_opts.compute_sha256 = absl::GetFlag(FLAGS_sha256);
    build_opts.cancel = signal_watcher.cancel_token();

    ysftp::JobBuildResult built = ysftp::TransferPlanner::ExpandToJobs(plan, build_opts);
    for (const ysftp::PlanError& err : built.preflight_errors) {
        YSFTP_LOG_ERROR << absl::StrFormat("[FAIL] [%s] %s (upload): %s", err.server_name,
                                           err.task_name, err.status.message());
    }
    if (built.cancelled || signal_watcher.interrupted()) {
        return SummarizeAndComputeExitCode(*config, built.preflight_errors, {},
                                           /*interrupted=*/true);
    }

    // Enable live single-file progress bar only when executing serially so concurrent workers
    // do not fight over a single TTY status line.
    if (concurrency == 1 || built.jobs.size() <= 1) {
        for (ysftp::ScheduledJob& job : built.jobs) {
            if (auto* up = std::get_if<ysftp::UploadPathCommand>(&job.command)) {
                up->options.progress = &progress;
            } else if (auto* dn = std::get_if<ysftp::DownloadPathCommand>(&job.command)) {
                dn->options.progress = &progress;
            }
        }
    }

    ysftp::SchedulerOptions sched_opts;
    sched_opts.max_concurrency = concurrency;
    sched_opts.max_retries = ysftp::defaults::kMaxRetries;
    sched_opts.initial_backoff = ysftp::defaults::kRetryInitialBackoff;
    sched_opts.fail_fast = ysftp::defaults::kFailFast;
    sched_opts.cancel = signal_watcher.cancel_token();

    const std::vector<ysftp::JobOutcome> outcomes =
        ysftp::RunSftpJobs(built.jobs, sched_opts, LogJobOutcome);

    return SummarizeAndComputeExitCode(*config, built.preflight_errors, outcomes,
                                       signal_watcher.interrupted());
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        return RunMain(argc, argv);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "Fatal error: %s\n", ex.what());
        return kExitTransferError;
    } catch (...) {
        std::fprintf(stderr, "Fatal error: unhandled unknown exception\n");
        return kExitTransferError;
    }
}
