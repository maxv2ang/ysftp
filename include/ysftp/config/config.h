#pragma once

#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "ysftp/config/defaults.h"

namespace ysftp {

struct ServerConfig {
    std::string name;
    std::string host;
    int port = defaults::kPort;
    std::string user;

    std::optional<std::string> password;
    std::optional<std::string> private_key;
    std::optional<std::string> passphrase;

    HostKeyPolicy host_key_policy = defaults::kHostKeyPolicy;
    std::string known_hosts_file = std::string(defaults::kKnownHostsPath);

    int max_connections = defaults::kMaxConnectionsPerServer;
    absl::Duration connect_timeout = defaults::kConnectTimeout;
    absl::Duration io_timeout = defaults::kIoTimeout;
    int keepalive_interval_sec = defaults::kKeepaliveIntervalSec;
    bool tcp_nodelay = defaults::kTcpNoDelay;
    bool compression = defaults::kEnableCompression;
};

struct TaskConfig {
    std::string name;
    std::vector<std::string> servers;
    TransferAction action = TransferAction::kUpload;
    std::string from;
    std::string to;
    ConflictPolicy on_exists = defaults::kConflictPolicy;
    std::vector<std::string> include;
    std::vector<std::string> exclude;
};

struct AppConfig {
    absl::flat_hash_map<std::string, ServerConfig> servers;
    std::vector<std::string> server_order;
    std::vector<TaskConfig> tasks;
};

// Loads and validates YAML configuration from a file on disk.
absl::StatusOr<AppConfig> LoadConfigFromFile(absl::string_view path);

// Parses and validates YAML configuration from an in-memory string.
absl::StatusOr<AppConfig> ParseConfigFromString(absl::string_view yaml_content);

// Formats a human-readable summary of the configuration with all secrets redacted.
std::string RedactedConfigSummary(const AppConfig& config);

}  // namespace ysftp
