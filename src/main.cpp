#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>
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
#include "ysftp/transfer/progress.h"
#include "ysftp/transfer/scheduler.h"
#include "ysftp/util/local_walk.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"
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

std::string InferLocalDirFallbackName(const std::string& expanded_local) {
    absl::string_view trimmed = expanded_local;
    while (trimmed.size() > 1 && trimmed.back() == '/') {
        trimmed.remove_suffix(1);
    }
    std::string name = std::filesystem::path(std::string(trimmed)).filename().string();
    if (name.empty() || name == "." || name == "..") {
        std::error_code ec;
        const std::filesystem::path canon = std::filesystem::weakly_canonical(expanded_local, ec);
        if (!ec) {
            name = canon.filename().string();
        }
    }
    if (name.empty() || name == "/" || name == "." || name == "..") {
        return "";
    }
    return name;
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

int RunMain(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    const std::string banner = ysftp::BuildVersionBanner();
    absl::SetProgramUsageMessage(banner);
    const std::vector<char*> positional_args = absl::ParseCommandLine(argc, argv);

    auto parsed_level = ysftp::ParseLogLevel(absl::GetFlag(FLAGS_log_level));
    if (!parsed_level.ok()) {
        auto fallback_logger = ysftp::ScopedLogger::Init({});
        if (fallback_logger.ok()) {
            YSFTP_LOG_ERROR << parsed_level.status().message();
        }
        return kExitConfigError;
    }

    const bool show_version = absl::GetFlag(FLAGS_show_version);
    const bool dry_run = absl::GetFlag(FLAGS_dry_run);

    ysftp::LogOptions log_opts;
    log_opts.level = *parsed_level;
    // Explicit query/preview modes always require at least INFO output so results aren't hidden.
    if ((show_version || dry_run) && log_opts.level > ysftp::LogLevel::kInfo) {
        log_opts.level = ysftp::LogLevel::kInfo;
    }
    log_opts.log_file = absl::GetFlag(FLAGS_log_file);

    auto logger = ysftp::ScopedLogger::Init(log_opts);
    if (!logger.ok()) {
        auto fallback_logger = ysftp::ScopedLogger::Init({});
        if (fallback_logger.ok()) {
            YSFTP_LOG_ERROR << logger.status().message();
        }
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

    const std::string filter_task = absl::GetFlag(FLAGS_task);
    const std::string filter_server = absl::GetFlag(FLAGS_server);

    YSFTP_LOG_DEBUG << '\n' << ysftp::RedactedConfigSummary(*config);

    struct PlannedRun {
        const ysftp::TaskConfig* task = nullptr;
        const ysftp::ServerConfig* server = nullptr;
        std::string resolved_from;
        std::string resolved_to;
    };

    std::vector<PlannedRun> plan;
    for (const ysftp::TaskConfig& task : config->tasks) {
        if (!filter_task.empty() && task.name != filter_task) {
            continue;
        }
        for (const std::string& server_name : task.servers) {
            if (!filter_server.empty() && server_name != filter_server) {
                continue;
            }
            const ysftp::ServerConfig& server = config->servers.at(server_name);
            const std::string expanded_from =
                ysftp::ExpandPathTemplate(task.from, server.name, server.host, /*basename=*/"");
            const absl::string_view src_base = ysftp::RemoteBasename(expanded_from);
            const std::string expanded_to =
                ysftp::ExpandPathTemplate(task.to, server.name, server.host, src_base);
            plan.push_back(PlannedRun{&task, &server, expanded_from, expanded_to});
        }
    }

    if (plan.empty()) {
        YSFTP_LOG_ERROR << "No tasks matched the specified filters.";
        return kExitConfigError;
    }

    if (dry_run) {
        YSFTP_LOG_INFO << "[dry-run] Planned " << plan.size() << " transfer task(s):";
        absl::flat_hash_map<std::pair<const ysftp::TaskConfig*, std::string>,
                            ysftp::LocalWalkResult>
            dry_run_walk_cache;
        for (const PlannedRun& item : plan) {
            YSFTP_LOG_INFO << "  [" << item.server->name << "] " << item.task->name << ": "
                           << ysftp::ToString(item.task->action) << " " << item.resolved_from
                           << " -> " << (item.resolved_to.empty() ? "<default>" : item.resolved_to)
                           << " (on_exists=" << ysftp::ToString(item.task->on_exists) << ")";
            if (item.task->action == ysftp::TransferAction::kUpload) {
                const std::string expanded_src = ysftp::ExpandLocalTilde(item.resolved_from);
                std::error_code ec;
                if (std::filesystem::is_directory(expanded_src, ec) && !ec) {
                    const auto cache_key = std::make_pair(item.task, expanded_src);
                    auto [it, inserted] = dry_run_walk_cache.try_emplace(cache_key);
                    if (inserted) {
                        ysftp::LocalWalkOptions walk_opts;
                        walk_opts.include = item.task->include;
                        walk_opts.exclude = item.task->exclude;
                        it->second = ysftp::WalkLocalDirectory(expanded_src, walk_opts);
                    }
                    const ysftp::LocalWalkResult& walk = it->second;
                    for (const ysftp::LocalWalkEntry& entry : walk.entries) {
                        if (entry.is_empty_dir) {
                            YSFTP_LOG_INFO << "      + " << entry.rel_posix << "/ (empty dir)";
                        } else {
                            YSFTP_LOG_INFO << "      + " << entry.rel_posix;
                        }
                    }
                    for (const ysftp::LocalWalkError& err : walk.errors) {
                        YSFTP_LOG_WARN << "      ! " << err.status.message();
                    }
                }
            }
        }
        return kExitOk;
    }

    ysftp::SignalInterruptWatcher signal_watcher;
    ysftp::ProgressReporter progress(/*enabled=*/!absl::GetFlag(FLAGS_no_progress));
    const bool compute_sha256 = absl::GetFlag(FLAGS_sha256);

    // Expand local directory upload tasks into individual file/empty-dir jobs so multi-worker
    // scheduling can parallelize uploads within a single directory and retry failed files cleanly.
    std::vector<ysftp::ScheduledJob> jobs;
    absl::flat_hash_map<std::string, ServerSummary> per_server;
    absl::flat_hash_map<std::pair<const ysftp::TaskConfig*, std::string>, ysftp::LocalWalkResult>
        walk_cache;
    int preflight_failed = 0;

    for (const PlannedRun& item : plan) {
        ysftp::TransferOptions base_opts;
        base_opts.on_exists = item.task->on_exists;
        base_opts.compute_sha256 = compute_sha256;
        base_opts.include = item.task->include;
        base_opts.exclude = item.task->exclude;

        if (item.task->action == ysftp::TransferAction::kUpload) {
            const std::string expanded_src = ysftp::ExpandLocalTilde(item.resolved_from);
            std::error_code ec;
            if (std::filesystem::is_directory(expanded_src, ec) && !ec) {
                std::string remote_root = item.resolved_to;
                if (remote_root.empty()) {
                    remote_root = InferLocalDirFallbackName(expanded_src);
                    if (remote_root.empty()) {
                        YSFTP_LOG_ERROR << absl::StrFormat(
                            "[FAIL] [%s] %s (upload): Cannot infer remote directory name for %s",
                            item.server->name, item.task->name, expanded_src);
                        ++preflight_failed;
                        ++per_server[item.server->name].failed;
                        continue;
                    }
                }

                const auto cache_key = std::make_pair(item.task, expanded_src);
                auto [it, inserted] = walk_cache.try_emplace(cache_key);
                if (inserted) {
                    ysftp::LocalWalkOptions walk_opts;
                    walk_opts.include = item.task->include;
                    walk_opts.exclude = item.task->exclude;
                    walk_opts.cancel = signal_watcher.cancel_token();
                    it->second = ysftp::WalkLocalDirectory(expanded_src, walk_opts);
                }
                const ysftp::LocalWalkResult& walk = it->second;
                for (const ysftp::LocalWalkError& err : walk.errors) {
                    YSFTP_LOG_ERROR
                        << absl::StrFormat("[FAIL] [%s] %s (upload): %s", item.server->name,
                                           item.task->name, err.status.message());
                    ++preflight_failed;
                    ++per_server[item.server->name].failed;
                }
                if (walk.cancelled) {
                    break;
                }

                if (walk.entries.empty() && item.task->include.empty()) {
                    ysftp::ScheduledJob root_job;
                    root_job.task_name = item.task->name;
                    root_job.server = item.server;
                    root_job.action = ysftp::TransferAction::kUpload;
                    root_job.from = expanded_src;
                    root_job.to = remote_root;
                    root_job.create_empty_dir_only = true;
                    root_job.transfer_options = base_opts;
                    jobs.push_back(std::move(root_job));
                } else {
                    for (const ysftp::LocalWalkEntry& entry : walk.entries) {
                        ysftp::ScheduledJob file_job;
                        file_job.task_name = item.task->name;
                        file_job.server = item.server;
                        file_job.action = ysftp::TransferAction::kUpload;
                        file_job.from = entry.full_path.string();
                        file_job.to = ysftp::JoinRemotePath(remote_root, entry.rel_posix);
                        file_job.create_empty_dir_only = entry.is_empty_dir;
                        file_job.transfer_options = base_opts;
                        jobs.push_back(std::move(file_job));
                    }
                }
                continue;
            }
        }

        ysftp::ScheduledJob job;
        job.task_name = item.task->name;
        job.server = item.server;
        job.action = item.task->action;
        job.from = item.resolved_from;
        job.to = item.resolved_to;
        job.transfer_options = base_opts;
        jobs.push_back(std::move(job));
    }

    // Enable live single-file progress bar only when executing serially so concurrent workers
    // do not fight over a single TTY status line.
    const bool single_worker = (concurrency == 1 || jobs.size() <= 1);
    if (single_worker) {
        for (ysftp::ScheduledJob& job : jobs) {
            job.transfer_options.progress = &progress;
        }
    }

    ysftp::SchedulerOptions sched_opts;
    sched_opts.max_concurrency = concurrency;
    sched_opts.max_retries = ysftp::defaults::kMaxRetries;
    sched_opts.initial_backoff = ysftp::defaults::kRetryInitialBackoff;
    sched_opts.fail_fast = ysftp::defaults::kFailFast;
    sched_opts.cancel = signal_watcher.cancel_token();

    const std::vector<ysftp::JobOutcome> outcomes =
        ysftp::RunSftpJobs(jobs, sched_opts, LogJobOutcome);

    int succeeded = 0;
    int skipped = 0;
    int failed = preflight_failed;
    bool saw_connect_auth_error = false;
    bool saw_transfer_error = preflight_failed > 0;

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

    LogPerServerSummary(config->server_order, per_server);

    if (signal_watcher.interrupted()) {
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
