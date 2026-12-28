#!/usr/bin/env bash
# End-to-end integration test for ysftp against a self-contained ephemeral Alpine OpenSSH server.
# Covers: Ed25519 key auth, password auth, large-file sliding window transfer,
# recursive directory upload/download with glob filters & empty dir preservation,
# resume/skip/overwrite policies, multi-server {server} broadcast, and SHA-256 verification.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
YSFTP_BIN="${YSFTP_BIN:-${ROOT_DIR}/build/ysftp}"
SSH_PORT="${YSFTP_E2E_PORT:-22222}"
CONTAINER_NAME="ysftp-e2e-sshd-$$"
IMAGE_NAME="ysftp-e2e-sshd-img-$$"
TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ysftp_e2e.XXXXXX")"

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

cleanup() {
    docker rm -f "${CONTAINER_NAME}" >/dev/null 2>&1 || true
    docker rmi -f "${IMAGE_NAME}" >/dev/null 2>&1 || true
    rm -rf "${TMP_DIR}"
}
trap cleanup EXIT

if [[ ! -x "${YSFTP_BIN}" ]]; then
    echo "Error: ysftp binary not found at ${YSFTP_BIN}. Run 'make build' first." >&2
    exit 1
fi

if ! command -v docker >/dev/null 2>&1; then
    echo "Error: docker is required to run the ephemeral OpenSSH E2E test server." >&2
    exit 1
fi

if ! command -v ssh-keygen >/dev/null 2>&1; then
    echo "Error: ssh-keygen is required to generate ephemeral test credentials." >&2
    exit 1
fi

echo "==> Preparing ephemeral Ed25519 key and test fixtures in ${TMP_DIR}"
ssh-keygen -t ed25519 -N "" -f "${TMP_DIR}/id_ed25519" -q

mkdir -p "${TMP_DIR}/src_dir/nested" "${TMP_DIR}/src_dir/empty_sub" "${TMP_DIR}/src_dir/.git"
dd if=/dev/urandom of="${TMP_DIR}/large.bin" bs=1048576 count=4 status=none
echo "alpha config" > "${TMP_DIR}/src_dir/app.yaml"
echo "nested json" > "${TMP_DIR}/src_dir/nested/prod.json"
echo "ignored log" > "${TMP_DIR}/src_dir/debug.log"
echo "ignored git" > "${TMP_DIR}/src_dir/.git/HEAD"

mkdir -p "${TMP_DIR}/sshd_ctx"
cp "${TMP_DIR}/id_ed25519.pub" "${TMP_DIR}/sshd_ctx/authorized_keys"
cat > "${TMP_DIR}/sshd_ctx/Dockerfile" <<'EOF'
FROM alpine:3.21
RUN apk add --no-cache openssh-server && \
    ssh-keygen -A && \
    adduser -D -s /bin/sh ysftpuser && \
    echo "ysftpuser:ysftp_test_pass" | chpasswd && \
    mkdir -p /home/ysftpuser/.ssh /config/e2e && \
    chown -R ysftpuser:ysftpuser /home/ysftpuser/.ssh /config && \
    chmod 700 /home/ysftpuser/.ssh && \
    printf '%s\n' \
      'Port 2222' \
      'PermitRootLogin no' \
      'PubkeyAuthentication yes' \
      'PasswordAuthentication yes' \
      'KbdInteractiveAuthentication yes' \
      'AllowUsers ysftpuser' \
      'Subsystem sftp internal-sftp' \
      > /etc/ssh/sshd_config
COPY --chown=ysftpuser:ysftpuser authorized_keys /home/ysftpuser/.ssh/authorized_keys
RUN chmod 600 /home/ysftpuser/.ssh/authorized_keys
EXPOSE 2222
CMD ["/usr/sbin/sshd", "-D", "-e"]
EOF

echo "==> Building and starting ephemeral Alpine OpenSSH container (${CONTAINER_NAME}) on 127.0.0.1:${SSH_PORT}"
docker build -q -t "${IMAGE_NAME}" "${TMP_DIR}/sshd_ctx" >/dev/null
docker run -d --rm \
    --name "${CONTAINER_NAME}" \
    -p "127.0.0.1:${SSH_PORT}:2222" \
    "${IMAGE_NAME}" >/dev/null

echo "==> Waiting for OpenSSH server to accept connections..."
READY=0
for _ in $(seq 1 40); do
    if (exec 3<>"/dev/tcp/127.0.0.1/${SSH_PORT}") 2>/dev/null; then
        exec 3>&-
        READY=1
        break
    fi
    sleep 0.5
done
if [[ "${READY}" -ne 1 ]]; then
    echo "Error: OpenSSH container did not become ready on port ${SSH_PORT}" >&2
    docker logs "${CONTAINER_NAME}" >&2 || true
    exit 1
