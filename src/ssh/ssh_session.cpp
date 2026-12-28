#include "ysftp/ssh/ssh_session.h"

#include <sys/stat.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>

#include "absl/cleanup/cleanup.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "ysftp/ssh/libssh2_error.h"
#include "ysftp/util/logger.h"
#include "ysftp/util/path_util.h"

namespace ysftp {

namespace {

std::once_flag g_libssh2_init_once;
int g_libssh2_init_rc = 0;

absl::Status EnsureLibssh2Initialized() {
    std::call_once(g_libssh2_init_once, [] { g_libssh2_init_rc = libssh2_init(0); });
    if (g_libssh2_init_rc != 0) {
        return absl::InternalError(
            absl::StrCat("libssh2_init() failed with code ", g_libssh2_init_rc));
    }
    return absl::OkStatus();
}

bool MethodOffered(absl::string_view methods, absl::string_view target) {
    if (methods.empty()) {
        return true;
    }
    for (absl::string_view m : absl::StrSplit(methods, ',', absl::SkipEmpty())) {
        if (m == target) {
            return true;
        }
    }
    return false;
}

std::string FormatSha256Fingerprint(LIBSSH2_SESSION* session) {
    const char* raw_hash = libssh2_hostkey_hash(session, LIBSSH2_HOSTKEY_HASH_SHA256);
    if (raw_hash == nullptr) {
        return "<unavailable>";
    }
    std::string b64 = absl::Base64Escape(absl::string_view(raw_hash, 32));
    while (!b64.empty() && b64.back() == '=') {
        b64.pop_back();
    }
    return absl::StrCat("SHA256:", b64);
}

int MapHostKeyTypeMask(int key_type) {
    switch (key_type) {
        case LIBSSH2_HOSTKEY_TYPE_RSA:
            return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
        case LIBSSH2_HOSTKEY_TYPE_DSS:
            return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
        case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
            return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
        case LIBSSH2_HOSTKEY_TYPE_ED25519:
            return LIBSSH2_KNOWNHOST_KEY_ED25519;
        default:
            return 0;
    }
}

absl::Status VerifyHostKey(SshSession& ssh, const ServerConfig& server) {
    const std::string fingerprint = FormatSha256Fingerprint(ssh.raw());
    if (server.host_key_policy == HostKeyPolicy::kSkip) {
        YSFTP_LOG_WARN << "Skipping host key verification for " << server.host << ":" << server.port
                       << " (" << fingerprint << ")";
        return absl::OkStatus();
    }

    std::size_t key_len = 0;
    int key_type = LIBSSH2_HOSTKEY_TYPE_UNKNOWN;
    const char* key = libssh2_session_hostkey(ssh.raw(), &key_len, &key_type);
    if (key == nullptr || key_len == 0) {
        return absl::InternalError(
            absl::StrCat("Failed to retrieve server host key for ", server.host, ":", server.port));
    }

    const int kh_key_mask = MapHostKeyTypeMask(key_type);
    if (kh_key_mask == 0) {
        return absl::UnimplementedError(absl::StrCat("Unsupported host key type (", key_type,
                                                     ") for ", server.host, ":", server.port));
    }

    LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(ssh.raw());
    if (nh == nullptr) {
        return absl::InternalError("libssh2_knownhost_init() failed");
    }
    absl::Cleanup free_nh = [nh] { libssh2_knownhost_free(nh); };

    std::error_code ec;
    const bool kh_exists =
        !server.known_hosts_file.empty() && std::filesystem::exists(server.known_hosts_file, ec);
    if (kh_exists) {
        const int read_rc = libssh2_knownhost_readfile(nh, server.known_hosts_file.c_str(),
                                                       LIBSSH2_KNOWNHOST_FILE_OPENSSH);
        if (read_rc < 0) {
            return absl::PermissionDeniedError(absl::StrCat("Failed to read known_hosts file '",
                                                            server.known_hosts_file,
                                                            "' (err=", read_rc, ")"));
        }
    }

    struct libssh2_knownhost* matched = nullptr;
    const int check = libssh2_knownhost_checkp(
        nh, server.host.c_str(), server.port, key, key_len,
        LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | kh_key_mask, &matched);

    switch (check) {
        case LIBSSH2_KNOWNHOST_CHECK_MATCH:
            YSFTP_LOG_DEBUG << "Host key verified for " << server.host << ":" << server.port << " ("
                            << fingerprint << ")";
            return absl::OkStatus();

        case LIBSSH2_KNOWNHOST_CHECK_MISMATCH:
            return absl::PermissionDeniedError(absl::StrCat(
                "HOST KEY MISMATCH for ", server.host, ":", server.port, " (got ", fingerprint,
                "). Possible MITM attack; inspect ", server.known_hosts_file));

        case LIBSSH2_KNOWNHOST_CHECK_NOTFOUND: {
            if (server.host_key_policy == HostKeyPolicy::kStrict) {
                return absl::PermissionDeniedError(absl::StrCat(
                    "Unknown host key for ", server.host, ":", server.port, " (", fingerprint,
                    ") under host_key=strict policy; add it to ", server.known_hosts_file));
            }
            // HostKeyPolicy::kAcceptNew (TOFU): trust on first use and persist to known_hosts.
            const std::string host_entry = (server.port == defaults::kPort)
                                               ? server.host
                                               : absl::StrCat("[", server.host, "]:", server.port);
            const int add_rc = libssh2_knownhost_addc(
                nh, host_entry.c_str(), /*salt=*/nullptr, key, key_len, /*comment=*/nullptr, 0,
                LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | kh_key_mask, nullptr);
            if (add_rc != 0) {
                return absl::InternalError(
                    absl::StrCat("Failed to record new host key for ", host_entry));
            }
            if (!server.known_hosts_file.empty()) {
                const std::filesystem::path kh_path(server.known_hosts_file);
                const std::filesystem::path parent = kh_path.parent_path();
                if (!parent.empty()) {
                    std::filesystem::create_directories(parent, ec);
                    if (!ec) {
                        (void)::chmod(parent.c_str(), 0700);
                    }
                }
                const int write_rc = libssh2_knownhost_writefile(
                    nh, server.known_hosts_file.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);
                if (write_rc != 0) {
                    YSFTP_LOG_WARN << "Accepted new host key for " << host_entry << " ("
                                   << fingerprint << ") but failed to persist to "
                                   << server.known_hosts_file;
                } else {
                    (void)::chmod(server.known_hosts_file.c_str(), 0600);
                    YSFTP_LOG_INFO << "Accepted and saved new host key for " << host_entry << " ("
                                   << fingerprint << ")";
                }
            }
            return absl::OkStatus();
        }

        default:
            return absl::InternalError(
                absl::StrCat("Host key verification failed for ", server.host, ":", server.port));
    }
}

absl::Status WaitBeforeDeadline(SshSession& ssh, absl::Time deadline, absl::string_view phase) {
    const absl::Duration rem = deadline - absl::Now();
    if (rem <= absl::ZeroDuration()) {
        return absl::DeadlineExceededError(absl::StrCat(phase, " timed out"));
    }
    return ssh.WaitSocket(rem);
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
    const std::string pub_candidate = absl::StrCat(priv_key, ".pub");
    std::error_code ec;
    const bool has_pub = std::filesystem::exists(pub_candidate, ec) && !ec;
    const char* pub_path = has_pub ? pub_candidate.c_str() : nullptr;

    for (;;) {
        const int rc = libssh2_userauth_publickey_fromfile_ex(
            ssh.raw(), user.data(), static_cast<unsigned int>(user.size()), pub_path,
            priv_key.c_str(), passphrase);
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

absl::Status TryDefaultKeyFilesAuth(SshSession& ssh, const ServerConfig& server,
                                    absl::Time deadline) {
    constexpr absl::string_view kDefaultKeys[] = {
        "~/.ssh/id_ed25519",
        "~/.ssh/id_ecdsa",
        "~/.ssh/id_rsa",
    };
    absl::Status last_error = absl::UnauthenticatedError("No default SSH key accepted by server");
    for (absl::string_view key_tpl : kDefaultKeys) {
        const std::string key_path = ExpandLocalTilde(key_tpl);
        std::error_code ec;
        if (!std::filesystem::exists(key_path, ec) || ec) {
            continue;
        }
        absl::Status st =
            TryPublicKeyFileAuth(ssh, server.user, key_path, /*passphrase=*/nullptr, deadline);
        if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
            return st;
        }
        last_error = st;
    }
    return last_error;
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

absl::Status TryAgentAuth(SshSession& ssh, const ServerConfig& server, absl::Time deadline) {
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
            absl::Status wait = WaitLocalAgentRetry(ssh, deadline, "SSH agent connect");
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
            absl::Status wait = WaitLocalAgentRetry(ssh, deadline, "SSH agent list identities");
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
                absl::Status wait = WaitBeforeDeadline(ssh, deadline, "SSH agent authentication");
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

absl::Status TryPasswordAuth(SshSession& ssh, absl::string_view user, const std::string& password,
                             absl::Time deadline) {
    for (;;) {
        const int rc = libssh2_userauth_password_ex(
            ssh.raw(), user.data(), static_cast<unsigned int>(user.size()), password.data(),
            static_cast<unsigned int>(password.size()), nullptr);
        if (rc == 0) {
            return absl::OkStatus();
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, deadline, "Password authentication");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(ssh.raw(), "Password authentication failed");
    }
}

absl::Status TryKeyboardInteractiveAuth(SshSession& ssh, absl::string_view user,
                                        const std::string& password, absl::Time deadline) {
    KeyboardInteractiveContext ctx;
    ctx.password = &password;
    void** abstract = libssh2_session_abstract(ssh.raw());
    *abstract = &ctx;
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
                WaitBeforeDeadline(ssh, deadline, "Keyboard-interactive authentication");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(ssh.raw(), "Keyboard-interactive authentication failed");
    }
}

absl::Status Authenticate(SshSession& ssh, const ServerConfig& server, absl::Time deadline) {
    std::string offered_methods;
    for (;;) {
        const char* list = libssh2_userauth_list(ssh.raw(), server.user.data(),
                                                 static_cast<unsigned int>(server.user.size()));
        if (list != nullptr) {
            offered_methods = list;
            break;
        }
        if (libssh2_userauth_authenticated(ssh.raw()) != 0) {
            return absl::OkStatus();
        }
        if (libssh2_session_last_errno(ssh.raw()) == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, deadline, "SSH authentication negotiation");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        break;
    }

    YSFTP_LOG_DEBUG << "Server " << server.name << " offered auth methods: " << offered_methods;

    absl::Status last_error = absl::UnauthenticatedError(
        absl::StrCat("Authentication failed for ", server.user, "@", server.host));

    if (server.private_key.has_value() && MethodOffered(offered_methods, "publickey")) {
        const char* passphrase =
            server.passphrase.has_value() ? server.passphrase->c_str() : nullptr;
        absl::Status st =
            TryPublicKeyFileAuth(ssh, server.user, *server.private_key, passphrase, deadline);
        if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
            return st;
        }
        last_error = std::move(st);
    }

    if (!server.private_key.has_value() && !server.password.has_value() &&
        MethodOffered(offered_methods, "publickey")) {
        absl::Status agent_st = TryAgentAuth(ssh, server, deadline);
        if (agent_st.ok() || absl::IsCancelled(agent_st) || absl::IsDeadlineExceeded(agent_st)) {
            return agent_st;
        }
        absl::Status default_key_st = TryDefaultKeyFilesAuth(ssh, server, deadline);
        if (default_key_st.ok() || absl::IsCancelled(default_key_st) ||
            absl::IsDeadlineExceeded(default_key_st)) {
            return default_key_st;
        }
        last_error = std::move(default_key_st);
    }

    if (server.password.has_value()) {
        if (MethodOffered(offered_methods, "password")) {
            absl::Status st = TryPasswordAuth(ssh, server.user, *server.password, deadline);
            if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
                return st;
            }
            last_error = std::move(st);
        }
        if (MethodOffered(offered_methods, "keyboard-interactive")) {
            absl::Status st =
                TryKeyboardInteractiveAuth(ssh, server.user, *server.password, deadline);
            if (st.ok() || absl::IsCancelled(st) || absl::IsDeadlineExceeded(st)) {
                return st;
            }
            last_error = std::move(st);
        }
    }

    return last_error;
}

}  // namespace

SshSession::SshSession(TcpSocket socket, LIBSSH2_SESSION* session, absl::Duration io_timeout,
                       const absl::Notification* cancel)
    : socket_(std::move(socket)), session_(session), io_timeout_(io_timeout), cancel_(cancel) {}

SshSession::~SshSession() {
    Close();
}

SshSession::SshSession(SshSession&& other) noexcept
    : socket_(std::move(other.socket_)),
      session_(other.session_),
      io_timeout_(other.io_timeout_),
      cancel_(other.cancel_) {
    other.session_ = nullptr;
    other.cancel_ = nullptr;
}

SshSession& SshSession::operator=(SshSession&& other) noexcept {
    if (this != &other) {
        Close();
        socket_ = std::move(other.socket_);
        session_ = other.session_;
        io_timeout_ = other.io_timeout_;
        cancel_ = other.cancel_;
        other.session_ = nullptr;
        other.cancel_ = nullptr;
    }
    return *this;
}

void SshSession::Close() {
    if (session_ != nullptr) {
        const absl::Time deadline = absl::Now() + absl::Seconds(2);
        while (libssh2_session_disconnect(session_, "Normal Shutdown") == LIBSSH2_ERROR_EAGAIN) {
            if (absl::Now() >= deadline || !socket_.is_open()) {
                break;
            }
            if (!WaitSocket(absl::Milliseconds(200)).ok()) {
                break;
            }
        }
        libssh2_session_free(session_);
        session_ = nullptr;
    }
    socket_.Close();
}

absl::Status SshSession::WaitSocket(absl::Duration timeout) const {
    if (session_ == nullptr || !socket_.is_open()) {
        return absl::FailedPreconditionError("SSH session is not connected");
    }
    const int dir = libssh2_session_block_directions(session_);
    const bool want_read = (dir & LIBSSH2_SESSION_BLOCK_INBOUND) != 0;
    const bool want_write = (dir & LIBSSH2_SESSION_BLOCK_OUTBOUND) != 0;
    IoWaitEvents events = IoWaitEvents::kRead;
    if (want_read && want_write) {
        events = IoWaitEvents::kReadWrite;
    } else if (want_write) {
        events = IoWaitEvents::kWrite;
    }
    return TcpSocket::WaitReady(socket_.fd(), events, timeout, cancel_);
}

void SshSession::MaybeSendKeepalive() const {
    if (session_ == nullptr) {
        return;
    }
    int seconds_to_next = 0;
    (void)libssh2_keepalive_send(session_, &seconds_to_next);
}

absl::StatusOr<SshSession> SshSession::Connect(const ServerConfig& server,
                                               const absl::Notification* cancel) {
    absl::Status init_status = EnsureLibssh2Initialized();
    if (!init_status.ok()) {
        return init_status;
    }

    const absl::Time connect_deadline = absl::Now() + server.connect_timeout;

    SocketOptions sock_opts;
    sock_opts.connect_timeout = server.connect_timeout;
    sock_opts.tcp_nodelay = server.tcp_nodelay;
    sock_opts.keepalive = true;

    auto sock = TcpSocket::Connect(server.host, server.port, sock_opts, cancel);
    if (!sock.ok()) {
        return sock.status();
    }

    LIBSSH2_SESSION* raw_session = libssh2_session_init();
    if (raw_session == nullptr) {
        return absl::InternalError("libssh2_session_init() failed");
    }

    libssh2_session_set_blocking(raw_session, 0);
    (void)libssh2_session_flag(raw_session, LIBSSH2_FLAG_SIGPIPE, 1);
    (void)libssh2_session_flag(raw_session, LIBSSH2_FLAG_COMPRESS, server.compression ? 1 : 0);
    if (server.keepalive_interval_sec > 0) {
        libssh2_keepalive_config(raw_session, /*want_reply=*/1,
                                 static_cast<unsigned int>(server.keepalive_interval_sec));
    }

    SshSession ssh(std::move(*sock), raw_session, server.io_timeout, cancel);

    for (;;) {
        const int rc = libssh2_session_handshake(ssh.raw(), ssh.socket_fd());
        if (rc == 0) {
            break;
        }
        if (rc == LIBSSH2_ERROR_EAGAIN) {
            absl::Status wait = WaitBeforeDeadline(ssh, connect_deadline, "SSH handshake");
            if (!wait.ok()) {
                return wait;
            }
            continue;
        }
        return Libssh2SessionError(
            ssh.raw(), absl::StrCat("SSH handshake failed for ", server.host, ":", server.port));
    }

    absl::Status hostkey_status = VerifyHostKey(ssh, server);
    if (!hostkey_status.ok()) {
        return hostkey_status;
    }

    absl::Status auth_status = Authenticate(ssh, server, connect_deadline);
    if (!auth_status.ok()) {
        return auth_status;
    }

    return ssh;
}

}  // namespace ysftp
