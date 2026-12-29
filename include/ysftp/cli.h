#pragma once

#include <cstdio>
#include <string>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

enum class EarlyCliAction {
    kNone,
    kHelp,
    kVersion,
};

struct CliOptions {
    std::string config_path;
    std::string task_filter;
    std::string server_filter;
    bool dry_run = false;
    int concurrency = defaults::kConcurrency;
    bool no_progress = false;
    bool sha256 = false;
    std::string log_level = "info";
    std::string log_file;
};

struct CliParseResult {
    EarlyCliAction early_action = EarlyCliAction::kNone;
    CliOptions options;
    std::string error_message;

    bool ok() const { return error_message.empty(); }
};

// Returns true if the given flag token expects a separate following value argument.
bool FlagExpectsValue(absl::string_view arg);

// Scans raw CLI arguments (excluding argv[0]) for -h/--help or -v/--version before full parsing,
// respecting value-taking flags and the `--` end-of-options delimiter.
EarlyCliAction DetectEarlyCliAction(absl::Span<const char* const> args);

// Formats the human-readable CLI usage / help message.
std::string BuildHelpText(absl::string_view banner);

// Prints the formatted CLI help message to the given stream.
void PrintHelp(std::FILE* out, absl::string_view banner);

// Validates semantic constraints on parsed CLI options (required --config, positive --concurrency).
absl::Status ValidateCliOptions(const CliOptions& options);

// Parses argc/argv via Abseil Flags (after handling early -h/-v detection) and validates options.
// Note: updates process-global Abseil Flag values; unit tests should scope calls with FlagSaver.
CliParseResult ParseCliCommandLine(int argc, char* argv[], absl::string_view banner);

}  // namespace ysftp
