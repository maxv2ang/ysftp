#include "ysftp/config/config.h"

#include <yaml-cpp/yaml.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <utility>

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "ysftp/util/path_util.h"
#include "ysftp/util/platform.h"

namespace ysftp {

absl::string_view ToString(HostKeyPolicy policy) {
    switch (policy) {
        case HostKeyPolicy::kAcceptNew:
            return "accept_new";
        case HostKeyPolicy::kStrict:
            return "strict";
        case HostKeyPolicy::kSkip:
            return "skip";
    }
    return "unknown";
}

absl::string_view ToString(ConflictPolicy policy) {
    switch (policy) {
        case ConflictPolicy::kOverwrite:
            return "overwrite";
        case ConflictPolicy::kSkip:
            return "skip";
        case ConflictPolicy::kResume:
            return "resume";
        case ConflictPolicy::kNewer:
            return "newer";
    }
    return "unknown";
}

absl::string_view ToString(TransferAction action) {
    switch (action) {
        case TransferAction::kUpload:
            return "upload";
        case TransferAction::kDownload:
            return "download";
    }
    return "unknown";
}

namespace {

absl::StatusOr<HostKeyPolicy> ParseHostKeyPolicy(absl::string_view value) {
    if (value == "accept_new") {
        return HostKeyPolicy::kAcceptNew;
    }
    if (value == "strict") {
        return HostKeyPolicy::kStrict;
    }
    if (value == "skip" || value == "insecure_skip") {
        return HostKeyPolicy::kSkip;
    }
    return absl::InvalidArgumentError(absl::StrCat("Invalid host_key policy '", value,
                                                   "' (expected: accept_new, strict, or skip)"));
}

absl::StatusOr<ConflictPolicy> ParseConflictPolicy(absl::string_view value) {
    if (value == "overwrite") {
        return ConflictPolicy::kOverwrite;
    }
    if (value == "skip") {
        return ConflictPolicy::kSkip;
    }
    if (value == "resume") {
        return ConflictPolicy::kResume;
    }
    if (value == "newer") {
        return ConflictPolicy::kNewer;
    }
    return absl::InvalidArgumentError(absl::StrCat(
        "Invalid on_exists policy '", value, "' (expected: overwrite, skip, resume, or newer)"));
}

absl::StatusOr<TransferAction> ParseAction(absl::string_view value) {
    if (value == "upload" || value == "put") {
        return TransferAction::kUpload;
    }
    if (value == "download" || value == "get") {
        return TransferAction::kDownload;
    }
    return absl::InvalidArgumentError(
        absl::StrCat("Invalid task action '", value, "' (expected: upload or download)"));
}

absl::StatusOr<std::string> ReadEnvVar(absl::string_view env_name,
                                       absl::string_view field_context) {
    if (env_name.empty()) {
        return absl::InvalidArgumentError(
            absl::StrCat(field_context, ": environment variable name cannot be empty"));
    }
    const std::string key(env_name);
    const char* value = std::getenv(key.c_str());
    if (value == nullptr) {
        return absl::InvalidArgumentError(
            absl::StrCat(field_context, ": environment variable '", env_name, "' is not set"));
    }
    return std::string(value);
}

absl::StatusOr<std::vector<std::string>> ParseStringList(const YAML::Node& node,
                                                         absl::string_view field_context) {
    if (!node.IsSequence()) {
        return absl::InvalidArgumentError(absl::StrCat(field_context, " must be a YAML list"));
    }
    std::vector<std::string> result;
    result.reserve(node.size());
    for (const auto& item : node) {
        if (!item.IsScalar()) {
            return absl::InvalidArgumentError(
                absl::StrCat(field_context, " entries must be strings"));
        }
        result.push_back(item.as<std::string>());
    }
    return result;
}

absl::StatusOr<ServerConfig> ParseServer(absl::string_view name, const YAML::Node& node) {
    const std::string ctx = absl::StrCat("servers.", name);
    if (!node.IsMap()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, " must be a YAML mapping"));
    }

    ServerConfig server;
    server.name = std::string(name);

