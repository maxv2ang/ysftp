#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>
#include <variant>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "ysftp/cli.h"
#include "ysftp/config/config.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/connection.h"
#include "ysftp/transfer/planner.h"
#include "ysftp/transfer/progress.h"
#include "ysftp/transfer/scheduler.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/platform.h"
#include "ysftp/util/signal_handler.h"
#include "ysftp/version.h"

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

absl::StatusOr<ysftp::ScopedLogger> InitCliLogger(const ysftp::CliOptions& cli,
                                                  absl::string_view banner) {
    auto parsed_level = ysftp::ParseLogLevel(cli.log_level);
    if (!parsed_level.ok()) {
        absl::FPrintF(stderr, "Error: %s\n\n", parsed_level.status().message());
        ysftp::PrintHelp(stderr, banner);
        return parsed_level.status();
    }

    ysftp::LogOptions log_opts;
    log_opts.level = *parsed_level;
    // Explicit preview mode always requires at least INFO output so results aren't hidden.
    if (cli.dry_run && log_opts.level > ysftp::LogLevel::kInfo) {
        log_opts.level = ysftp::LogLevel::kInfo;
    }
    log_opts.log_file = cli.log_file;

    auto logger = ysftp::ScopedLogger::Init(log_opts);
    if (!logger.ok()) {
        absl::FPrintF(stderr, "Error: %s\n", logger.status().message());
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
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    ysftp::InitConsole();

    const std::string banner = ysftp::BuildVersionBanner();
    const ysftp::CliParseResult parsed = ysftp::ParseCliCommandLine(argc, argv, banner);
    if (parsed.early_action == ysftp::EarlyCliAction::kHelp) {
        ysftp::PrintHelp(stdout, banner);
        return kExitOk;
    }
    if (parsed.early_action == ysftp::EarlyCliAction::kVersion) {
        absl::PrintF("%s\n", banner);
        return kExitOk;
    }
    if (!parsed.ok()) {
        absl::FPrintF(stderr, "Error: %s\n\n", parsed.error_message);
        ysftp::PrintHelp(stderr, banner);
        return kExitConfigError;
    }

    const ysftp::CliOptions& cli = parsed.options;
    auto logger = InitCliLogger(cli, banner);
    if (!logger.ok()) {
        return kExitConfigError;
    }

    auto config = ysftp::LoadConfigFromFile(cli.config_path);
    if (!config.ok()) {
        YSFTP_LOG_ERROR << "Config error: " << config.status().message();
        return kExitConfigError;
    }
    YSFTP_LOG_DEBUG << '\n' << ysftp::RedactedConfigSummary(*config);

    const ysftp::PlanFilter filter{cli.task_filter, cli.server_filter};
    const std::vector<ysftp::PlannedTask> plan = ysftp::TransferPlanner::BuildPlan(*config, filter);
    if (plan.empty()) {
        YSFTP_LOG_ERROR << "No tasks matched the specified filters.";
        return kExitConfigError;
    }
    if (cli.dry_run) {
        ysftp::TransferPlanner::LogDryRunPreview(plan);
        return kExitOk;
    }

    ysftp::SignalInterruptWatcher signal_watcher;
    ysftp::ProgressReporter progress(/*enabled=*/!cli.no_progress);

    ysftp::JobBuildOptions build_opts;
    build_opts.compute_sha256 = cli.sha256;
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
    if (cli.concurrency == 1 || built.jobs.size() <= 1) {
        for (ysftp::ScheduledJob& job : built.jobs) {
            if (auto* up = std::get_if<ysftp::UploadPathCommand>(&job.command)) {
                up->options.progress = &progress;
            } else if (auto* dn = std::get_if<ysftp::DownloadPathCommand>(&job.command)) {
                dn->options.progress = &progress;
            }
        }
    }

    ysftp::SchedulerOptions sched_opts;
    sched_opts.max_concurrency = cli.concurrency;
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
