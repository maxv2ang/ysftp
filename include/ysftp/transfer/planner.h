#pragma once

#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "ysftp/config/config.h"
#include "ysftp/transfer/scheduler.h"

namespace ysftp {

struct PlanFilter {
    std::string task_name;
    std::string server_name;
};

struct PlannedTask {
    const TaskConfig* task = nullptr;
    const ServerConfig* server = nullptr;
    std::string resolved_from;
    std::string resolved_to;
};

struct PlanError {
    std::string server_name;
    std::string task_name;
    absl::Status status;
};

struct JobBuildOptions {
    bool compute_sha256 = false;
    const absl::Notification* cancel = nullptr;
};

struct JobBuildResult {
    std::vector<ScheduledJob> jobs;
    std::vector<PlanError> preflight_errors;
    bool cancelled = false;
};

// Builder/Director responsible for turning AppConfig + CLI filters into concrete planned
// transfer runs and expanded ScheduledJob commands (with cached local directory walking).
class TransferPlanner {
public:
    static std::vector<PlannedTask> BuildPlan(const AppConfig& config, const PlanFilter& filter);

    static JobBuildResult ExpandToJobs(const std::vector<PlannedTask>& plan,
                                       const JobBuildOptions& options);

    static void LogDryRunPreview(const std::vector<PlannedTask>& plan);

    // Infers a safe remote directory basename from an expanded local directory path.
    // Returns empty string if no safe directory name can be inferred.
    static std::string InferLocalDirFallbackName(absl::string_view expanded_local);
};

}  // namespace ysftp
