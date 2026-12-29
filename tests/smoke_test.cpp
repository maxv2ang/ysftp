#include <gtest/gtest.h>
#include <libssh2.h>
#include <yaml-cpp/yaml.h>

#include <mutex>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/string_view.h"
#include "ysftp/version.h"

namespace {

bool ContainsAlg(LIBSSH2_SESSION* session, int method_type, absl::string_view target) {
    const char** algs = nullptr;
    const int count = libssh2_session_supported_algs(session, method_type, &algs);
    if (count <= 0 || algs == nullptr) {
        return false;
    }
    auto free_algs = absl::MakeCleanup([session, algs] { libssh2_free(session, algs); });
    for (int i = 0; i < count; ++i) {
        if (target == algs[i]) {
            return true;
        }
    }
    return false;
}

TEST(SmokeTest, VersionBannerContainsDependencies) {
    const std::string banner = ysftp::BuildVersionBanner();
    EXPECT_NE(banner.find(ysftp::kVersion), std::string::npos);
    EXPECT_NE(banner.find("libssh2"), std::string::npos);
    EXPECT_NE(banner.find("LibreSSL"), std::string::npos);
    EXPECT_NE(banner.find("zlib"), std::string::npos);
}

TEST(SmokeTest, YamlCppParsesDocument) {
    const YAML::Node node = YAML::Load("ok: true\nport: 22\n");
    ASSERT_TRUE(node["ok"]);
    EXPECT_TRUE(node["ok"].as<bool>());
    ASSERT_TRUE(node["port"]);
    EXPECT_EQ(node["port"].as<int>(), 22);
}

TEST(SmokeTest, Libssh2SupportsModernAlgorithmsAndZlib) {
    static std::once_flag init_once;
    static int init_rc = -1;
    std::call_once(init_once, [] { init_rc = libssh2_init(0); });
    ASSERT_EQ(init_rc, 0);

    LIBSSH2_SESSION* session = libssh2_session_init();
    ASSERT_NE(session, nullptr);
    auto session_guard = absl::MakeCleanup([session] { libssh2_session_free(session); });

    EXPECT_TRUE(ContainsAlg(session, LIBSSH2_METHOD_HOSTKEY, "ssh-ed25519"));
    EXPECT_TRUE(ContainsAlg(session, LIBSSH2_METHOD_CRYPT_CS, "aes256-gcm@openssh.com"));

    ASSERT_EQ(libssh2_session_flag(session, LIBSSH2_FLAG_COMPRESS, 1), 0);
    EXPECT_TRUE(ContainsAlg(session, LIBSSH2_METHOD_COMP_CS, "zlib"));
}

}  // namespace
