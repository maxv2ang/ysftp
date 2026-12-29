#include "ysftp/config/config.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"

namespace {

int SetTestEnv(const char* name, const char* value) {
#ifdef _WIN32
    return _putenv_s(name, value);
#else
    return ::setenv(name, value, 1);
#endif
}

void UnsetTestEnv(const char* name) {
#ifdef _WIN32
    (void)_putenv_s(name, "");
#else
    (void)::unsetenv(name);
#endif
}

TEST(ConfigTest, ParsesMinimalSingleServerWithImplicitServerBinding) {
    const char* yaml = R"(
servers:
  prod:
    host: 192.168.1.100
    user: deploy
    password: secret_plain_password

tasks:
  - action: upload
    from: ./app.tar.gz
    to: /opt/releases/
)";

    auto cfg = ysftp::ParseConfigFromString(yaml);
    ASSERT_TRUE(cfg.ok()) << cfg.status();
    ASSERT_EQ(cfg->servers.size(), 1U);
    ASSERT_EQ(cfg->tasks.size(), 1U);

    const ysftp::ServerConfig& s = cfg->servers.at("prod");
    EXPECT_EQ(s.host, "192.168.1.100");
    EXPECT_EQ(s.port, ysftp::defaults::kPort);
    EXPECT_EQ(s.user, "deploy");
    ASSERT_TRUE(s.password.has_value());
    EXPECT_EQ(*s.password, "secret_plain_password");
    EXPECT_FALSE(s.private_key.has_value());
    EXPECT_FALSE(s.passphrase.has_value());
    EXPECT_EQ(s.host_key_policy, ysftp::HostKeyPolicy::kAcceptNew);

    const ysftp::TaskConfig& t = cfg->tasks[0];
    EXPECT_EQ(t.name, "task-1");
    ASSERT_EQ(t.servers.size(), 1U);
    EXPECT_EQ(t.servers[0], "prod");
    EXPECT_EQ(t.action, ysftp::TransferAction::kUpload);
    EXPECT_EQ(t.from, "./app.tar.gz");
    EXPECT_EQ(t.to, "/opt/releases/");
    EXPECT_EQ(t.on_exists, ysftp::ConflictPolicy::kOverwrite);
}

TEST(ConfigTest, ParsesMultiServerAllAndEnvPasswordAndRedactsSummary) {
    ASSERT_EQ(SetTestEnv("YSFTP_TEST_PW", "super_secret_env_pw"), 0);
    auto unset_pw = absl::MakeCleanup([] { UnsetTestEnv("YSFTP_TEST_PW"); });

    const char* yaml = R"(
servers:
  web1:
    host: 10.0.0.1
    port: 2222
    user: ops
    password_env: YSFTP_TEST_PW
    host_key: strict
  web2:
    host: 10.0.0.2
    user: ops
    key: ~/.ssh/id_ed25519
    passphrase: key_secret_phrase
    host_key: skip

tasks:
  - name: deploy-all
    servers: all
    action: upload
    from: ./bin/app
    to: /srv/app
    on_exists: resume
  - name: fetch-logs
    servers: [web1, web2]
    action: download
    from: /var/log/app.log
    to: ./logs/{server}/
    on_exists: newer
    include: ["*.log"]
    exclude: ["*.tmp"]
)";

    auto cfg = ysftp::ParseConfigFromString(yaml);
    ASSERT_TRUE(cfg.ok()) << cfg.status();
    ASSERT_EQ(cfg->servers.size(), 2U);
    EXPECT_EQ(cfg->servers.at("web1").port, 2222);
    ASSERT_TRUE(cfg->servers.at("web1").password.has_value());
    EXPECT_EQ(*cfg->servers.at("web1").password, "super_secret_env_pw");
    EXPECT_EQ(cfg->servers.at("web1").host_key_policy, ysftp::HostKeyPolicy::kStrict);
    EXPECT_EQ(cfg->servers.at("web2").host_key_policy, ysftp::HostKeyPolicy::kSkip);
    ASSERT_TRUE(cfg->servers.at("web2").passphrase.has_value());
    EXPECT_EQ(*cfg->servers.at("web2").passphrase, "key_secret_phrase");

    ASSERT_EQ(cfg->tasks.size(), 2U);
    EXPECT_EQ(cfg->tasks[0].servers.size(), 2U);
    EXPECT_EQ(cfg->tasks[0].on_exists, ysftp::ConflictPolicy::kResume);
    EXPECT_EQ(cfg->tasks[1].action, ysftp::TransferAction::kDownload);
    EXPECT_EQ(cfg->tasks[1].on_exists, ysftp::ConflictPolicy::kNewer);
    ASSERT_EQ(cfg->tasks[1].include.size(), 1U);
    EXPECT_EQ(cfg->tasks[1].include[0], "*.log");

    const std::string summary = ysftp::RedactedConfigSummary(*cfg);
    EXPECT_EQ(summary.find("super_secret_env_pw"), std::string::npos);
    EXPECT_EQ(summary.find("key_secret_phrase"), std::string::npos);
    EXPECT_NE(summary.find("password(***)"), std::string::npos);
}

TEST(ConfigTest, RejectsInvalidConfigurations) {
    // Missing server reference when multiple servers exist
    const char* ambiguous = R"(
servers:
  a: { host: 1.1.1.1, user: u }
  b: { host: 2.2.2.2, user: u }
tasks:
  - action: upload
    from: a.txt
)";
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ParseConfigFromString(ambiguous).status()));

    // Unknown server
    const char* unknown_server = R"(
servers:
  a: { host: 1.1.1.1, user: u }
tasks:
  - server: ghost
    action: upload
    from: a.txt
)";
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ParseConfigFromString(unknown_server).status()));

    // Invalid port
    const char* bad_port = R"(
servers:
  a: { host: 1.1.1.1, port: 70000, user: u }
tasks:
  - action: upload
    from: a.txt
)";
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ParseConfigFromString(bad_port).status()));

    // Missing environment variable
    UnsetTestEnv("YSFTP_DEFINITELY_UNSET_VAR");
    const char* missing_env = R"(
servers:
  a: { host: 1.1.1.1, user: u, password_env: YSFTP_DEFINITELY_UNSET_VAR }
tasks:
  - action: upload
    from: a.txt
)";
    EXPECT_TRUE(absl::IsInvalidArgument(ysftp::ParseConfigFromString(missing_env).status()));
}

}  // namespace
