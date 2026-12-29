# winvdisks

[English](README.md) | 简体中文

Windows ARM64 虚拟磁盘驱动套件：直接从物理磁盘上的文件系统（包括 Windows 未挂载的 Linux/Android `ext4`、`f2fs` 分区）打开磁盘镜像（`raw`、`vhd`、`vhdx`、`qcow2`），将其作为标准磁盘提供给 Windows，并支持直接作为 Windows 启动盘与系统盘。

## 核心特性

- **多格式虚拟磁盘**：完整读写 `raw`、`vhd`、`vhdx`、`qcow2`（固定、动态及差分盘链），支持断电安全元数据更新、`TRIM`/`UNMAP` 透传、在线自动压缩回收空间（`vhdx`/`vhd`/`qcow2`）以及 VHDX 提前预分配扩展。
- **多文件系统支持**：
  - **Windows 已挂载卷**：通过标准文件 I/O（`ZwReadFile`/`ZwWriteFile`）读写并自动扩容。
  - **物理分区直读直写**（按 GPT 分区 GUID 定位未挂载分区）：支持 `FAT16`/`FAT32`、`ext2`/`ext3`/`ext4`、`F2FS` 和 `NTFS`。
  - **完整 `ext4` / `F2FS` 写入器**：支持在未挂载的 `ext4` / `F2FS` 分区（含启用 metadata 加密的 Android `userdata`）上新建、扩容、填洞、截短、删除镜像，并在可写挂载前自动重放未卸载日志/检查点。
- **两种运行模式**：
  1. **叠加模式**：`winvdisks.sys` 叠加在系统现有磁盘之上（普通电脑、虚拟机或未加密分区）。
  2. **接管控制器模式**（高通 ARM64 UFS 设备）：配合 `wvdufs.sys`（UFS Storport miniport，支持通过引导程序交接的 wrapped key 启用 ICE 硬件内联加解密）与 `wvdhide.sys`（磁盘过滤驱动，向 Windows 隐藏原始解密 `userdata` 盘，避免误触格式化，同时保留给 `winvdisks.sys` 使用）。
- **系统启动盘支持**：支持从 `ext4`/`f2fs` 分区上的镜像直接启动 Windows，可通过注册表（`wvdctl boot`）配置，也可在启动时由引导程序通过易失 UEFI 运行时变量 `AuxBootImage` 动态指定。

## 目录结构与模块

| 路径 | 说明 |
|---|---|
| `core/` | 平台无关的镜像格式（`raw`/`vhd`/`vhdx`/`qcow2`）、文件系统读取、GPT 解析与在线压缩核心 |
| `fs/` | 完整 `ext4`（`fs/e4/`）与 `f2fs`（`fs/f2/`）写入器、内核态适配层（`fs/shim/`、`fs/km/`）及 Linux 交叉编译脚本（`fs/mkkm.sh`） |
| `drivers/winvdisks/` | 虚拟磁盘总线驱动（`winvdisks.sys`） |
| `drivers/wvdufs/` | 高通 UFS Storport miniport（`wvdufs.sys`），基于 `external/winufs`，新增 `userdata` 写入、MSVC ARM64 SMC 与默认关闭的 RPMB 支持 |
| `drivers/wvdhide/` | 磁盘过滤驱动（`wvdhide.sys`），对 Windows 隐藏解密后的 Android `userdata` 磁盘 |
| `tools/wvdctl/` | 命令行管理工具（`wvdctl.exe`）：驱动安装、挂载/卸载、新建/删除镜像、列表查询与启动盘配置 |
| `include/` | 驱动与工具共用的 IOCTL、版本号、GPT 与驱动间接口头文件 |
| `tests/host/` | Linux（ASan/UBSan）与 Windows 主机测试套件，与 `qemu-img` 及各文件系统原生 `fsck` 交叉校验 |
| `tests/device/` | 虚拟机与 WinPE/Windows 启动、隐藏磁盘及压力测试脚本 |
| `external/` | 参与编译的第三方依赖：内嵌 `winufs`（MIT）与子模块 `zlib`、`zstd` |
| `build.ps1` | Windows Visual Studio / WDK 编译脚本（驱动、`wvdctl` 与主机测试） |
| `release.sh` | 发布归档打包脚本（源码包、许可文本、SHA-256 校验与签名核对） |

## 快速上手（`wvdctl`）

在 Windows ARM64 上安装驱动前，需先完成驱动签名（或在测试模式下使用测试签名）。

```cmd
wvdctl install winvdisks.inf
wvdctl attach -w C:\path\to\disk.vhdx
wvdctl attach -p {分区 GUID} "/auxos/disks/Windows.vhdx"
wvdctl attach -w -p {分区 GUID} "/auxos/disks/Windows.vhdx"
wvdctl create -p {分区 GUID} "/auxos/disks/data.vhdx" 32G
wvdctl list
wvdctl detach 1
```

- 不加 `-w` 默认为只读挂载。
- `wvdctl detach` 会先请求 Windows 安全卸载卷（`CM_Query_And_Remove_SubTree`），若仍有文件占用会拒绝卸载；仅在必要时使用 `wvdctl detach -f` 强制移除。
- `wvdctl boot` 用于配置启动时挂载的虚拟盘（写入 `Parameters\Boot\Disk`）。
- `wvdctl install` 不会自动安装 `wvdhide.sys`；在控制器接管模式下需将 `winvdisks.sys`、`wvdufs.sys`、`wvdhide.sys` 一起离线集成到系统镜像中。

## 从源码编译

### 环境要求

