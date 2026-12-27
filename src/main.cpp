#include <csignal>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/flags/usage.h"
#include "absl/log/initialize.h"
#include "absl/log/log.h"
#include "absl/strings/str_format.h"
#include "absl/time/time.h"
#include "ysftp/config/config.h"
#include "ysftp/config/defaults.h"
#include "ysftp/transfer/connection.h"
#include "ysftp/util/path_util.h"
#include "ysftp/version.h"

ABSL_FLAG(std::string, config, "", "Path to YAML configuration file.");
ABSL_FLAG(std::string, task, "", "Optional: run only the task with this name.");
ABSL_FLAG(std::string, server, "", "Optional: run only tasks targeting this server.");
ABSL_FLAG(bool, dry_run, false, "Preview planned transfers without connecting or writing files.");
ABSL_FLAG(int, concurrency, ysftp::defaults::kConcurrency,
          "Maximum concurrent transfers (used in multi-worker mode).");
ABSL_FLAG(bool, show_version, false, "Print version and dependency banner.");

namespace {

constexpr int kExitOk = 0;
constexpr int kExitConfigError = 1;
constexpr int kExitConnectAuthError = 2;
constexpr int kExitTransferError = 3;

std::string FormatBytes(std::uint64_t bytes) {
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes >= static_cast<std::uint64_t>(kGiB)) {
        return absl::StrFormat("%.2f GiB", static_cast<double>(bytes) / kGiB);
    }
    if (bytes >= static_cast<std::uint64_t>(kMiB)) {
        return absl::StrFormat("%.2f MiB", static_cast<double>(bytes) / kMiB);
    }
    if (bytes >= static_cast<std::uint64_t>(kKiB)) {
        return absl::StrFormat("%.2f KiB", static_cast<double>(bytes) / kKiB);
    }
    return absl::StrFormat("%llu B", static_cast<unsigned long long>(bytes));
}

}  // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    const std::string banner = ysftp::BuildVersionBanner();
    absl::SetProgramUsageMessage(banner);
    const std::vector<char*> positional_args = absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

    if (positional_args.size() > 1) {
        std::cerr << "Error: unexpected positional argument '" << positional_args[1]
                  << "'. Use --config=<path> to specify the YAML config file.\n";
        return kExitConfigError;
    }

    if (absl::GetFlag(FLAGS_show_version)) {
        std::cout << banner << '\n';
        return kExitOk;
    }

    if (absl::GetFlag(FLAGS_concurrency) <= 0) {
        std::cerr << "Error: --concurrency must be a positive integer.\n";
        return kExitConfigError;
    }

    const std::string config_path = absl::GetFlag(FLAGS_config);
    if (config_path.empty()) {
        std::cerr << "Error: --config=<path> is required.\n"
                  << "Run with --show_version or --help for usage.\n";
        return kExitConfigError;
    }

    auto config = ysftp::LoadConfigFromFile(config_path);
    if (!config.ok()) {
        std::cerr << "Config error: " << config.status().message() << '\n';
        return kExitConfigError;
    }

    const std::string filter_task = absl::GetFlag(FLAGS_task);
    const std::string filter_server = absl::GetFlag(FLAGS_server);
    const bool dry_run = absl::GetFlag(FLAGS_dry_run);

    VLOG(1) << '\n' << ysftp::RedactedConfigSummary(*config);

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
        std::cerr << "Error: no tasks matched the specified filters.\n";
        return kExitConfigError;
    }

    if (dry_run) {
        std::cout << "[dry-run] Planned " << plan.size() << " transfer(s):\n";
        for (const PlannedRun& item : plan) {
            std::cout << "  [" << item.server->name << "] " << item.task->name << ": "
                      << ysftp::ToString(item.task->action) << " " << item.task->from << " -> "
                      << (item.resolved_to.empty() ? "<default>" : item.resolved_to) << '\n';
        }
        return kExitOk;
    }

    absl::flat_hash_map<std::string, std::unique_ptr<ysftp::SftpConnection>> connections;
    int succeeded = 0;
    int failed = 0;
    bool saw_connect_auth_error = false;
    bool saw_transfer_error = false;

    for (const PlannedRun& item : plan) {
        auto& conn = connections[item.server->name];
        if (!conn) {
            conn = std::make_unique<ysftp::SftpConnection>(*item.server);
        }

        absl::Status connect_status = conn->EnsureConnected();
        if (!connect_status.ok()) {
            ++failed;
            saw_connect_auth_error = true;
            std::cerr << absl::StrFormat("[FAIL] [%s] %s (connect): %s\n", item.server->name,
                                         item.task->name, connect_status.message());
            continue;
        }

        ysftp::TransferResult res = (item.task->action == ysftp::TransferAction::kUpload)
                                        ? conn->PutFile(item.task->from, item.resolved_to)
                                        : conn->GetFile(item.task->from, item.resolved_to);

        if (res.status.ok()) {
            ++succeeded;
            const double secs = absl::ToDoubleSeconds(res.elapsed);
            std::cout << absl::StrFormat(
                "[OK] [%s] %s: %s -> %s (%s in %.2fs)\n", res.server_name,
                ysftp::ToString(res.action),
                res.action == ysftp::TransferAction::kUpload ? res.local_path : res.remote_path,
                res.action == ysftp::TransferAction::kUpload ? res.remote_path : res.local_path,
                FormatBytes(res.bytes_transferred), secs);
        } else {
            ++failed;
            saw_transfer_error = true;
            std::cerr << absl::StrFormat("[FAIL] [%s] %s (%s): %s\n", res.server_name,
                                         item.task->name, ysftp::ToString(res.action),
                                         res.status.message());
        }
    }

    std::cout << absl::StrFormat("Summary: %d succeeded, %d failed\n", succeeded, failed);
    if (failed == 0) {
        return kExitOk;
    }
    if (saw_connect_auth_error && !saw_transfer_error) {
        return kExitConnectAuthError;
    }
    return kExitTransferError;
}
