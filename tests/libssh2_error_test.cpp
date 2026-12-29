#include "ysftp/ssh/libssh2_error.h"

#include <gtest/gtest.h>

#include <mutex>

#include "absl/cleanup/cleanup.h"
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

TEST(Libssh2ErrorTest, NeverReturnsOkStatusOnFreshSessionWithZeroErrno) {
    static std::once_flag init_once;
    static int init_rc = -1;
    std::call_once(init_once, [] { init_rc = libssh2_init(0); });
    ASSERT_EQ(init_rc, 0);

    LIBSSH2_SESSION* session = libssh2_session_init();
    ASSERT_NE(session, nullptr);
    auto free_session = absl::MakeCleanup([session] { libssh2_session_free(session); });

    const absl::Status sess_err = ysftp::Libssh2SessionError(session, "realpath");
    EXPECT_TRUE(absl::IsInternal(sess_err)) << sess_err;

    const absl::Status sftp_err = ysftp::SftpError(nullptr, session, "sftp_read");
    EXPECT_TRUE(absl::IsInternal(sftp_err)) << sftp_err;
}

}  // namespace
