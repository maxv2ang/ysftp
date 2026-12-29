# ysftp

[English](README.md) | 简体中文

基于 **C++17** 的命令行 SFTP 文件/目录上传与下载工具，采用极简多服务器 YAML 配置，将全部运行期依赖静态链接进单一可执行文件，面向 **macOS**、**Linux（支持 `musl` 全静态跨发行版分发）** 与 **Windows（MSVC `/MT` 静态单文件）**。

## 核心特性

- **小白友好的极简多 Server YAML**：连接超时、最高 4 MiB 自适应滑动缓冲、`TCP_NODELAY`、SSH Keepalive、自动建目录与 POSIX 权限/`mtime` 保留等工程参数全部内置为默认值，配置里只需写 `servers` 和 `tasks`。
- **自动识别单文件与目录递归同步**：自动判断源路径是文件还是目录，支持 glob `include`/`exclude` 过滤（`*`、`?`、`**`）、目录子树剪枝、空目录同步、远端 `mkdir -p` 缓存与软链环检测。
- **高吞吐与高可靠传输引擎**：非阻塞 POSIX Socket + 最高 4 MiB 自适应滑动窗口 I/O（`libssh2` + `LibreSSL` Ed25519/AES-GCM + `zlib`），支持 `.ysftp.part` 原子写、冲突策略（`overwrite` / `skip` / `resume` / `newer`）、流式 SHA-256 校验、TTY 实时进度条与 `Ctrl+C` 优雅退出。
- **多线程并发调度与指数退避重试**：受全局 `--concurrency` 和单服 `max_connections` 双重限流，Worker 复用 SSH/SFTP 会话；网络抖动/超时自动按 1s → 2s → 4s 指数退避重连重试，认证/权限/不存在等错误快速失败不空转。
- **多机广播与统一日志系统**：支持单机（`server: web1`）、列表（`servers: [web1, web2]`）与全量（`servers: all`）广播，支持 `{server}`、`{host}`、`{basename}` 占位符，以及 `--log_level` / `--log_file` 统一结构化日志。
- **单文件静态构建**：macOS 仅依赖系统自带库，Linux 可通过 Alpine `musl` Docker 一键编出纯静态 ELF 单文件（`make docker-musl`），Windows 通过 MSVC `/MT` 产出无第三方 DLL 依赖的独立 `.exe`。

## 快速上手

编写 YAML 配置文件（可参考 [configs/example.yaml](configs/example.yaml)）：

```yaml
servers:
  web1:
    host: 192.168.1.101
    user: deploy
    key: ~/.ssh/id_ed25519          # 也支持明文 password 或 password_env: WEB1_PASS
    max_connections: 4              # 可选，默认 4

  web2:
    host: 192.168.1.102
    port: 2222                      # 可选，默认 22
    user: ops
    password_env: WEB2_PASSWORD

tasks:
  - name: upload-release
    servers: [web1, web2]           # 单台可写 server: web1，全部机器可写 servers: all
    action: upload                  # upload | download
    from: ./dist/                   # 自动支持单文件或整个目录递归上传
    to: /opt/releases/
    on_exists: overwrite            # overwrite | skip | resume | newer
    exclude:
      - "*.log"
      - ".git/**"

  - name: fetch-log
    servers: all
    action: download
    from: /var/log/app.log
    to: ./logs/{server}/            # 自动展开为 ./logs/web1/app.log、./logs/web2/app.log
```

运行 `ysftp`：

```bash
# 预演传输计划（包含目录匹配文件清单，不建连、不读写文件）
./build/ysftp --config=configs/example.yaml --dry_run

# 4 并发执行全部任务并输出流式 SHA-256 校验值
./build/ysftp --config=configs/example.yaml --concurrency=4 --sha256

# 按任务名/服务器筛选，开启 debug 日志并落盘
./build/ysftp --config=configs/example.yaml --task=upload-release --server=web1 \
  --log_level=debug --log_file=./ysftp.log

# 查看帮助或版本与内置依赖信息
./build/ysftp --help
./build/ysftp --version
```

