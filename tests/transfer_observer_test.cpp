#include "ysftp/transfer/transfer_observer.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>

#include "ysftp/transfer/connection.h"
#include "ysftp/transfer/file_transfer_template.h"

namespace {

TEST(TransferObserverTest, ComposesProgressAndSha256DecoratorsForFullTransfer) {
    ysftp::ProgressReporter progress(/*enabled=*/false);
    ysftp::TransferOptions opts;
    opts.progress = &progress;
    opts.compute_sha256 = true;

    auto observer = ysftp::BuildTransferObserver(opts, /*is_resume=*/false);
    ASSERT_TRUE(observer->OnBegin("test", 3, /*initial_offset=*/0).ok());
    ASSERT_TRUE(observer->OnChunk("a").ok());
    ASSERT_TRUE(observer->OnChunk("bc").ok());

    ysftp::TransferResult res;
    ASSERT_TRUE(observer->OnComplete(&res).ok());
    observer->OnEnd();

    // SHA-256("abc")
    EXPECT_EQ(res.sha256, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(TransferObserverTest, OmitsSha256OnResumedTransfer) {
    ysftp::TransferOptions opts;
    opts.compute_sha256 = true;

    auto observer = ysftp::BuildTransferObserver(opts, /*is_resume=*/true);
    ASSERT_TRUE(observer->OnBegin("resumed", 10, /*initial_offset=*/5).ok());
    ASSERT_TRUE(observer->OnChunk("12345").ok());

    ysftp::TransferResult res;
    ASSERT_TRUE(observer->OnComplete(&res).ok());
    observer->OnEnd();

    EXPECT_TRUE(res.sha256.empty());
}

TEST(FileTransferTemplateTest, ExecutesLifecycleAndCleansUpOnStreamFailure) {
    class FakeFileTransfer final : public ysftp::FileTransferTemplate {
    public:
        explicit FakeFileTransfer(bool fail_stream) : fail_stream_(fail_stream) {}

        bool cleaned_up = false;
        bool finalized = false;

    protected:
        absl::Status Prepare(ysftp::TransferResult* result, ysftp::FileMetadata* src_meta,
                             ysftp::FileMetadata* dst_meta) override {
            result->local_path = "/tmp/a.txt";
            result->remote_path = "/remote/a.txt";
            src_meta->exists = true;
            src_meta->size = 3;
            dst_meta->exists = false;
            return absl::OkStatus();
        }
        absl::Status EnsureParentDirectory(const ysftp::TransferResult&) override {
            return absl::OkStatus();
        }
        absl::Status OpenEndpoints(const ysftp::TransferResult&, bool, bool,
                                   std::uint64_t) override {
            return absl::OkStatus();
        }
        std::string ProgressLabel(const ysftp::TransferResult&) const override { return "fake"; }
        absl::Status StreamData(ysftp::TransferStreamObserver& observer,
                                std::uint64_t* bytes_transferred) override {
            if (fail_stream_) {
                return absl::UnavailableError("socket dropped");
            }
            absl::Status st = observer.OnChunk("abc");
            if (!st.ok()) {
                return st;
            }
            *bytes_transferred = 3;
            return absl::OkStatus();
        }
        absl::Status Finalize(const ysftp::TransferResult&, bool) override {
            finalized = true;
            return absl::OkStatus();
        }
        void CleanupOnFailure(bool, const absl::Status&) noexcept override { cleaned_up = true; }

    private:
        bool fail_stream_ = false;
    };

    ysftp::TransferOptions opts;
    opts.compute_sha256 = true;

    // Success path computes SHA-256, finalizes, and does not invoke failure cleanup.
    {
        FakeFileTransfer ok_transfer(/*fail_stream=*/false);
        const ysftp::TransferResult res =
            ok_transfer.Execute("srv1", ysftp::TransferAction::kUpload, opts);
        EXPECT_TRUE(res.status.ok()) << res.status;
        EXPECT_EQ(res.bytes_transferred, 3U);
        EXPECT_EQ(res.sha256, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        EXPECT_TRUE(ok_transfer.finalized);
        EXPECT_FALSE(ok_transfer.cleaned_up);
    }

    // Failure path invokes CleanupOnFailure and skips Finalize.
    {
        FakeFileTransfer fail_transfer(/*fail_stream=*/true);
        const ysftp::TransferResult res =
            fail_transfer.Execute("srv1", ysftp::TransferAction::kUpload, opts);
        EXPECT_TRUE(absl::IsUnavailable(res.status));
        EXPECT_FALSE(fail_transfer.finalized);
        EXPECT_TRUE(fail_transfer.cleaned_up);
    }
}

}  // namespace