    if (!node["host"] || !node["host"].IsScalar()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".host is required"));
    }
    server.host = node["host"].as<std::string>();
    if (server.host.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".host cannot be empty"));
    }

    if (!node["user"] || !node["user"].IsScalar()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".user is required"));
    }
    server.user = node["user"].as<std::string>();
    if (server.user.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".user cannot be empty"));
    }

    if (const YAML::Node port_node = node["port"]) {
        if (!port_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".port must be an integer"));
        }
        server.port = port_node.as<int>();
        if (server.port <= 0 || server.port > 65535) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ".port must be in range 1..65535, got ", server.port));
        }
    }

    if (const YAML::Node pw_env = node["password_env"]) {
        if (node["password"]) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ": specify either 'password' or 'password_env', not both"));
        }
        auto resolved = ReadEnvVar(pw_env.as<std::string>(), absl::StrCat(ctx, ".password_env"));
        if (!resolved.ok()) {
            return resolved.status();
        }
        server.password = std::move(*resolved);
    } else if (const YAML::Node pw = node["password"]) {
        if (!pw.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".password must be a string"));
        }
        server.password = pw.as<std::string>();
    }

    if (const YAML::Node key_node = node["key"]) {
        if (!key_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".key must be a file path string"));
        }
        const std::string raw_key = key_node.as<std::string>();
        if (raw_key.empty()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".key cannot be empty"));
        }
        server.private_key = ExpandLocalTilde(raw_key);
    }

    if (const YAML::Node pp_env = node["passphrase_env"]) {
        if (node["passphrase"]) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ": specify either 'passphrase' or 'passphrase_env', not both"));
        }
        auto resolved = ReadEnvVar(pp_env.as<std::string>(), absl::StrCat(ctx, ".passphrase_env"));
        if (!resolved.ok()) {
            return resolved.status();
        }
        server.passphrase = std::move(*resolved);
    } else if (const YAML::Node pp = node["passphrase"]) {
        if (!pp.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".passphrase must be a string"));
        }
        server.passphrase = pp.as<std::string>();
    }

    if (const YAML::Node hk_node = node["host_key"]) {
        if (!hk_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".host_key must be a string"));
        }
        auto policy = ParseHostKeyPolicy(hk_node.as<std::string>());
        if (!policy.ok()) {
            return policy.status();
        }
        server.host_key_policy = *policy;
    }

    if (const YAML::Node kh_node = node["known_hosts"]) {
        if (!kh_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".known_hosts must be a string"));
        }
        server.known_hosts_file = ExpandLocalTilde(kh_node.as<std::string>());
    } else {
        server.known_hosts_file = ExpandLocalTilde(defaults::kKnownHostsPath);
    }

    if (const YAML::Node mc_node = node["max_connections"]) {
        server.max_connections = mc_node.as<int>();
        if (server.max_connections <= 0) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ".max_connections must be positive"));
        }
    }

    return server;
}

absl::StatusOr<TaskConfig> ParseTask(std::size_t index, const YAML::Node& node,
                                     const AppConfig& app) {
    const std::string ctx = absl::StrCat("tasks[", index, "]");
    if (!node.IsMap()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, " must be a YAML mapping"));
    }

    TaskConfig task;
    if (const YAML::Node name_node = node["name"]) {
        if (!name_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".name must be a string"));
        }
        task.name = name_node.as<std::string>();
    } else {
        task.name = absl::StrCat("task-", index + 1);
    }

    const YAML::Node single_server = node["server"];
    const YAML::Node multi_servers = node["servers"];
    if (single_server && multi_servers) {
        return absl::InvalidArgumentError(
            absl::StrCat(ctx, ": specify either 'server' or 'servers', not both"));
    }

    if (single_server) {
        if (!single_server.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".server must be a string"));
        }
        task.servers.push_back(single_server.as<std::string>());
    } else if (multi_servers) {
        if (multi_servers.IsScalar() && multi_servers.as<std::string>() == "all") {
            task.servers = app.server_order;
        } else if (multi_servers.IsSequence()) {
            auto list = ParseStringList(multi_servers, absl::StrCat(ctx, ".servers"));
            if (!list.ok()) {
                return list.status();
            }
            task.servers = std::move(*list);
        } else {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ".servers must be 'all' or a list of server names"));
        }
    } else if (app.server_order.size() == 1) {
        task.servers.push_back(app.server_order.front());
    } else {
        return absl::InvalidArgumentError(
            absl::StrCat(ctx, ": 'server' or 'servers' is required when multiple servers exist"));
    }

    if (task.servers.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ": target servers list is empty"));
    }

    absl::flat_hash_set<std::string> seen_servers;
    for (const std::string& server_name : task.servers) {
        if (app.servers.find(server_name) == app.servers.end()) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ": unknown server '", server_name, "'"));
        }
        if (!seen_servers.insert(server_name).second) {
            return absl::InvalidArgumentError(
                absl::StrCat(ctx, ": duplicate server '", server_name, "'"));
        }
    }

    if (!node["action"] || !node["action"].IsScalar()) {
        return absl::InvalidArgumentError(
            absl::StrCat(ctx, ".action is required (upload or download)"));
    }
    auto action = ParseAction(node["action"].as<std::string>());
    if (!action.ok()) {
        return action.status();
    }
    task.action = *action;

    if (!node["from"] || !node["from"].IsScalar()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".from is required"));
    }
    task.from = node["from"].as<std::string>();
    if (task.from.empty()) {
        return absl::InvalidArgumentError(absl::StrCat(ctx, ".from cannot be empty"));
    }

    if (const YAML::Node to_node = node["to"]) {
        if (!to_node.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".to must be a string"));
        }
        task.to = to_node.as<std::string>();
    }

    if (const YAML::Node on_exists = node["on_exists"]) {
        if (!on_exists.IsScalar()) {
            return absl::InvalidArgumentError(absl::StrCat(ctx, ".on_exists must be a string"));
        }
        auto policy = ParseConflictPolicy(on_exists.as<std::string>());
        if (!policy.ok()) {
            return policy.status();
        }
        task.on_exists = *policy;
    }

    if (const YAML::Node inc = node["include"]) {
        auto list = ParseStringList(inc, absl::StrCat(ctx, ".include"));
        if (!list.ok()) {
            return list.status();
        }
        task.include = std::move(*list);
    }

    if (const YAML::Node exc = node["exclude"]) {
        auto list = ParseStringList(exc, absl::StrCat(ctx, ".exclude"));
        if (!list.ok()) {
            return list.status();
        }
        task.exclude = std::move(*list);
    }

    return task;
}

}  // namespace