### 退出码说明

| 退出码 | 含义 |
| :---: | :--- |
| `0` | 全部任务执行成功（或 `--dry_run` / `--help` / `--version`） |
| `1` | 命令行参数错误或 YAML 配置校验失败 |
| `2` | 网络连接、主机密钥校验或身份认证失败 |
| `3` | 部分或全部文件传输失败 |
| `130` | 收到 `SIGINT` / `SIGTERM`（`Ctrl+C`）优雅中止 |

## 第三方依赖版本

所有运行期依赖源码均位于 `third_party/` 并以静态库方式编入单一可执行文件（目标机器无需安装额外动态库）：

| 依赖库 | 版本 | 目录 | 用途 |
| :--- | :--- | :--- | :--- |
| **libssh2** | `1.11.1` | `third_party/libssh2` | SSH / SFTP 协议核心（开启 Ed25519、AES-GCM、zlib 压缩） |
| **LibreSSL** | `4.4.1` | `third_party/libressl` | 加密后端（静态 `libcrypto.a`）与密码学原语 |
| **zlib** | `1.4` | `third_party/zlib` | SSH 传输压缩支持（静态 `libz.a`） |
| **yaml-cpp** | `0.9.0` | `third_party/yaml-cpp` | YAML 配置文件解析 |
| **Abseil C++** | `20260817.0` | `third_party/abseil-cpp` | 命令行解析、日志、`Status`/`StatusOr`、字符串、时间、`Cleanup`、容器 |

## 快速构建与测试

支持通过顶层 `Makefile` 一键操作（兼容 macOS 与 Linux）：

```bash
make build          # 仅编译发布二进制 build/ysftp（不依赖 GoogleTest）
make test-build     # 仅编译单元测试 build/ysftp_tests
make test           # 一条命令编译并运行全部单元测试
make e2e            # 使用 Docker OpenSSH 运行真实端到端集成测试
make format         # 使用 .clang-format（4 空格缩进）格式化 include/、src/ 和 tests/
make format-check   # 仅检查代码格式（适合 CI）
make static         # 本机 Linux/musl 静态构建（输出 build-musl/ysftp）
make docker-musl    # 通过 Alpine Docker 构建全静态 Linux/musl 单文件（输出 ./dist/ysftp）
make clean          # 清理构建与 dist 产物
```

### 跨发行版 Linux 全静态单文件构建（`musl`）

通过 [docker/Dockerfile.musl](docker/Dockerfile.musl) 可一键编译出零外部动态库依赖（`statically linked`）的 Linux 单文件二进制，可直接复制到 CentOS 7 / Ubuntu / Debian / Alpine 等任意发行版运行：

```bash
# 当前宿主机架构（导出至 ./dist/ysftp）
make docker-musl

# 或在 Apple Silicon macOS 上交叉构建 linux/amd64
docker buildx build --platform linux/amd64 -f docker/Dockerfile.musl \
  --output type=local,dest=./dist .
```

### Windows 静态单文件构建（MSVC `/MT`）

在 Visual Studio 2022 Developer PowerShell（含 Ninja）中执行：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYSFTP_STATIC_LINK=ON
cmake --build build --target ysftp
```

## 安装 GoogleTest（仅运行单元测试时需要）

仅编译 `ysftp` 二进制（`make build`）**不需要**安装 GoogleTest。如需本地运行 `make test`，可通过系统包管理安装：

```bash
# macOS (Homebrew)
brew install googletest

# Ubuntu / Debian
sudo apt install libgtest-dev

# Alpine Linux
apk add gtest-dev

# Fedora / RHEL
sudo dnf install gtest-devel
```

## License

本项目采用 [MIT + No Capture License (MITNC-1.1)](LICENSE) 许可协议（`LicenseRef-MITNC-1.1`）。静态链接进 `ysftp` 的各第三方开源库仍遵循其各自的原始开源许可协议，完整版权声明与许可证原文见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
