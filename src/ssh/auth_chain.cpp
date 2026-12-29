#include "ysftp/ssh/auth_chain.h"

#include <libssh2.h>
#include <openssl/crypto.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/time/clock.h"
#include "ysftp/ssh/libssh2_error.h"
#include "ysftp/ssh/ssh_session.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"
#include "ysftp/util/platform.h"

namespace ysftp {

namespace {

absl::Status WaitBeforeDeadline(SshSession& ssh, absl::Time deadline, absl::string_view phase) {
    const absl::Duration rem = deadline - absl::Now();
    if (rem <= absl::ZeroDuration()) {
        return absl::DeadlineExceededError(absl::StrCat(phase, " timed out"));
    }
    return ssh.WaitSocket(rem);
}

absl::Status WaitLocalAgentRetry(const SshSession& ssh, absl::Time deadline, absl::string_view op) {
    if (ssh.cancel_token() != nullptr && ssh.cancel_token()->HasBeenNotified()) {
        return absl::CancelledError(absl::StrCat(op, " cancelled"));
    }
    if (absl::Now() >= deadline) {
        return absl::DeadlineExceededError(absl::StrCat(op, " timed out"));
    }
    absl::SleepFor(absl::Milliseconds(10));
    return absl::OkStatus();
}

struct KeyboardInteractiveContext {
    const std::string* password = nullptr;
};

void KeyboardInteractiveCallback(const char* /*name*/, int /*name_len*/,
                                 const char* /*instruction*/, int /*instruction_len*/,
                                 int num_prompts, const LIBSSH2_USERAUTH_KBDINT_PROMPT* prompts,
                                 LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses, void** abstract) {
    if (abstract == nullptr || *abstract == nullptr || num_prompts <= 0) {
        return;
    }
    const auto* ctx = static_cast<const KeyboardInteractiveContext*>(*abstract);
    if (ctx->password == nullptr) {
        return;
    }
    for (int i = 0; i < num_prompts; ++i) {
        // Only fill non-echo password prompts to avoid leaking password into echoed prompts.
        if (prompts != nullptr && prompts[i].echo != 0) {
            continue;
        }
        const std::size_t len = ctx->password->size();
        auto* buf = static_cast<char*>(std::malloc(len + 1));
        if (buf == nullptr) {
            continue;
        }
        std::memcpy(buf, ctx->password->data(), len);
        buf[len] = '\0';
        responses[i].text = buf;
        responses[i].length = static_cast<unsigned int>(len);
    }
}

absl::Status TryPublicKeyFileAuth(SshSession& ssh, absl::string_view user,
                                  const std::string& priv_key, const char* passphrase,
                                  absl::Time deadline) {
    if (ssh.raw() == nullptr) {
        return absl::FailedPreconditionError("SSH session is not connected");
    }

    auto priv_data = ReadLocalFileToString(priv_key);
    if (!priv_data.ok()) {
        return absl::UnauthenticatedError(absl::StrCat("Cannot read private key file '", priv_key,
                                                       "': ", priv_data.status().message()));
    }
    absl::Cleanup cleanse_priv = [&priv_data] {
        if (!priv_data->empty()) {
            OPENSSL_cleanse(priv_data->data(), priv_data->size());
        }
    };

    std::string pub_data;
    const std::string pub_candidate = absl::StrCat(priv_key, ".pub");
    std::error_code ec;
    if (std::filesystem::exists(PathFromUtf8(pub_candidate), ec) && !ec) {
        auto read_pub = ReadLocalFileToString(pub_candidate);
        if (read_pub.ok()) {
            pub_data = std::move(*read_pub);
        }
    }
    const char* pub_ptr = pub_data.empty() ? nullptr : pub_data.data();

    for (;;) {
        const int rc = libssh2_userauth_publickey_frommemory(
            ssh.raw(), user.data(), user.size(), pub_ptr, pub_data.size(), priv_data->data(),
            priv_data->size(), passphrase);
        if (rc == 0) {
            YSFTP_LOG_DEBUG << "Authenticated using public key: " << priv_key;
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, deadline, "Public key authentication");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(ssh.raw(), "Public key authentication failed");
    }
}

bool HasConnectedSession(const AuthContext& ctx) {
    return ctx.ssh != nullptr && ctx.ssh->raw() != nullptr && ctx.server != nullptr;
}

class PublicKeyFileAuthHandler final : public AuthHandler {
public:
    absl::string_view name() const override { return "publickey-file"; }

    bool CanHandle(const AuthContext& ctx) const override {
        return HasConnectedSession(ctx) && ctx.server->private_key.has_value() &&
               IsAuthMethodOffered(ctx.offered_methods, "publickey");
    }