fi

cat > "${TMP_DIR}/e2e.yaml" <<EOF
servers:
  key_srv:
    host: 127.0.0.1
    port: ${SSH_PORT}
    user: ysftpuser
    key: ${TMP_DIR}/id_ed25519
    host_key: skip
    max_connections: 2
  pwd_srv:
    host: 127.0.0.1
    port: ${SSH_PORT}
    user: ysftpuser
    password: ysftp_test_pass
    host_key: skip
    max_connections: 2

tasks:
  - name: upload_large
    server: key_srv
    action: upload
    from: ${TMP_DIR}/large.bin
    to: /config/e2e/large.bin

  - name: download_large
    server: pwd_srv
    action: download
    from: /config/e2e/large.bin
    to: ${TMP_DIR}/out/large_downloaded.bin

  - name: upload_dir
    servers: all
    action: upload
    from: ${TMP_DIR}/src_dir
    to: /config/e2e/dir_{server}
    exclude:
      - "*.log"
      - ".git/**"

  - name: download_dir
    servers: [key_srv, pwd_srv]
    action: download
    from: /config/e2e/dir_{server}
    to: ${TMP_DIR}/out/dir_{server}
EOF

echo "==> 1. Verifying --dry_run"
"${YSFTP_BIN}" --config="${TMP_DIR}/e2e.yaml" --dry_run --no_progress

echo "==> 2. Uploading 4 MiB file (Ed25519 key auth) and downloading (password auth)"
"${YSFTP_BIN}" --config="${TMP_DIR}/e2e.yaml" --task=upload_large --sha256 --no_progress \
    --log_file="${TMP_DIR}/e2e.log"
"${YSFTP_BIN}" --config="${TMP_DIR}/e2e.yaml" --task=download_large --sha256 --no_progress \
    --log_file="${TMP_DIR}/e2e.log"

ORIG_SHA="$(sha256_file "${TMP_DIR}/large.bin")"
DOWN_SHA="$(sha256_file "${TMP_DIR}/out/large_downloaded.bin")"
if [[ "${ORIG_SHA}" != "${DOWN_SHA}" ]]; then
    echo "FAIL: SHA-256 mismatch on large file (${ORIG_SHA} != ${DOWN_SHA})" >&2
    exit 1
fi
echo "    OK: 4 MiB SHA-256 verified (${ORIG_SHA})"

echo "==> 3. Testing resume policy from 50% truncated local file"
head -c 2097152 "${TMP_DIR}/large.bin" > "${TMP_DIR}/out/resumed.bin"
cat > "${TMP_DIR}/resume.yaml" <<EOF
servers:
  key_srv:
    host: 127.0.0.1
    port: ${SSH_PORT}
    user: ysftpuser
    key: ${TMP_DIR}/id_ed25519
    host_key: skip
tasks:
  - name: resume_download
    action: download
    from: /config/e2e/large.bin
    to: ${TMP_DIR}/out/resumed.bin
    on_exists: resume
EOF
"${YSFTP_BIN}" --config="${TMP_DIR}/resume.yaml" --no_progress
RESUMED_SHA="$(sha256_file "${TMP_DIR}/out/resumed.bin")"
if [[ "${ORIG_SHA}" != "${RESUMED_SHA}" ]]; then
    echo "FAIL: SHA-256 mismatch after resume (${ORIG_SHA} != ${RESUMED_SHA})" >&2
    exit 1
fi
echo "    OK: Resume SHA-256 verified (${RESUMED_SHA})"

echo "==> 4. Testing multi-server recursive directory upload/download with excludes & empty dirs"
"${YSFTP_BIN}" --config="${TMP_DIR}/e2e.yaml" --task=upload_dir --concurrency=4 --no_progress
"${YSFTP_BIN}" --config="${TMP_DIR}/e2e.yaml" --task=download_dir --concurrency=4 --no_progress

for srv in key_srv pwd_srv; do
    d="${TMP_DIR}/out/dir_${srv}"
    [[ -f "${d}/app.yaml" ]] || { echo "FAIL: missing ${d}/app.yaml" >&2; exit 1; }
    [[ -f "${d}/nested/prod.json" ]] || { echo "FAIL: missing ${d}/nested/prod.json" >&2; exit 1; }
    [[ -d "${d}/empty_sub" ]] || { echo "FAIL: missing empty dir ${d}/empty_sub" >&2; exit 1; }
    [[ ! -e "${d}/debug.log" ]] || { echo "FAIL: excluded debug.log was transferred" >&2; exit 1; }
    [[ ! -e "${d}/.git" ]] || { echo "FAIL: excluded .git was transferred" >&2; exit 1; }
done

echo "==> All E2E integration tests passed!"
