#include "ysftp/transfer/planner.h"

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "ysftp/util/local_walk.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

using WalkCacheKey = std::pair<const TaskConfig*, std::string>;
using WalkCache = absl::flat_hash_map<WalkCacheKey, LocalWalkResult>;

const LocalWalkResult& GetOrWalkLocalDir(WalkCache* cache, const TaskConfig* task,
                                         const std::string& expanded_src,
                                         const absl::Notification* cancel) {
    const WalkCacheKey key = std::make_pair(task, expanded_src);
    auto [it, inserted] = cache->try_emplace(key);
    if (inserted) {
        LocalWalkOptions walk_opts;
        walk_opts.include = task->include;
        walk_opts.exclude = task->exclude;
        walk_opts.cancel = cancel;
        it->second = WalkLocalDirectory(PathFromUtf8(expanded_src), walk_opts);
    }
    return it->second;
}

}  // namespace

std::string TransferPlanner::InferLocalDirFallbackName(absl::string_view expanded_local) {
    return ysftp::InferLocalDirFallbackName(expanded_local);
}

std::vector<PlannedTask> TransferPlanner::BuildPlan(const AppConfig& config,
                                                    const PlanFilter& filter) {
    std::vector<PlannedTask> plan;
    for (const TaskConfig& task : config.tasks) {
        if (!filter.task_name.empty() && task.name != filter.task_name) {
            continue;
        }
        for (const std::string& server_name : task.servers) {
            if (!filter.server_name.empty() && server_name != filter.server_name) {
                continue;
            }
            const auto it = config.servers.find(server_name);
            if (it == config.servers.end()) {
                continue;
            }
            const ServerConfig& server = it->second;
            const std::string expanded_from =
                ExpandPathTemplate(task.from, server.name, server.host, /*basename=*/"");
            const absl::string_view src_base = task.action == TransferAction::kUpload
                                                   ? LocalBasename(expanded_from)
                                                   : RemoteBasename(expanded_from);
            const std::string expanded_to =
                ExpandPathTemplate(task.to, server.name, server.host, src_base);
            plan.push_back(PlannedTask{&task, &server, expanded_from, expanded_to});
        }
    }
    return plan;
}

void TransferPlanner::LogDryRunPreview(const std::vector<PlannedTask>& plan) {
    YSFTP_LOG_INFO << "[dry-run] Planned " << plan.size() << " transfer task(s):";
    WalkCache walk_cache;
    for (const PlannedTask& item : plan) {
        if (item.task == nullptr || item.server == nullptr) {
            continue;
        }
        YSFTP_LOG_INFO << "  [" << item.server->name << "] " << item.task->name << ": "
                       << ToString(item.task->action) << " " << item.resolved_from << " -> "
                       << (item.resolved_to.empty() ? "<default>" : item.resolved_to)
                       << " (on_exists=" << ToString(item.task->on_exists) << ")";
        if (item.task->action != TransferAction::kUpload) {
            continue;
        }
        const std::string expanded_src = ExpandLocalTilde(item.resolved_from);
        std::error_code ec;
        if (!std::filesystem::is_directory(PathFromUtf8(expanded_src), ec) || ec) {
            continue;
        }
        const LocalWalkResult& walk =
            GetOrWalkLocalDir(&walk_cache, item.task, expanded_src, /*cancel=*/nullptr);
        for (const LocalWalkEntry& entry : walk.entries) {
            if (entry.is_empty_dir) {
                YSFTP_LOG_INFO << "      + " << entry.rel_posix << "/ (empty dir)";
            } else {
                YSFTP_LOG_INFO << "      + " << entry.rel_posix;
            }
        }
        for (const LocalWalkError& err : walk.errors) {
            YSFTP_LOG_WARN << "      ! " << err.status.message();
        }
    }
}

JobBuildResult TransferPlanner::ExpandToJobs(const std::vector<PlannedTask>& plan,
                                             const JobBuildOptions& options) {
    JobBuildResult out;
    WalkCache walk_cache;

    for (const PlannedTask& item : plan) {
        if (item.task == nullptr || item.server == nullptr) {
            out.preflight_errors.push_back(PlanError{
                item.server != nullptr ? item.server->name : "",
                item.task != nullptr ? item.task->name : "",
                absl::InvalidArgumentError("Planned task is missing task or server reference")});
            continue;
        }
        TransferOptions base_opts;
        base_opts.on_exists = item.task->on_exists;
        base_opts.compute_sha256 = options.compute_sha256;
        base_opts.include = item.task->include;
        base_opts.exclude = item.task->exclude;

        if (item.task->action == TransferAction::kUpload) {
            const std::string expanded_src = ExpandLocalTilde(item.resolved_from);
            std::error_code ec;
            if (std::filesystem::is_directory(PathFromUtf8(expanded_src), ec) && !ec) {
                std::string remote_root = item.resolved_to;
                if (remote_root.empty()) {
                    remote_root = InferLocalDirFallbackName(expanded_src);
                    if (remote_root.empty()) {
                        out.preflight_errors.push_back(PlanError{
                            item.server->name, item.task->name,
                            absl::InvalidArgumentError(absl::StrCat(
                                "Cannot infer remote directory name for ", expanded_src))});
                        continue;
                    }
                }

                const LocalWalkResult& walk =
                    GetOrWalkLocalDir(&walk_cache, item.task, expanded_src, options.cancel);
                for (const LocalWalkError& err : walk.errors) {
                    out.preflight_errors.push_back(
                        PlanError{item.server->name, item.task->name, err.status});
                }
                if (walk.cancelled) {
                    out.cancelled = true;
                    break;
                }

                if (walk.entries.empty() && item.task->include.empty()) {
                    out.jobs.push_back(
                        ScheduledJob{item.task->name, item.server,
                                     EnsureRemoteDirCommand{expanded_src, remote_root}});
                } else {
                    // Every expanded entry maps to an exact remote file path, which lets the
                    // upload skip its destination probe Stat under on_exists=overwrite.
                    TransferOptions file_opts = base_opts;
                    file_opts.remote_is_exact_file = true;
                    file_opts.include.clear();
                    file_opts.exclude.clear();
                    for (const LocalWalkEntry& entry : walk.entries) {
                        const std::string dst_remote = JoinRemotePath(remote_root, entry.rel_posix);
                        if (entry.is_empty_dir) {
                            out.jobs.push_back(ScheduledJob{
                                item.task->name, item.server,
                                EnsureRemoteDirCommand{PathToUtf8(entry.full_path), dst_remote}});
                        } else {
                            out.jobs.push_back(
                                ScheduledJob{item.task->name, item.server,
                                             UploadPathCommand{PathToUtf8(entry.full_path),
                                                               dst_remote, file_opts}});
                        }
                    }
                }
                continue;
            }
        }

        if (item.task->action == TransferAction::kUpload) {
            out.jobs.push_back(
                ScheduledJob{item.task->name, item.server,
                             UploadPathCommand{item.resolved_from, item.resolved_to, base_opts}});
        } else {
            out.jobs.push_back(
                ScheduledJob{item.task->name, item.server,
                             DownloadPathCommand{item.resolved_from, item.resolved_to, base_opts}});
        }
    }

    return out;
}

}  // namespace ysftp