    absl::Status Authenticate(const AuthContext& ctx) const override {
        if (!HasConnectedSession(ctx)) {
            return absl::InvalidArgumentError("Invalid auth context");
        }
        if (!ctx.server->private_key.has_value()) {
            return absl::InvalidArgumentError("No private key configured");
        }
        const char* passphrase =
            ctx.server->passphrase.has_value() ? ctx.server->passphrase->c_str() : nullptr;
        return TryPublicKeyFileAuth(*ctx.ssh, ctx.server->user, *ctx.server->private_key,
                                    passphrase, ctx.deadline);
    }
};

class SshAgentAuthHandler final : public AuthHandler {
public:
    absl::string_view name() const override { return "ssh-agent"; }

    bool CanHandle(const AuthContext& ctx) const override {
        return HasConnectedSession(ctx) && !ctx.server->private_key.has_value() &&
               !ctx.server->password.has_value() &&
               IsAuthMethodOffered(ctx.offered_methods, "publickey");
    }

    absl::Status Authenticate(const AuthContext& ctx) const override {
        if (!HasConnectedSession(ctx)) {
            return absl::InvalidArgumentError("Invalid auth context");
        }
        SshSession& ssh = *ctx.ssh;
        const ServerConfig& server = *ctx.server;

        LIBSSH2_AGENT* agent = libssh2_agent_init(ssh.raw());
        if (agent == nullptr) {
            return absl::UnavailableError("Failed to initialize SSH agent handle");
        }
        absl::Cleanup free_agent = [agent] { libssh2_agent_free(agent); };

        for (;;) {
            const int rc = libssh2_agent_connect(agent);
            if (rc == 0) {
                break;
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                absl::Status wait = WaitLocalAgentRetry(ssh, ctx.deadline, "SSH agent connect");
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return absl::UnavailableError("Could not connect to ssh-agent");
        }
        absl::Cleanup disconnect_agent = [agent] { libssh2_agent_disconnect(agent); };

        for (;;) {
            const int rc = libssh2_agent_list_identities(agent);
            if (rc == 0) {
                break;
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                absl::Status wait =
                    WaitLocalAgentRetry(ssh, ctx.deadline, "SSH agent list identities");
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return absl::UnavailableError("Could not list ssh-agent identities");
        }

        struct libssh2_agent_publickey* identity = nullptr;
        struct libssh2_agent_publickey* prev_identity = nullptr;
        while (libssh2_agent_get_identity(agent, &identity, prev_identity) == 0) {
            prev_identity = identity;
            for (;;) {
                const int rc = libssh2_agent_userauth(agent, server.user.c_str(), identity);
                if (rc == 0) {
                    YSFTP_LOG_DEBUG << "Authenticated using ssh-agent identity";
                    return absl::OkStatus();
                }
                if (rc == LIBSSH2_ERROR_EAGAIN) {
                    absl::Status wait =
                        WaitBeforeDeadline(ssh, ctx.deadline, "SSH agent authentication");
                    if (!wait.ok()) {
                        return wait;
                    }
                    continue;
                }
                break;
            }
        }
        return absl::UnauthenticatedError("No ssh-agent identity accepted by server");
    }
};

class DefaultKeyFilesAuthHandler final : public AuthHandler {
public:
    absl::string_view name() const override { return "default-keys"; }

    bool CanHandle(const AuthContext& ctx) const override {
        return HasConnectedSession(ctx) && !ctx.server->private_key.has_value() &&
               !ctx.server->password.has_value() &&
               IsAuthMethodOffered(ctx.offered_methods, "publickey");
    }

    absl::Status Authenticate(const AuthContext& ctx) const override {
        if (!HasConnectedSession(ctx)) {
            return absl::InvalidArgumentError("Invalid auth context");
        }
        constexpr absl::string_view kDefaultKeys[] = {
            "~/.ssh/id_ed25519",
            "~/.ssh/id_ecdsa",
            "~/.ssh/id_rsa",
        };
        absl::Status last_error =
            absl::UnauthenticatedError("No default SSH key accepted by server");
        for (absl::string_view key_tpl : kDefaultKeys) {
            const std::string key_path = ExpandLocalTilde(key_tpl);
            std::error_code ec;
            if (!std::filesystem::exists(PathFromUtf8(key_path), ec) || ec) {
                continue;
            }
            absl::Status st = TryPublicKeyFileAuth(*ctx.ssh, ctx.server->user, key_path,
                                                   /*passphrase=*/nullptr, ctx.deadline);
            if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
                return st;
            }
            last_error = std::move(st);
        }
        return last_error;
    }
};

class PasswordAuthHandler final : public AuthHandler {
public:
    absl::string_view name() const override { return "password"; }

    bool CanHandle(const AuthContext& ctx) const override {
        return HasConnectedSession(ctx) && ctx.server->password.has_value() &&
               IsAuthMethodOffered(ctx.offered_methods, "password");
    }

