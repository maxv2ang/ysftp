#include "ysftp/util/local_walk.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/synchronization/notification.h"

namespace {

std::filesystem::path CreateTempDir(const std::string& suffix) {
    const std::filesystem::path dir =
        std::filesystem::path(testing::TempDir()) / ("ysftp_walk_test_" + suffix);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << content;
}

TEST(LocalWalkTest, WalksFilesPrunesExcludedDirsAndKeepsEmptyDirs) {
    const std::filesystem::path root = CreateTempDir("basic");
    auto cleanup = absl::MakeCleanup([&root] {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    });

    WriteTextFile(root / "app.yaml", "a");
    WriteTextFile(root / "debug.log", "b");
    WriteTextFile(root / "sub" / "prod.yaml", "c");
    WriteTextFile(root / ".git" / "HEAD", "ref");
    std::filesystem::create_directories(root / "empty_dir");

    const std::vector<std::string> excludes = {"*.log", ".git/**"};
    ysftp::LocalWalkOptions opts;
    opts.exclude = excludes;

    const ysftp::LocalWalkResult res = ysftp::WalkLocalDirectory(root, opts);
    EXPECT_FALSE(res.cancelled);
    EXPECT_TRUE(res.errors.empty());

    std::vector<std::string> files;
    std::vector<std::string> empty_dirs;
    for (const auto& entry : res.entries) {
        if (entry.is_empty_dir) {
            empty_dirs.push_back(entry.rel_posix);
        } else {
            files.push_back(entry.rel_posix);
        }
    }
    EXPECT_EQ(files, (std::vector<std::string>{"app.yaml", "sub/prod.yaml"}));
    EXPECT_EQ(empty_dirs, (std::vector<std::string>{"empty_dir"}));
}

TEST(LocalWalkTest, SkipsSymlinksByDefaultAndPreventsCyclesWhenFollowing) {
    const std::filesystem::path root = CreateTempDir("symlinks");
    auto cleanup = absl::MakeCleanup([&root] {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    });

    WriteTextFile(root / "real.txt", "hello");
    std::filesystem::create_directories(root / "nested");
    std::error_code sym_ec;
    std::filesystem::create_symlink(root / "real.txt", root / "link.txt", sym_ec);
    if (sym_ec) {
        GTEST_SKIP() << "Symlink creation not permitted in this environment: " << sym_ec.message();
    }
    std::filesystem::create_directory_symlink(root, root / "nested" / "loop_back", sym_ec);
    if (sym_ec) {
        GTEST_SKIP() << "Directory symlink creation not permitted in this environment: "
                     << sym_ec.message();
    }

    // Default: symlinks are skipped.
    {
        ysftp::LocalWalkOptions opts;
        opts.follow_symlinks = false;
        const ysftp::LocalWalkResult res = ysftp::WalkLocalDirectory(root, opts);
        std::vector<std::string> files;
        for (const auto& entry : res.entries) {
            if (!entry.is_empty_dir) {
                files.push_back(entry.rel_posix);
            }
        }
        EXPECT_EQ(files, (std::vector<std::string>{"real.txt"}));
    }

    // Following symlinks: includes file symlink, does not loop forever on cyclic dir symlink.
    {
        ysftp::LocalWalkOptions opts;
        opts.follow_symlinks = true;
        const ysftp::LocalWalkResult res = ysftp::WalkLocalDirectory(root, opts);
        std::vector<std::string> files;
        for (const auto& entry : res.entries) {
            if (!entry.is_empty_dir) {
                files.push_back(entry.rel_posix);
            }
        }
        EXPECT_EQ(files, (std::vector<std::string>{"link.txt", "real.txt"}));
    }
}

TEST(LocalWalkTest, RespectsCancellationToken) {
    const std::filesystem::path root = CreateTempDir("cancel");
    auto cleanup = absl::MakeCleanup([&root] {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    });
    WriteTextFile(root / "a.txt", "a");

    absl::Notification cancel;
    cancel.Notify();

    ysftp::LocalWalkOptions opts;
    opts.cancel = &cancel;
    const ysftp::LocalWalkResult res = ysftp::WalkLocalDirectory(root, opts);
    EXPECT_TRUE(res.cancelled);
    EXPECT_TRUE(res.entries.empty());
}

}  // namespace
