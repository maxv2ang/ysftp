#include "ysftp/transfer/planner.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <variant>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "ysftp/util/platform.h"

namespace {

ysftp::AppConfig MakeSampleConfig(const std::string& local_dir) {
    ysftp::AppConfig cfg;

    ysftp::ServerConfig web1;
    web1.name = "web1";
    web1.host = "10.0.0.1";
    web1.user = "deploy";
    cfg.servers["web1"] = web1;
    cfg.server_order.push_back("web1");

    ysftp::ServerConfig web2;
    web2.name = "web2";
    web2.host = "10.0.0.2";
    web2.user = "deploy";
    cfg.servers["web2"] = web2;
    cfg.server_order.push_back("web2");

    ysftp::TaskConfig upload_task;
    upload_task.name = "deploy_dir";
    upload_task.servers = {"web1", "web2"};
    upload_task.action = ysftp::TransferAction::kUpload;
    upload_task.from = local_dir;
    upload_task.to = "/opt/{server}/app";
    upload_task.exclude = {"*.log"};
    cfg.tasks.push_back(upload_task);

    ysftp::TaskConfig download_task;
    download_task.name = "fetch_logs";
    download_task.servers = {"web1", "web2"};
    download_task.action = ysftp::TransferAction::kDownload;
    download_task.from = "/var/log/{server}.log";
    download_task.to = "./logs/{host}/{basename}";
    cfg.tasks.push_back(download_task);

    return cfg;
}

TEST(PlannerTest, FiltersTasksAndExpandsFromAndToTemplates) {
    const ysftp::AppConfig cfg = MakeSampleConfig("/tmp/unused");

    // Filter by task + server.
    const auto plan = ysftp::TransferPlanner::BuildPlan(cfg, {"fetch_logs", "web2"});
    ASSERT_EQ(plan.size(), 1U);
    EXPECT_EQ(plan[0].server->name, "web2");
    EXPECT_EQ(plan[0].resolved_from, "/var/log/web2.log");
    EXPECT_EQ(plan[0].resolved_to, "./logs/10.0.0.2/web2.log");

    // Unfiltered expands 2 tasks x 2 servers = 4 planned runs.
    const auto full_plan = ysftp::TransferPlanner::BuildPlan(cfg, {});
    EXPECT_EQ(full_plan.size(), 4U);
}

TEST(PlannerTest, ExpandsLocalDirectoryIntoParallelUploadAndEmptyDirCommands) {
    const std::filesystem::path root =
        std::filesystem::path(testing::TempDir()) / "ysftp_planner_test_dir";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "empty_sub");
    {
        std::ofstream f1(root / "app.yaml");
        f1 << "ok";
        std::ofstream f2(root / "ignored.log");
        f2 << "skip";
    }
    absl::Cleanup cleanup = [&root] {
        std::error_code rm_ec;
        std::filesystem::remove_all(root, rm_ec);
    };

    const ysftp::AppConfig cfg = MakeSampleConfig(ysftp::PathToUtf8(root));
    const auto plan = ysftp::TransferPlanner::BuildPlan(cfg, {"deploy_dir", ""});
    ASSERT_EQ(plan.size(), 2U);

    ysftp::JobBuildOptions opts;
    opts.compute_sha256 = true;
    const ysftp::JobBuildResult built = ysftp::TransferPlanner::ExpandToJobs(plan, opts);
    EXPECT_FALSE(built.cancelled);
    EXPECT_TRUE(built.preflight_errors.empty());
    // 2 servers x (1 file + 1 empty dir) = 4 jobs.
    ASSERT_EQ(built.jobs.size(), 4U);

    int upload_cmds = 0;
    int empty_dir_cmds = 0;
    for (const ysftp::ScheduledJob& job : built.jobs) {
        if (const auto* up = std::get_if<ysftp::UploadPathCommand>(&job.command)) {
            ++upload_cmds;
            EXPECT_TRUE(up->options.compute_sha256);
            // Directory-expanded uploads target exact file paths (enables stat-free overwrite).
            EXPECT_TRUE(up->options.remote_is_exact_file);
        } else if (std::holds_alternative<ysftp::EnsureRemoteDirCommand>(job.command)) {
            ++empty_dir_cmds;
        }
    }
    EXPECT_EQ(upload_cmds, 2);
    EXPECT_EQ(empty_dir_cmds, 2);
}

TEST(PlannerTest, SingleFileUploadKeepsDestinationProbe) {
    const ysftp::AppConfig cfg = MakeSampleConfig("/tmp/ysftp_planner_missing_single_file.txt");
    const auto plan = ysftp::TransferPlanner::BuildPlan(cfg, {"deploy_dir", "web1"});
    ASSERT_EQ(plan.size(), 1U);

    const ysftp::JobBuildResult built = ysftp::TransferPlanner::ExpandToJobs(plan, {});
    ASSERT_EQ(built.jobs.size(), 1U);
    const auto* up = std::get_if<ysftp::UploadPathCommand>(&built.jobs[0].command);
    ASSERT_NE(up, nullptr);
    // A user-specified single-file target may be an existing remote directory, so it must
    // still be probed rather than treated as an exact file path.
    EXPECT_FALSE(up->options.remote_is_exact_file);
}

TEST(PlannerTest, InfersSafeLocalDirFallbackNames) {
    EXPECT_EQ(ysftp::TransferPlanner::InferLocalDirFallbackName("/tmp/release/"), "release");
    EXPECT_EQ(ysftp::TransferPlanner::InferLocalDirFallbackName("/"), "");
    EXPECT_EQ(ysftp::TransferPlanner::InferLocalDirFallbackName(R"(C:\tmp\release\)"), "release");
    EXPECT_EQ(ysftp::TransferPlanner::InferLocalDirFallbackName(R"(C:\)"), "");
}

TEST(PlannerTest, HandlesNullPlannedTaskEntriesSafely) {
    std::vector<ysftp::PlannedTask> invalid_plan;
    invalid_plan.push_back(ysftp::PlannedTask{nullptr, nullptr, "/a", "/b"});

    // Must not crash on dry-run preview.
    ysftp::TransferPlanner::LogDryRunPreview(invalid_plan);

    // Must record a preflight error rather than dereferencing null pointers.
    const ysftp::JobBuildResult built = ysftp::TransferPlanner::ExpandToJobs(invalid_plan, {});
    EXPECT_TRUE(built.jobs.empty());
    ASSERT_EQ(built.preflight_errors.size(), 1U);
    EXPECT_TRUE(absl::IsInvalidArgument(built.preflight_errors[0].status));
}

}  // namespace
