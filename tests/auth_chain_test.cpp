#include "ysftp/ssh/auth_chain.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"

namespace {

class StubAuthHandler final : public ysftp::AuthHandler {
public:
    StubAuthHandler(std::string name, bool can_handle, absl::Status result,
                    std::vector<std::string>* trace)
        : name_(std::move(name)),
          can_handle_(can_handle),
          result_(std::move(result)),
          trace_(trace) {}

    absl::string_view name() const override { return name_; }
    bool CanHandle(const ysftp::AuthContext&) const override { return can_handle_; }
    absl::Status Authenticate(const ysftp::AuthContext&) const override {
        trace_->push_back(name_);
        return result_;
    }

private:
    std::string name_;
    bool can_handle_ = false;
    absl::Status result_;
    std::vector<std::string>* trace_ = nullptr;
};

TEST(AuthChainTest, ParsesOfferedAuthMethods) {
    EXPECT_TRUE(ysftp::IsAuthMethodOffered("", "publickey"));
    EXPECT_TRUE(ysftp::IsAuthMethodOffered("publickey,password", "password"));
    EXPECT_TRUE(
        ysftp::IsAuthMethodOffered("publickey,keyboard-interactive", "keyboard-interactive"));
    EXPECT_FALSE(ysftp::IsAuthMethodOffered("publickey,password", "keyboard-interactive"));
}

TEST(AuthChainTest, FallsBackAcrossHandlersAndShortCircuitsOnSuccess) {
    std::vector<std::string> trace;
    ysftp::AuthChain chain;
    chain.AddHandler(std::make_unique<StubAuthHandler>("skipped", /*can_handle=*/false,
                                                       absl::OkStatus(), &trace));
    chain.AddHandler(std::make_unique<StubAuthHandler>(
        "key", /*can_handle=*/true, absl::UnauthenticatedError("key rejected"), &trace));
    chain.AddHandler(std::make_unique<StubAuthHandler>("password", /*can_handle=*/true,
                                                       absl::OkStatus(), &trace));
    chain.AddHandler(std::make_unique<StubAuthHandler>(
        "kbdint", /*can_handle=*/true, absl::UnauthenticatedError("should not run"), &trace));

    ysftp::ServerConfig server;
    server.user = "ops";
    server.host = "10.0.0.1";

    ysftp::AuthContext ctx;
    ctx.server = &server;
    const absl::Status st = chain.Execute(ctx);
    EXPECT_TRUE(st.ok()) << st;
    EXPECT_EQ(trace, (std::vector<std::string>{"key", "password"}));
}

TEST(AuthChainTest, StopsImmediatelyOnCancelOrTimeout) {
    std::vector<std::string> trace;
    ysftp::AuthChain chain;
    chain.AddHandler(std::make_unique<StubAuthHandler>(
        "key", /*can_handle=*/true, absl::DeadlineExceededError("timed out"), &trace));
    chain.AddHandler(std::make_unique<StubAuthHandler>("password", /*can_handle=*/true,
                                                       absl::OkStatus(), &trace));

    ysftp::AuthContext ctx;
    const absl::Status st = chain.Execute(ctx);
    EXPECT_TRUE(absl::IsDeadlineExceeded(st));
    EXPECT_EQ(trace, (std::vector<std::string>{"key"}));
}

TEST(AuthChainTest, DefaultAuthChainIsReusableAndRejectsNullContextSafely) {
    const ysftp::AuthChain& first = ysftp::DefaultAuthChain();
    const ysftp::AuthChain& second = ysftp::DefaultAuthChain();
    EXPECT_EQ(&first, &second);

    ysftp::AuthContext empty_ctx;
    const absl::Status st = first.Execute(empty_ctx);
    EXPECT_TRUE(absl::IsUnauthenticated(st));
}

}  // namespace