absl::StatusOr<AppConfig> ParseConfigFromString(absl::string_view yaml_content) {
    YAML::Node root;
    try {
        root = YAML::Load(std::string(yaml_content));
    } catch (const YAML::Exception& ex) {
        return absl::InvalidArgumentError(absl::StrCat("YAML parse error: ", ex.what()));
    }

    if (!root || !root.IsMap()) {
        return absl::InvalidArgumentError("YAML root must be a mapping");
    }

    const YAML::Node servers_node = root["servers"];
    if (!servers_node || !servers_node.IsMap() || servers_node.size() == 0) {
        return absl::InvalidArgumentError("Config must define a non-empty 'servers' mapping");
    }

    AppConfig config;
    try {
        for (const auto& kv : servers_node) {
            if (!kv.first.IsScalar()) {
                return absl::InvalidArgumentError("Server names in 'servers' must be strings");
            }
            const std::string server_name = kv.first.as<std::string>();
            if (server_name.empty() || server_name == "all") {
                return absl::InvalidArgumentError(
                    absl::StrCat("Invalid server name '", server_name, "'"));
            }
            auto server = ParseServer(server_name, kv.second);
            if (!server.ok()) {
                return server.status();
            }
            if (!config.servers.emplace(server_name, std::move(*server)).second) {
                return absl::InvalidArgumentError(
                    absl::StrCat("Duplicate server name '", server_name, "'"));
            }
            config.server_order.push_back(server_name);
        }

        const YAML::Node tasks_node = root["tasks"];
        if (!tasks_node || !tasks_node.IsSequence() || tasks_node.size() == 0) {
            return absl::InvalidArgumentError("Config must define a non-empty 'tasks' list");
        }

        config.tasks.reserve(tasks_node.size());
        for (std::size_t i = 0; i < tasks_node.size(); ++i) {
            auto task = ParseTask(i, tasks_node[i], config);
            if (!task.ok()) {
                return task.status();
            }
            config.tasks.push_back(std::move(*task));
        }
    } catch (const YAML::Exception& ex) {
        return absl::InvalidArgumentError(absl::StrCat("YAML value conversion error: ", ex.what()));
    }

    return config;
}

absl::StatusOr<AppConfig> LoadConfigFromFile(absl::string_view path) {
    const std::string expanded = ExpandLocalTilde(path);
    std::ifstream file(PathFromUtf8(expanded), std::ios::binary);
    if (!file.is_open()) {
        return absl::NotFoundError(absl::StrCat("Cannot open config file: ", expanded));
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    if (file.bad()) {
        return absl::InternalError(absl::StrCat("Failed reading config file: ", expanded));
    }
    return ParseConfigFromString(buffer.str());
}

std::string RedactedConfigSummary(const AppConfig& config) {
    std::string out = absl::StrFormat("Config: %zu server(s), %zu task(s)\n", config.servers.size(),
                                      config.tasks.size());
    for (const std::string& name : config.server_order) {
        const ServerConfig& s = config.servers.at(name);
        std::vector<std::string> auth_modes;
        if (s.private_key.has_value()) {
            auth_modes.push_back(absl::StrCat("key(", *s.private_key,
                                              s.passphrase.has_value() ? ",+passphrase" : "", ")"));
        }
        if (s.password.has_value()) {
            auth_modes.push_back("password(***)");
        }
        if (auth_modes.empty()) {
            auth_modes.push_back("ssh-agent");
        }
        absl::StrAppend(&out, "  server ", s.name, ": ", s.user, "@", s.host, ":", s.port,
                        " [auth=", absl::StrJoin(auth_modes, ","),
                        ", host_key=", ToString(s.host_key_policy), "]\n");
    }
    for (const TaskConfig& t : config.tasks) {
        absl::StrAppend(&out, "  task ", t.name, ": ", ToString(t.action), " [",
                        absl::StrJoin(t.servers, ","), "] ", t.from, " -> ",
                        t.to.empty() ? "<default>" : t.to, " (on_exists=", ToString(t.on_exists),
                        ")\n");
    }
    return out;
}

}  // namespace ysftp
