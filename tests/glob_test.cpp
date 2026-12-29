#include "ysftp/util/glob.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

TEST(GlobTest, MatchesSingleSegmentWildcards) {
    EXPECT_TRUE(ysftp::GlobMatch("*.log", "app.log"));
    EXPECT_FALSE(ysftp::GlobMatch("*.log", "dir/app.log"));
    EXPECT_TRUE(ysftp::GlobMatch("a?c.txt", "abc.txt"));
    EXPECT_FALSE(ysftp::GlobMatch("a?c.txt", "abbc.txt"));
    EXPECT_TRUE(ysftp::GlobMatch("dir/*.yaml", "dir/prod.yaml"));
    EXPECT_FALSE(ysftp::GlobMatch("dir/*.yaml", "dir/sub/prod.yaml"));
}

TEST(GlobTest, MatchesRecursiveDoubleStarPatterns) {
    EXPECT_TRUE(ysftp::GlobMatch("**/*.log", "app.log"));
    EXPECT_TRUE(ysftp::GlobMatch("**/*.log", "a/b/c/app.log"));
    EXPECT_FALSE(ysftp::GlobMatch("**/*.log", "a/b/c/app.txt"));

    EXPECT_TRUE(ysftp::GlobMatch(".git/**", ".git/HEAD"));
    EXPECT_TRUE(ysftp::GlobMatch(".git/**", ".git/objects/ab/1234"));
    EXPECT_FALSE(ysftp::GlobMatch(".git/**", "src/.git/HEAD"));

    EXPECT_TRUE(ysftp::GlobMatch("a/**/z", "a/z"));
    EXPECT_TRUE(ysftp::GlobMatch("a/**/z", "a/b/c/z"));
    EXPECT_FALSE(ysftp::GlobMatch("a/**/z", "a/b/c/y"));
}

TEST(GlobTest, AppliesIncludeAndExcludeFiltersWithPrecedence) {
    const std::vector<std::string> includes = {"*.yaml", "*.json"};
    const std::vector<std::string> excludes = {"*.secret.yaml", ".git/**"};

    // Basename patterns match nested files too.
    EXPECT_TRUE(ysftp::MatchesPathFilters("app.yaml", includes, excludes));
    EXPECT_TRUE(ysftp::MatchesPathFilters("env/prod/config.json", includes, excludes));
    EXPECT_FALSE(ysftp::MatchesPathFilters("env/prod/db.secret.yaml", includes, excludes));
    EXPECT_FALSE(ysftp::MatchesPathFilters(".git/config.json", includes, excludes));
    EXPECT_FALSE(ysftp::MatchesPathFilters("README.md", includes, excludes));

    // Empty include list accepts everything not excluded.
    EXPECT_TRUE(ysftp::MatchesPathFilters("README.md", {}, excludes));
    EXPECT_FALSE(ysftp::MatchesPathFilters(".git/HEAD", {}, excludes));
}

TEST(GlobTest, PrunesExcludedDirectories) {
    const std::vector<std::string> excludes = {".git/**", "build", "node_modules/**"};
    EXPECT_TRUE(ysftp::IsDirectoryExcluded(".git", excludes));
    EXPECT_TRUE(ysftp::IsDirectoryExcluded("build", excludes));
    EXPECT_TRUE(ysftp::IsDirectoryExcluded("sub/build", excludes));
    EXPECT_TRUE(ysftp::IsDirectoryExcluded("node_modules", excludes));
    EXPECT_FALSE(ysftp::IsDirectoryExcluded("src", excludes));
    EXPECT_FALSE(ysftp::IsDirectoryExcluded("src/config", excludes));

    // File-only patterns like "_*", "?", or "dir/*" must never prune unrelated directories.
    EXPECT_FALSE(ysftp::IsDirectoryExcluded("src", {"_*"}));
    EXPECT_FALSE(ysftp::IsDirectoryExcluded("src", {"?"}));
    EXPECT_FALSE(ysftp::IsDirectoryExcluded("dir", {"dir/*"}));
}

}  // namespace