- **Linux 主机**（编译 ARM64 `ext4`/`f2fs` 写入器目标文件）：`clang` 21 与 `llvm-nm`（目标 `aarch64-pc-windows-msvc`）。
  > 说明：`fs/e4/` 和 `fs/f2/` 使用了 MSVC 不支持的 GNU C23（`-std=gnu2x`）扩展语法，因此需要先在 Linux 上通过 `clang` 交叉编译为 MSVC 兼容的 ARM64 `.obj`，再在 Windows 上链接。当前 Clang 23 在该目标下不接受 `-mno-ms-bitfields`，请使用 Clang 21。
- **Windows 主机**（编译驱动与工具）：Visual Studio（含 ARM64 C++ 工具链）与 Windows Driver Kit（WDK 10）。

### 1. 克隆仓库与子模块

```sh
git clone --recursive https://github.com/AuxiliaryOS/winvdisks.git
cd winvdisks
```

### 2. 编译 ARM64 `ext4`/`f2fs` 写入器（Linux）

```sh
bash fs/mkkm.sh fs/arm64
bash fs/mkkm.sh -c
```

`fs/mkkm.sh` 会将 `ext4`/`f2fs` 写入器编译到 `fs/arm64/*.obj`，并生成记录全部输入源文件与输出目标文件 SHA-256 的 `fs/arm64/manifest.txt`。Windows 侧 `build.ps1 winvdisks` 在链接前会严格校验 `fs/arm64/manifest.txt`，与当前源码不一致时会拒绝链接。

### 3. 编译 Windows 驱动与工具（Windows）

将完整源码树连同上一步生成的 `fs/arm64/` 目录复制到 Windows 编译机，执行：

```powershell
# 一次性编译全部三个驱动与 wvdctl.exe（会校验三个 INF 与 wvd_version.h 版本号一致）
.\build.ps1 package -Out ..\out

# 或按目标单独编译：
.\build.ps1 winvdisks -Out ..\out   # winvdisks.sys、winvdisks.inf、wvdctl.exe 及测试工具
.\build.ps1 wvdufs    -Out ..\out   # wvdufs.sys、wvdufs.inf
.\build.ps1 wvdhide   -Out ..\out   # wvdhide.sys、wvdhide.inf
.\build.ps1 host      -Out ..\out   # x64 主机测试程序（wvdtest.exe）
```

随后使用自己的证书对生成的 `.sys`、`.cat` 和 `.exe` 完成签名（`inf2cat` / `signtool`）。

### 4. 生成发布包（Linux）

```sh
./release.sh /path/to/release-out [/path/to/signed-build-out]
```

## 运行测试

### Linux 主机测试（ASan + UBSan）

```sh
fs/mkv.sh                                        # 编译主机端 ext4/f2fs 写入器
tests/host/build.sh /tmp/wvd-host-out            # 编译 wvdtest（ASan + UBSan）
tests/host/make_fixtures.py /tmp/wvd-fixtures    # 通过 qemu-img 生成格式样本
tests/host/run.sh /tmp/wvd-host-out/wvdtest /tmp/wvd-fixtures 300 1
tests/host/vseq.sh . /tmp/wvd-host-out /tmp/wvd-vseq files # VHDX 提前扩展与序列号测试
tests/host/fs.sh /tmp/wvd-host-out/wvdtest /tmp/wvd-fs-work 4000 1   # 需要 root 权限
tests/host/gpt.sh /tmp/wvd-gpt                   # GPT 分区表解析测试
```

### Windows 主机测试

```powershell
.\build.ps1 host -Out ..\out
.\tests\host\run.ps1 -Test ..\out\wvdtest.exe -Fixtures ..\wvd-fixtures
```

## 已知限制与安全提示

- **休眠与崩溃转储**：虚拟磁盘暂不支持休眠与崩溃转储。
- **Android CE 加密目录**（如 `/sdcard`）：暂不支持；请将磁盘镜像放在仅启用 metadata 加密、无单独 CE 加密的目录中。
- **NTFS 分区直写**：仅支持原地改写已分配块（不分配新块、不修改文件系统元数据）；含未回放日志的 NTFS 卷会拒绝可写挂载。
- **避免外部并发改动**：当镜像以直接分区方式挂载时，不要在 Windows 已挂载卷上对该镜像执行碎片整理、移动或重写。
- **差分盘父盘不可变**：创建子差分盘后请勿再修改父盘内容。
- **RPMB 默认关闭**：`Parameters\Device\Rpmb` 默认为 `0`；硬件 RPMB 写入（`2`）不可逆，请谨慎操作。

## 许可证与第三方声明

- 本项目自有代码采用 **GPL-2.0-or-later** 许可，详见 [LICENSE](LICENSE)。
- 移植自 QEMU 的格式处理文件另含 **MIT** 声明，详见 [LICENSES/MIT.txt](LICENSES/MIT.txt)。
- `winvdisks.sys` 与 `wvdufs.sys` 包含 **GPL-2.0-only** 组件（例如 `fs/f2/` 中源自 Linux 的 F2FS Unicode 大小写折叠表，见 [fs/f2/utf8data.md](fs/f2/utf8data.md)，以及 `drivers/wvdufs/smc.c`），因此编译产出的驱动二进制整体按 **GPL-2.0-only** 发布。
- `external/` 下的第三方组件沿用各自原有许可证：
  - `external/winufs`（内嵌，基于 `lateautumn233/winufs`）：MIT
  - `external/zlib`（子模块）：zlib License
  - `external/zstd`（子模块）：BSD-3-Clause 或 GPL-2.0 双许可
