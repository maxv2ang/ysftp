#include "ysftp/transfer/progress.h"

#include <gtest/gtest.h>

#include <string>

namespace {

TEST(ProgressTest, FormatsBytesAcrossUnits) {
    EXPECT_EQ(ysftp::FormatBytes(0), "0 B");
    EXPECT_EQ(ysftp::FormatBytes(512), "512 B");
    EXPECT_EQ(ysftp::FormatBytes(1024), "1.00 KiB");
    EXPECT_EQ(ysftp::FormatBytes(1024 * 1024 * 2), "2.00 MiB");
    EXPECT_EQ(ysftp::FormatBytes(1024ULL * 1024ULL * 1024ULL), "1.00 GiB");
}

TEST(ProgressTest, FormatsProgressLineWithBarAndEta) {
    const std::string line =
        ysftp::FormatProgressLine("[web1] up app.tar.gz", 512 * 1024, 1024 * 1024, 256.0 * 1024.0);
    EXPECT_NE(line.find("[web1] up app.tar.gz"), std::string::npos);
    EXPECT_NE(line.find("50.0%"), std::string::npos);
    EXPECT_NE(line.find("512.00 KiB/1.00 MiB"), std::string::npos);
    EXPECT_NE(line.find("256.00 KiB/s"), std::string::npos);
    EXPECT_NE(line.find("ETA 00:02"), std::string::npos);
}

TEST(ProgressTest, DisabledReporterIsNoOp) {
    ysftp::ProgressReporter reporter(/*enabled=*/false);
    reporter.BeginItem("test", 1000, 0);
    reporter.Update(500);
    reporter.EndItem();
}

}  // namespace
