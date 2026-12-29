#include "ysftp/util/checksum.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "ysftp/util/platform.h"

namespace {

TEST(ChecksumTest, MatchesStandardSha256Vectors) {
    // SHA-256("")
    auto empty_hasher = ysftp::Sha256Hasher::Create();
    ASSERT_TRUE(empty_hasher.ok());
    auto empty_hex = empty_hasher->FinalizeHex();
    ASSERT_TRUE(empty_hex.ok());
    EXPECT_EQ(*empty_hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

    // Second finalize must fail cleanly.
    EXPECT_TRUE(absl::IsFailedPrecondition(empty_hasher->FinalizeHex().status()));

    // SHA-256("abc") fed across multiple streaming chunks.
    auto stream_hasher = ysftp::Sha256Hasher::Create();
    ASSERT_TRUE(stream_hasher.ok());
    ASSERT_TRUE(stream_hasher->Update("a").ok());
    ASSERT_TRUE(stream_hasher->Update("bc").ok());
    auto abc_hex = stream_hasher->FinalizeHex();
    ASSERT_TRUE(abc_hex.ok());
    EXPECT_EQ(*abc_hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(ChecksumTest, ComputesFileSha256) {
    const std::filesystem::path tmp_file =
        std::filesystem::path(testing::TempDir()) / "ysftp_sha256_test.bin";
    auto remove_tmp = absl::MakeCleanup([&tmp_file] {
        std::error_code ec;
        std::filesystem::remove(tmp_file, ec);
    });

    {
        std::ofstream out(tmp_file, std::ios::binary);
        ASSERT_TRUE(out.is_open());
        out << "abc";
    }

    auto digest = ysftp::ComputeFileSha256(ysftp::PathToUtf8(tmp_file));
    ASSERT_TRUE(digest.ok()) << digest.status();
    EXPECT_EQ(*digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    // Passing a directory must fail instead of silently returning SHA-256("").
    auto dir_digest = ysftp::ComputeFileSha256(ysftp::PathToUtf8(testing::TempDir()));
    EXPECT_FALSE(dir_digest.ok());
}

}  // namespace
