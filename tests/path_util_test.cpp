#include "ysftp/util/path_util.h"

#include <gtest/gtest.h>

#include "absl/status/status.h"

namespace {

TEST(PathUtilTest, NormalizeAndJoinRemotePaths) {
    EXPECT_EQ(ysftp::NormalizeRemotePath("/opt//releases/./v1/../v2/"), "/opt/releases/v2");
    EXPECT_EQ(ysftp::NormalizeRemotePath("///"), "/");
    EXPECT_EQ(ysftp::NormalizeRemotePath("a/b/../c"), "a/c");
    EXPECT_EQ(ysftp::JoinRemotePath("/opt/releases", "app.tar.gz"), "/opt/releases/app.tar.gz");
    EXPECT_EQ(ysftp::JoinRemotePath("/opt/releases/", "/tmp/override"), "/tmp/override");
}

TEST(PathUtilTest, BasenameAndDirname) {
    EXPECT_EQ(ysftp::RemoteBasename("/opt/releases/app.tar.gz"), "app.tar.gz");
    EXPECT_EQ(ysftp::RemoteBasename("/opt/releases/"), "releases");
    EXPECT_EQ(ysftp::RemoteBasename("/"), "/");
    EXPECT_EQ(ysftp::RemoteDirname("/opt/releases/app.tar.gz"), "/opt/releases");
    EXPECT_EQ(ysftp::RemoteDirname("/app.tar.gz"), "/");
    EXPECT_EQ(ysftp::RemoteDirname("app.tar.gz"), ".");
}

TEST(PathUtilTest, DetectsPathTraversal) {
    EXPECT_FALSE(ysftp::HasPathTraversal("sub/dir/file.txt"));
    EXPECT_FALSE(ysftp::HasPathTraversal("sub/dir/../file.txt"));
    EXPECT_TRUE(ysftp::HasPathTraversal("../escape.txt"));
    EXPECT_TRUE(ysftp::HasPathTraversal("sub/../../escape.txt"));
    EXPECT_TRUE(ysftp::HasPathTraversal("/etc/passwd"));
}

TEST(PathUtilTest, ExpandsPathTemplatesAndResolvesDestinations) {
    EXPECT_EQ(ysftp::ExpandPathTemplate("./logs/{server}/{host}_{basename}", "web1", "10.0.0.1",
                                        "app.log"),
              "./logs/web1/10.0.0.1_app.log");

    // Upload destination resolution
    auto u1 = ysftp::ResolveUploadRemotePath("./dist/app.tar.gz", "", "/home/deploy",
                                             ysftp::DestinationKind::kAuto);
    ASSERT_TRUE(u1.ok()) << u1.status();
    EXPECT_EQ(*u1, "/home/deploy/app.tar.gz");

    auto u2 = ysftp::ResolveUploadRemotePath("./dist/app.tar.gz", "/opt/releases/", "/home/deploy",
                                             ysftp::DestinationKind::kAuto);
    ASSERT_TRUE(u2.ok()) << u2.status();
    EXPECT_EQ(*u2, "/opt/releases/app.tar.gz");

    auto u3 = ysftp::ResolveUploadRemotePath("./dist/app.tar.gz", "~/releases/", "/home/deploy",
                                             ysftp::DestinationKind::kAuto);
    ASSERT_TRUE(u3.ok()) << u3.status();
    EXPECT_EQ(*u3, "/home/deploy/releases/app.tar.gz");

    auto u4 = ysftp::ResolveUploadRemotePath("./dist/app.tar.gz", "/opt/releases", "/home/deploy",
                                             ysftp::DestinationKind::kDirectory);
    ASSERT_TRUE(u4.ok()) << u4.status();
    EXPECT_EQ(*u4, "/opt/releases/app.tar.gz");

    // Download destination resolution
    auto d1 =
        ysftp::ResolveDownloadLocalPath("/var/log/app.log", "", ysftp::DestinationKind::kAuto);
    ASSERT_TRUE(d1.ok()) << d1.status();
    EXPECT_EQ(*d1, "app.log");

    auto d2 = ysftp::ResolveDownloadLocalPath("/var/log/app.log", "./logs/",
                                              ysftp::DestinationKind::kAuto);
    ASSERT_TRUE(d2.ok()) << d2.status();
    EXPECT_EQ(*d2, "logs/app.log");

    auto d3 = ysftp::ResolveDownloadLocalPath("/var/log/app.log", "./logs",
                                              ysftp::DestinationKind::kDirectory);
    ASSERT_TRUE(d3.ok()) << d3.status();
    EXPECT_EQ(*d3, "logs/app.log");
}

TEST(PathUtilTest, RejectsUnsafeSourceBasenames) {
    EXPECT_TRUE(absl::IsInvalidArgument(
        ysftp::ResolveDownloadLocalPath("/", "./logs/", ysftp::DestinationKind::kAuto).status()));
    EXPECT_TRUE(absl::IsInvalidArgument(
        ysftp::ResolveDownloadLocalPath("/var/log/..", "./logs/", ysftp::DestinationKind::kAuto)
            .status()));
    EXPECT_TRUE(absl::IsInvalidArgument(
        ysftp::ResolveUploadRemotePath("/", "/opt/", "/home/deploy", ysftp::DestinationKind::kAuto)
            .status()));
    EXPECT_TRUE(absl::IsInvalidArgument(
        ysftp::ResolveUploadRemotePath("..", "/opt/", "/home/deploy", ysftp::DestinationKind::kAuto)
            .status()));
}

}  // namespace