    absl::Status Authenticate(const AuthContext& ctx) const override {
        if (!HasConnectedSession(ctx)) {
            return absl::InvalidArgumentError("Invalid auth context");
        }
        if (!ctx.server->password.has_value()) {
            return absl::InvalidArgumentError("No password configured");
        }
        SshSession& ssh = *ctx.ssh;
        const std::string& user = ctx.server->user;
        const std::string& password = *ctx.server->password;

        for (;;) {
            const int rc = libssh2_userauth_password_ex(
                ssh.raw(), user.data(), static_cast<unsigned int>(user.size()), password.data(),
                static_cast<unsigned int>(password.size()), nullptr);
            if (rc == 0) {
                return absl::OkStatus();
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                absl::Status wait =
                    WaitBeforeDeadline(ssh, ctx.deadline, "Password authentication");
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return Libssh2SessionError(ssh.raw(), "Password authentication failed");
        }
    }
};

class KeyboardInteractiveAuthHandler final : public AuthHandler {
public:
    absl::string_view name() const override { return "keyboard-interactive"; }

    bool CanHandle(const AuthContext& ctx) const override {
        return HasConnectedSession(ctx) && ctx.server->password.has_value() &&
               IsAuthMethodOffered(ctx.offered_methods, "keyboard-interactive");
    }

    absl::Status Authenticate(const AuthContext& ctx) const override {
        if (!HasConnectedSession(ctx)) {
            return absl::InvalidArgumentError("Invalid auth context");
        }
        if (!ctx.server->password.has_value()) {
            return absl::InvalidArgumentError("No password configured");
        }
        SshSession& ssh = *ctx.ssh;
        const std::string& user = ctx.server->user;

        KeyboardInteractiveContext kbd_ctx;
        kbd_ctx.password = &(*ctx.server->password);
        void** abstract = libssh2_session_abstract(ssh.raw());
        *abstract = &kbd_ctx;
        absl::Cleanup reset_abstract = [abstract] { *abstract = nullptr; };

        for (;;) {
            const int rc = libssh2_userauth_keyboard_interactive_ex(
                ssh.raw(), user.data(), static_cast<unsigned int>(user.size()),
                &KeyboardInteractiveCallback);
            if (rc == 0) {
                return absl::OkStatus();
            }
            if (rc == LIBSSH2_ERROR_EAGAIN) {
                absl::Status wait =
                    WaitBeforeDeadline(ssh, ctx.deadline, "Keyboard-interactive authentication");
                if (!wait.ok()) {
                    return wait;
                }
                continue;
            }
            return Libssh2SessionError(ssh.raw(), "Keyboard-interactive authentication failed");
        }
    }
};

}  // namespace

bool IsAuthMethodOffered(absl::string_view offered_methods, absl::string_view target) {
    if (offered_methods.empty()) {
        return true;
    }
    for (absl::string_view m : absl::StrSplit(offered_methods, ',', absl::SkipEmpty())) {
        if (m == target) {
            return true;
        }
    }
    return false;
}

void AuthChain::AddHandler(std::unique_ptr<AuthHandler> handler) {
    if (handler != nullptr) {
        handlers_.push_back(std::move(handler));
    }
}

absl::Status AuthChain::Execute(const AuthContext& ctx) const {
    const std::string target_desc =
        ctx.server != nullptr ? absl::StrCat(ctx.server->user, "@", ctx.server->host) : "server";
    absl::Status last_error =
        absl::UnauthenticatedError(absl::StrCat("Authentication failed for ", target_desc));

    for (const std::unique_ptr<AuthHandler>& handler : handlers_) {
        if (!handler->CanHandle(ctx)) {
            continue;
        }
        YSFTP_LOG_DEBUG << "Trying SSH auth handler: " << handler->name();
        absl::Status st = handler->Authenticate(ctx);
        if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
            return st;
        }
        YSFTP_LOG_DEBUG << "Auth handler '" << handler->name() << "' did not succeed: " << st;
        last_error = std::move(st);
    }
    return last_error;
}

AuthChain BuildDefaultAuthChain() {
    AuthChain chain;
    chain.AddHandler(std::make_unique<PublicKeyFileAuthHandler>());
    chain.AddHandler(std::make_unique<SshAgentAuthHandler>());
    chain.AddHandler(std::make_unique<DefaultKeyFilesAuthHandler>());
    chain.AddHandler(std::make_unique<PasswordAuthHandler>());
    chain.AddHandler(std::make_unique<KeyboardInteractiveAuthHandler>());
    return chain;
}

const AuthChain& DefaultAuthChain() {
    static const auto* const kChain = new AuthChain(BuildDefaultAuthChain());
    return *kChain;
}

}  // namespace ysftp
