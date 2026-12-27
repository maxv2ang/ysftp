# ysftp

基于 **C++17** 的命令行 SFTP 批量上传/下载工具，支持极简 YAML 多服务器配置、单文件静态分发（macOS 与 Linux `musl`）。

## 第三方依赖版本

所有运行期依赖源码均位于 `third_party/` 并以静态库方式编入单一可执行文件（无需在目标机器安装额外动态库）：

| 依赖库 | 版本 | 目录 | 用途 |
| :--- | :--- | :--- | :--- |
| **libssh2** | `1.11.1` | `third_party/libssh2` | SSH / SFTP 协议核心（开启 Ed25519、AES-GCM、zlib 压缩） |
| **LibreSSL** | `4.4.1` | `third_party/libressl` | 加密后端（静态 `libcrypto.a`）与 SHA-256 校验 |
| **zlib** | `1.4` | `third_party/zlib` | SSH 传输压缩支持（静态 `libz.a`） |
| **yaml-cpp** | `0.9.0` | `third_party/yaml-cpp` | YAML 配置文件解析 |
| **Abseil C++** | `20260817.0` | `third_party/abseil-cpp` | 命令行解析、日志、Status 错误模型、字符串、时间、RAII Cleanup、同步原语 |

## 快速构建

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
./build/ysftp --show_version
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
