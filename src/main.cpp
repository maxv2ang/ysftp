#include <csignal>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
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
          "Maximum concurrent transfers (used in multi-worker mode).");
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

}  // namespace

int main(int argc, char* argv[]) {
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

    if (absl::GetFlag(FLAGS_concurrency) <= 0) {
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
        std::string resolved_to;
    };

    std::vector<PlannedRun> plan;
    for (const ysftp::TaskConfig& task : config->tasks) {
        if (!filter_task.empty() && task.name != filter_task) {
            continue;
        }
        const absl::string_view src_base = ysftp::RemoteBasename(task.from);
        for (const std::string& server_name : task.servers) {
            if (!filter_server.empty() && server_name != filter_server) {
                continue;
            }
            const ysftp::ServerConfig& server = config->servers.at(server_name);
            const std::string expanded_to =
                ysftp::ExpandPathTemplate(task.to, server.name, server.host, src_base);
            plan.push_back(PlannedRun{&task, &server, expanded_to});
        }
    }

    if (plan.empty()) {
        YSFTP_LOG_ERROR << "No tasks matched the specified filters.";
        return kExitConfigError;
    }

    if (dry_run) {
        YSFTP_LOG_INFO << "[dry-run] Planned " << plan.size() << " transfer task(s):";
        for (const PlannedRun& item : plan) {
            YSFTP_LOG_INFO << "  [" << item.server->name << "] " << item.task->name << ": "
                           << ysftp::ToString(item.task->action) << " " << item.task->from << " -> "
                           << (item.resolved_to.empty() ? "<default>" : item.resolved_to)
                           << " (on_exists=" << ysftp::ToString(item.task->on_exists) << ")";
            if (item.task->action == ysftp::TransferAction::kUpload) {
                const std::string expanded_src = ysftp::ExpandLocalTilde(item.task->from);
                std::error_code ec;
                if (std::filesystem::is_directory(expanded_src, ec) && !ec) {
                    ysftp::LocalWalkOptions walk_opts;
                    walk_opts.include = item.task->include;
                    walk_opts.exclude = item.task->exclude;
                    const ysftp::LocalWalkResult walk =
                        ysftp::WalkLocalDirectory(expanded_src, walk_opts);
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

    absl::flat_hash_map<std::string, std::unique_ptr<ysftp::SftpConnection>> connections;
    absl::flat_hash_map<std::string, ServerSummary> per_server;
    int succeeded = 0;
    int skipped = 0;
    int failed = 0;
    bool saw_connect_auth_error = false;
    bool saw_transfer_error = false;

    for (const PlannedRun& item : plan) {
        if (signal_watcher.interrupted()) {
            break;
        }

        ServerSummary& srv_summary = per_server[item.server->name];
        auto& conn = connections[item.server->name];
        if (!conn) {
            conn = std::make_unique<ysftp::SftpConnection>(*item.server,
                                                           signal_watcher.cancel_token());
        }

        absl::Status connect_status = conn->EnsureConnected();
        if (!connect_status.ok()) {
            if (absl::IsCancelled(connect_status) || signal_watcher.interrupted()) {
                break;
            }
            ++failed;
            ++srv_summary.failed;
            saw_connect_auth_error = true;
            YSFTP_LOG_ERROR << absl::StrFormat("[FAIL] [%s] %s (connect): %s", item.server->name,
                                               item.task->name, connect_status.message());
            continue;
        }

        ysftp::TransferOptions opts;
        opts.on_exists = item.task->on_exists;
        opts.compute_sha256 = compute_sha256;
        opts.include = item.task->include;
        opts.exclude = item.task->exclude;
        opts.progress = &progress;

        std::vector<ysftp::TransferResult> results =
            (item.task->action == ysftp::TransferAction::kUpload)
                ? conn->PutPath(item.task->from, item.resolved_to, opts)
                : conn->GetPath(item.task->from, item.resolved_to, opts);

        for (const ysftp::TransferResult& res : results) {
            if (absl::IsCancelled(res.status) || signal_watcher.interrupted()) {
                break;
            }
            srv_summary.elapsed += res.elapsed;

            if (res.status.ok()) {
                const std::string& src_display =
                    res.action == ysftp::TransferAction::kUpload ? res.local_path : res.remote_path;
                const std::string& dst_display =
                    res.action == ysftp::TransferAction::kUpload ? res.remote_path : res.local_path;

                if (res.skipped) {
                    ++skipped;
                    ++srv_summary.skipped;
                    YSFTP_LOG_INFO << absl::StrFormat("[SKIP] [%s] %s: %s -> %s (%s)",
                                                      res.server_name, ysftp::ToString(res.action),
                                                      src_display, dst_display, res.skip_reason);
                } else {
                    ++succeeded;
                    ++srv_summary.succeeded;
                    srv_summary.bytes_transferred += res.bytes_transferred;
                    const double secs = absl::ToDoubleSeconds(res.elapsed);
                    std::string extra;
                    if (res.resumed_from > 0) {
                        absl::StrAppendFormat(&extra, ", resumed from %s",
                                              ysftp::FormatBytes(res.resumed_from));
                    }
                    if (!res.sha256.empty()) {
                        absl::StrAppendFormat(&extra, ", sha256=%s", res.sha256);
                    }
                    YSFTP_LOG_INFO << absl::StrFormat(
                        "[OK] [%s] %s: %s -> %s (%s in %.2fs%s)", res.server_name,
                        ysftp::ToString(res.action), src_display, dst_display,
                        ysftp::FormatBytes(res.bytes_transferred), secs, extra);
                }
            } else {
                ++failed;
                ++srv_summary.failed;
                saw_transfer_error = true;
                YSFTP_LOG_ERROR << absl::StrFormat("[FAIL] [%s] %s (%s): %s", res.server_name,
                                                   item.task->name, ysftp::ToString(res.action),
                                                   res.status.message());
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
