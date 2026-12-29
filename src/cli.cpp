#include "ysftp/cli.h"

#include <mutex>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/flags/usage.h"
#include "absl/flags/usage_config.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "ysftp/version.h"

ABSL_FLAG(std::string, config, "", "Path to YAML configuration file.");
ABSL_FLAG(std::string, task, "", "Optional: run only the task with this name.");
ABSL_FLAG(std::string, server, "", "Optional: run only tasks targeting this server.");
ABSL_FLAG(bool, dry_run, false, "Preview planned transfers without connecting or writing files.");
ABSL_FLAG(int, concurrency, ysftp::defaults::kConcurrency,
          "Maximum concurrent transfers across worker threads.");
ABSL_FLAG(bool, no_progress, false, "Disable live transfer progress display.");
ABSL_FLAG(bool, sha256, false, "Compute and display streaming SHA-256 digest for full transfers.");
ABSL_FLAG(std::string, log_level, "info", "Log verbosity level: debug, info, warn, or error.");
ABSL_FLAG(std::string, log_file, "", "Optional path to append formatted log entries.");

namespace ysftp {

bool FlagExpectsValue(absl::string_view arg) {
    if (absl::StartsWith(arg, "--")) {
        arg.remove_prefix(2);
    } else if (absl::StartsWith(arg, "-")) {
        arg.remove_prefix(1);
    } else {
        return false;
    }
    return arg == "config" || arg == "task" || arg == "server" || arg == "concurrency" ||
           arg == "log_level" || arg == "log-level" || arg == "log_file" || arg == "log-file" ||
           arg == "flagfile" || arg == "fromenv" || arg == "tryfromenv" || arg == "undefok";
}

EarlyCliAction DetectEarlyCliAction(absl::Span<const char* const> args) {
    bool skip_next_value = false;
    for (const char* raw : args) {
        if (raw == nullptr) {
            continue;
        }
        const absl::string_view arg(raw);
        if (skip_next_value) {
            skip_next_value = false;
            continue;
        }
        if (arg == "--") {
            break;
        }
        if (arg == "-h" || arg == "--help" || arg == "-help") {
            return EarlyCliAction::kHelp;
        }
        if (arg == "-v" || arg == "--version" || arg == "-version") {
            return EarlyCliAction::kVersion;
        }
        if (FlagExpectsValue(arg)) {
            skip_next_value = true;
        }
    }
    return EarlyCliAction::kNone;
}

std::string BuildHelpText(absl::string_view banner) {
    return absl::StrFormat(
        "%s\n\n"
        "Usage:\n"
        "  ysftp --config=<path> [options]\n\n"
        "Required:\n"
        "  --config=<path>         Path to YAML configuration file\n\n"
        "Options:\n"
        "  --task=<name>           Run only the task with this name\n"
        "  --server=<name>         Run only tasks targeting this server\n"
        "  --dry_run               Preview planned transfers without connecting\n"
        "  --concurrency=<N>       Maximum concurrent transfers (default: %d)\n"
        "  --no_progress           Disable live transfer progress display\n"
        "  --sha256                Compute streaming SHA-256 digest for full transfers\n"
        "  --log_level=<level>     Log verbosity: debug, info, warn, error (default: info)\n"
        "  --log_file=<path>       Append formatted log entries to file\n"
        "  -h, --help              Show this help message and exit\n"
        "  -v, --version           Show version information and exit\n\n"
        "Examples:\n"
        "  ysftp --config=deploy.yaml\n"
        "  ysftp --config=deploy.yaml --dry_run\n"
        "  ysftp --config=deploy.yaml --server=web1 --concurrency=4\n",
        banner, defaults::kConcurrency);
}

void PrintHelp(std::FILE* out, absl::string_view banner) {
    if (out == nullptr) {
        return;
    }
    const std::string help = BuildHelpText(banner);
    absl::FPrintF(out, "%s", help);
}

absl::Status ValidateCliOptions(const CliOptions& options) {
    if (options.concurrency <= 0) {
        return absl::InvalidArgumentError("'--concurrency' must be a positive integer.");
    }
    if (options.config_path.empty()) {
        return absl::InvalidArgumentError("missing required option '--config'.");
    }
    return absl::OkStatus();
}

CliParseResult ParseCliCommandLine(int argc, char* argv[], absl::string_view banner) {
    CliParseResult result;
    if (argc <= 0 || argv == nullptr) {
        result.error_message = "missing required option '--config'.";
        return result;
    }
    if (argc > 1) {
        result.early_action =
            DetectEarlyCliAction(absl::MakeConstSpan(argv + 1, static_cast<std::size_t>(argc - 1)));
        if (result.early_action != EarlyCliAction::kNone) {
            return result;
        }
    }

    // Abseil aborts if SetProgramUsageMessage() is called more than once per process.
    static std::once_flag usage_once;
    std::call_once(usage_once, [banner] {
        absl::FlagsUsageConfig usage_config;
        usage_config.contains_help_flags = [](absl::string_view filename) {
            return absl::EndsWith(filename, "cli.cpp");
        };
        usage_config.contains_helpshort_flags = usage_config.contains_help_flags;
        usage_config.version_string = [] { return absl::StrCat(BuildVersionBanner(), "\n"); };
        absl::SetFlagsUsageConfig(usage_config);
        absl::SetProgramUsageMessage(banner);
    });

    std::vector<char*> positional_args;
    std::vector<absl::UnrecognizedFlag> unrecognized_flags;
    absl::ParseAbseilFlagsOnly(argc, argv, positional_args, unrecognized_flags);

    if (!unrecognized_flags.empty()) {
        const std::string& unknown = unrecognized_flags.front().flag_name;
        const absl::string_view prefix = unknown.size() == 1 ? "-" : "--";
        result.error_message = absl::StrCat("unknown option '", prefix, unknown, "'.");
        return result;
    }

    if (positional_args.size() > 1) {
        const absl::string_view unexpected =
            positional_args[1] != nullptr ? absl::string_view(positional_args[1]) : "";
        result.error_message = absl::StrCat("unexpected positional argument '", unexpected, "'.");
        return result;
    }

    result.options.config_path = absl::GetFlag(FLAGS_config);
    result.options.task_filter = absl::GetFlag(FLAGS_task);
    result.options.server_filter = absl::GetFlag(FLAGS_server);
    result.options.dry_run = absl::GetFlag(FLAGS_dry_run);
    result.options.concurrency = absl::GetFlag(FLAGS_concurrency);
    result.options.no_progress = absl::GetFlag(FLAGS_no_progress);
    result.options.sha256 = absl::GetFlag(FLAGS_sha256);
    result.options.log_level = absl::GetFlag(FLAGS_log_level);
    result.options.log_file = absl::GetFlag(FLAGS_log_file);

    absl::Status valid_st = ValidateCliOptions(result.options);
    if (!valid_st.ok()) {
        result.error_message = std::string(valid_st.message());
    }
    return result;
}

}  // namespace ysftp
