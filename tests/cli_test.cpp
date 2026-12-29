#include "ysftp/cli.h"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <vector>

#include "absl/flags/reflection.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"

namespace {

ysftp::CliParseResult RunParse(std::vector<std::string> args) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (std::string& s : args) {
        argv.push_back(s.data());
    }
    return ysftp::ParseCliCommandLine(static_cast<int>(argv.size()), argv.data(),
                                      "ysftp test-banner");
}

TEST(CliTest, DetectsHelpAndVersionFlagsAndRespectsValueSkipAndDelimiter) {
    const std::array<const char*, 1> help_short = {"-h"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(help_short), ysftp::EarlyCliAction::kHelp);

    const std::array<const char*, 2> help_long = {"--dry_run", "--help"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(help_long), ysftp::EarlyCliAction::kHelp);

    const std::array<const char*, 1> ver_short = {"-v"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(ver_short), ysftp::EarlyCliAction::kVersion);

    const std::array<const char*, 1> ver_long = {"--version"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(ver_long), ysftp::EarlyCliAction::kVersion);

    // Value-taking flags must not treat their argument as -h/-v.
    const std::array<const char*, 2> config_val_v = {"--config", "-v"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(config_val_v), ysftp::EarlyCliAction::kNone);

    const std::array<const char*, 2> logfile_val_h = {"-log-file", "-h"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(logfile_val_h), ysftp::EarlyCliAction::kNone);

    const std::array<const char*, 2> flagfile_val_v = {"--flagfile", "-v"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(flagfile_val_v), ysftp::EarlyCliAction::kNone);

    // Everything after `--` is positional and must not trigger help/version.
    const std::array<const char*, 2> after_delim = {"--", "-h"};
    EXPECT_EQ(ysftp::DetectEarlyCliAction(after_delim), ysftp::EarlyCliAction::kNone);
}

TEST(CliTest, BuildsHelpTextWithRequiredAndStandardFlags) {
    const std::string text = ysftp::BuildHelpText("ysftp test-banner");
    EXPECT_TRUE(absl::StrContains(text, "ysftp test-banner"));
    EXPECT_TRUE(absl::StrContains(text, "--config=<path>"));
    EXPECT_TRUE(absl::StrContains(text, "-h, --help"));
    EXPECT_TRUE(absl::StrContains(text, "-v, --version"));
}

TEST(CliTest, ValidatesCliOptions) {
    ysftp::CliOptions opts;
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ValidateCliOptions(opts)));

    opts.config_path = "deploy.yaml";
    opts.concurrency = 0;
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ValidateCliOptions(opts)));

    opts.concurrency = 4;
    EXPECT_TRUE(ysftp::ValidateCliOptions(opts).ok());
}

TEST(CliTest, ParsesCommandLineOptionsAndErrorsRepeatedly) {
    {
        absl::FlagSaver saver;
        const ysftp::CliParseResult ok =
            RunParse({"ysftp", "--config=deploy.yaml", "--task=up", "--server=web1", "--dry_run",
                      "--concurrency=8", "--no_progress", "--sha256", "--log_level=debug",
                      "--log_file=/tmp/ysftp.log"});
        ASSERT_TRUE(ok.ok()) << ok.error_message;
        EXPECT_EQ(ok.early_action, ysftp::EarlyCliAction::kNone);
        EXPECT_EQ(ok.options.config_path, "deploy.yaml");
        EXPECT_EQ(ok.options.task_filter, "up");
        EXPECT_EQ(ok.options.server_filter, "web1");
        EXPECT_TRUE(ok.options.dry_run);
        EXPECT_EQ(ok.options.concurrency, 8);
        EXPECT_TRUE(ok.options.no_progress);
        EXPECT_TRUE(ok.options.sha256);
        EXPECT_EQ(ok.options.log_level, "debug");
        EXPECT_EQ(ok.options.log_file, "/tmp/ysftp.log");
    }

    {
        absl::FlagSaver saver;
        const ysftp::CliParseResult unknown_long = RunParse({"ysftp", "--cfg=a.yaml"});
        EXPECT_FALSE(unknown_long.ok());
        EXPECT_EQ(unknown_long.error_message, "unknown option '--cfg'.");
    }

    {
        absl::FlagSaver saver;
        const ysftp::CliParseResult unknown_short = RunParse({"ysftp", "-x"});
        EXPECT_FALSE(unknown_short.ok());
        EXPECT_EQ(unknown_short.error_message, "unknown option '-x'.");
    }

    {
        absl::FlagSaver saver;
        const ysftp::CliParseResult extra_pos =
            RunParse({"ysftp", "--config=a.yaml", "extra.yaml"});
        EXPECT_FALSE(extra_pos.ok());
        EXPECT_EQ(extra_pos.error_message, "unexpected positional argument 'extra.yaml'.");
    }

    {
        absl::FlagSaver saver;
        const ysftp::CliParseResult empty_argv =
            ysftp::ParseCliCommandLine(0, nullptr, "ysftp test-banner");
        EXPECT_FALSE(empty_argv.ok());
        EXPECT_EQ(empty_argv.error_message, "missing required option '--config'.");
    }
}

}  // namespace
