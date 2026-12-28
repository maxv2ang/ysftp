# Security Policy

## Supported Versions

Security fixes are applied to the `main` branch and included in the next release tag.

| Version | Supported |
| ------- | --------- |
| `main` / latest release | Yes |
| Older releases | No |

## Reporting a Vulnerability

**Please do not report security vulnerabilities through public GitHub issues.**

If you discover a security vulnerability in `ysftp` (for example: host key verification bypass, path traversal during recursive SFTP transfers, credential leakage in logs, or memory safety issues), please report it privately via **GitHub Security Advisories**:

- https://github.com/maxv2ang/ysftp/security/advisories/new

Please include as much of the following as possible:

- A clear description of the vulnerability and its potential impact
- Affected version (`ysftp --show_version` or commit SHA) and platform
- Minimal reproduction steps or proof-of-concept configuration
- Any suggested fix or mitigation (optional)

## Handling Credentials Safely

When opening bug reports or sharing debug logs:

- Never paste real SSH private keys, passphrases, or plaintext passwords in public issues or pull requests.
- Use environment variable references (`${VAR}`) in YAML files rather than committing secrets to version control.
- Note that `ysftp` automatically redacts passwords and passphrases from debug configuration summaries, but always inspect logs before posting publicly.
