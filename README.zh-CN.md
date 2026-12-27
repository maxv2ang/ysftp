# ysftp

[English](README.md) | 简体中文

基于 **C++17** 的命令行 SFTP 文件上传/下载工具，采用极简多服务器 YAML 配置，将全部运行期依赖静态链接进单一可执行文件，面向 **macOS** 与 **Linux（支持 `musl` 全静态分发）**。

## 核心特性

- **小白友好的极简多 Server YAML**：连接超时、512 KiB 滑动缓冲、`TCP_NODELAY`、SSH Keepalive、自动建目录与基础 POSIX 权限保留等工程参数全部内置为默认值，配置里只需写 `servers` 和 `tasks`。
- **一对多广播与路径占位符**：支持单机（`server: web1`）、多机列表（`servers: [web1, web2]`）与全量广播（`servers: all`）；下载路径支持 `{server}`、`{host}`、`{basename}` 占位符，多机拉取同名文件互不覆盖。
- **灵活认证与主机密钥校验**：支持 Ed25519 / RSA / ECDSA 私钥（可选口令）、`ssh-agent`、明文 `password`、环境变量 `password_env` 与 `keyboard-interactive` 自动回退，内置 OpenSSH `known_hosts` 校验（`accept_new` / `strict` / `skip`）。
- **现代加密与高吞吐**：非阻塞 POSIX Socket + `libssh2` + `LibreSSL`（完整开启 `ssh-ed25519`、`aes256-gcm@openssh.com`）+ `zlib` 压缩。
- **单文件静态构建**：macOS 仅依赖系统自带库，Linux 可通过 `musl` 编出零外部依赖的纯静态单文件（`make static`）。

## 快速上手

编写 YAML 配置文件（可参考 [configs/example.yaml](configs/example.yaml)）：

```yaml
servers:
  web1:
    host: 192.168.1.101
    user: deploy
    key: ~/.ssh/id_ed25519          # 也支持明文 password 或 password_env: WEB1_PASS

  web2:
    host: 192.168.1.102
    port: 2222                      # 可选，默认 22
    user: ops
    password_env: WEB2_PASSWORD

tasks:
  - name: upload-release
    servers: [web1, web2]           # 单台可写 server: web1，全部机器可写 servers: all
    action: upload                  # upload | download
    from: ./dist/app.tar.gz
    to: /opt/releases/              # 以 / 结尾自动沿用源文件名

  - name: fetch-log
    servers: all
    action: download
    from: /var/log/app.log
    to: ./logs/{server}/            # 自动展开为 ./logs/web1/app.log、./logs/web2/app.log
```

运行 `ysftp`：

```bash
# 预演传输计划（不建连、不读写文件）
./build/ysftp --config=configs/example.yaml --dry_run

# 执行全部任务
./build/ysftp --config=configs/example.yaml

# 按任务名或服务器筛选执行
./build/ysftp --config=configs/example.yaml --task=upload-release --server=web1

# 查看版本与内置依赖信息
./build/ysftp --show_version
```

### 退出码说明

| 退出码 | 含义 |
| :---: | :--- |
| `0` | 全部任务执行成功（或 `--dry_run` / `--show_version`） |
| `1` | 命令行参数错误或 YAML 配置校验失败 |
| `2` | 网络连接、主机密钥校验或身份认证失败 |
| `3` | 部分或全部文件传输失败 |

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
make format         # 使用 .clang-format（4 空格缩进）格式化 include/、src/ 和 tests/
make format-check   # 仅检查代码格式（适合 CI）
make static         # Linux musl 全静态单文件构建（输出 build-musl/ysftp）
make clean          # 清理构建产物
```

也可以直接调用 CMake：

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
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

本项目采用 [MIT + No Capture License (MITNC-1.1)](LICENSE) 许可协议（`LicenseRef-MITNC-1.1`）。`third_party/` 中的各第三方依赖仍遵循其各自的原始开源许可协议。
