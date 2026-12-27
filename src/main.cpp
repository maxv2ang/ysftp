#include <csignal>
#include <iostream>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/flags/usage.h"
#include "absl/log/initialize.h"
#include "absl/log/log.h"
#include "version.h"

ABSL_FLAG(std::string, config, "", "Path to YAML configuration file.");
ABSL_FLAG(bool, show_version, false, "Print version and dependency banner.");

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);

    const std::string banner = ysftp::BuildVersionBanner();
    absl::SetProgramUsageMessage(banner);
    const std::vector<char*> positional_args = absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

    if (positional_args.size() > 1) {
        std::cerr << "Error: unexpected positional argument '" << positional_args[1]
                  << "'. Use --config=<path> to specify the YAML config file.\n";
        return 1;
    }

    if (absl::GetFlag(FLAGS_show_version) || absl::GetFlag(FLAGS_config).empty()) {
        std::cout << banner << '\n';
        return 0;
    }

    LOG(INFO) << "Config path: " << absl::GetFlag(FLAGS_config);
    return 0;
}
