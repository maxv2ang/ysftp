#include "ysftp/ssh/libssh2_error.h"

#include <gtest/gtest.h>

#include "absl/status/status.h"

namespace {

TEST(Libssh2ErrorTest, FormatsKnownSftpStatusNames) {
    EXPECT_EQ(ysftp::SftpStatusCodeName(LIBSSH2_FX_OK), "FX_OK");
    EXPECT_EQ(ysftp::SftpStatusCodeName(LIBSSH2_FX_NO_SUCH_FILE), "FX_NO_SUCH_FILE");
    EXPECT_EQ(ysftp::SftpStatusCodeName(LIBSSH2_FX_PERMISSION_DENIED), "FX_PERMISSION_DENIED");
    EXPECT_EQ(ysftp::SftpStatusCodeName(999999UL), "FX_UNKNOWN");
}

TEST(Libssh2ErrorTest, HandlesNullSessionGracefully) {
    const absl::Status st = ysftp::Libssh2SessionError(nullptr, "handshake");
    EXPECT_TRUE(absl::IsInternal(st));
    EXPECT_NE(st.message().find("handshake"), std::string::npos);
}

}  // namespace
