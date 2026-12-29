#include "ysftp/util/logger.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/match.h"
#include "absl/time/time.h"
#include "ysftp/util/platform.h"

namespace {

std::string ReadAllText(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::ostringstream oss;
    oss << in.rdbuf();
    return oss.str();
}

TEST(LoggerTest, ParsesLogLevelsCaseInsensitively) {
    auto d = ysftp::ParseLogLevel("DEBUG");
    ASSERT_TRUE(d.ok());
    EXPECT_EQ(*d, ysftp::LogLevel::kDebug);

    auto i = ysftp::ParseLogLevel("Info");
    ASSERT_TRUE(i.ok());
    EXPECT_EQ(*i, ysftp::LogLevel::kInfo);

    auto w1 = ysftp::ParseLogLevel("warn");
    ASSERT_TRUE(w1.ok());
    EXPECT_EQ(*w1, ysftp::LogLevel::kWarn);

    auto w2 = ysftp::ParseLogLevel("WARNING");
    ASSERT_TRUE(w2.ok());
    EXPECT_EQ(*w2, ysftp::LogLevel::kWarn);

    auto e = ysftp::ParseLogLevel("error");
    ASSERT_TRUE(e.ok());
    EXPECT_EQ(*e, ysftp::LogLevel::kError);

    EXPECT_FALSE(ysftp::ParseLogLevel("verbose").ok());
}

TEST(LoggerTest, FormatsLogLinesWithAndWithoutSourceLocation) {
    const absl::Time ts = absl::FromUnixSeconds(1700000000);
    const std::string plain = ysftp::FormatLogLine(ts, ysftp::LogLevel::kInfo, "transfer done");
    EXPECT_TRUE(absl::StrContains(plain, "[INFO ] transfer done"));
    EXPECT_FALSE(absl::StrContains(plain, "connection.cpp"));

    const std::string with_loc =
        ysftp::FormatLogLine(ts, ysftp::LogLevel::kDebug, "handshake ok", "ssh_session.cpp", 42);
    EXPECT_TRUE(absl::StrContains(with_loc, "[DEBUG] [ssh_session.cpp:42] handshake ok"));
}

TEST(LoggerTest, RejectsConcurrentScopedLoggerInit) {
    ysftp::LogOptions opts;
    opts.write_to_stderr = false;

    auto first = ysftp::ScopedLogger::Init(opts);
    ASSERT_TRUE(first.ok()) << first.status();

    auto second = ysftp::ScopedLogger::Init(opts);
    EXPECT_FALSE(second.ok());
    EXPECT_TRUE(absl::IsFailedPrecondition(second.status()));
}

TEST(LoggerTest, ScopedLoggerWritesFilteredEntriesToFile) {
    const std::filesystem::path log_path =
        std::filesystem::path(testing::TempDir()) / "ysftp_logger_test.log";
    std::error_code ec;
    std::filesystem::remove(log_path, ec);
    auto cleanup = absl::MakeCleanup([&log_path] {
        std::error_code rm_ec;
        std::filesystem::remove(log_path, rm_ec);
    });

    // Warn level suppresses debug/info, records warn/error.
    {
        ysftp::LogOptions opts;
        opts.level = ysftp::LogLevel::kWarn;
        opts.log_file = ysftp::PathToUtf8(log_path);
        opts.write_to_stderr = false;

        auto logger = ysftp::ScopedLogger::Init(opts);
        ASSERT_TRUE(logger.ok()) << logger.status();

        YSFTP_LOG_DEBUG << "hidden-debug";
        YSFTP_LOG_INFO << "hidden-info";
        YSFTP_LOG_WARN << "visible-warn";
        YSFTP_LOG_ERROR << "visible-error";
        logger->Flush();
    }

    const std::string warn_contents = ReadAllText(log_path);
    EXPECT_FALSE(absl::StrContains(warn_contents, "hidden-debug"));
    EXPECT_FALSE(absl::StrContains(warn_contents, "hidden-info"));
    EXPECT_TRUE(absl::StrContains(warn_contents, "[WARN ]"));
    EXPECT_TRUE(absl::StrContains(warn_contents, "visible-warn"));
    EXPECT_TRUE(absl::StrContains(warn_contents, "[ERROR]"));
    EXPECT_TRUE(absl::StrContains(warn_contents, "visible-error"));

    // Debug level enables YSFTP_LOG_DEBUG and appends to the log file.
    {
        ysftp::LogOptions opts;
        opts.level = ysftp::LogLevel::kDebug;
        opts.log_file = ysftp::PathToUtf8(log_path);
        opts.write_to_stderr = false;

        auto logger = ysftp::ScopedLogger::Init(opts);
        ASSERT_TRUE(logger.ok()) << logger.status();

        YSFTP_LOG_DEBUG << "visible-debug";
        logger->Flush();
    }

    const std::string debug_contents = ReadAllText(log_path);
    EXPECT_TRUE(absl::StrContains(debug_contents, "[DEBUG]"));
    EXPECT_TRUE(absl::StrContains(debug_contents, "visible-debug"));
}

}  // namespace
