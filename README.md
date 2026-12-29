# winvdisks

English | [简体中文](README.zh.md)

Windows ARM64 virtual disk driver suite that opens disk images (`raw`, `vhd`, `vhdx`, `qcow2`) directly from filesystems on physical disks—including unmounted Linux/Android `ext4` and `f2fs` partitions—and exposes them as standard Windows disks, including as the Windows boot/system disk.

## Features

- **Disk image formats**: `raw`, `vhd`, `vhdx`, `qcow2` (fixed, dynamic, and differencing chains), with crash-safe metadata updates, `TRIM`/`UNMAP` forwarding, online compaction/shrinking (`vhdx`, `vhd`, `qcow2`), and VHDX grow-ahead preallocation.
- **Filesystem support**:
  - **Windows-mounted volumes**: standard file I/O (`ZwReadFile`/`ZwWriteFile`) with automatic growth.
  - **Direct partition access** (unmounted partitions by GPT partition GUID): `FAT16`/`FAT32`, `ext2`/`ext3`/`ext4`, `F2FS`, and `NTFS`.
  - **Full ext4 & F2FS writers**: create, grow, hole-fill, compact, delete images, and replay dirty journals/checkpoints safely on unmounted `ext4` and `F2FS` volumes (including Android userdata with metadata encryption).
- **Two storage modes**:
  1. **Overlay mode**: stacks `winvdisks.sys` on top of existing Windows storage disks (PCs, VMs, unencrypted partitions).
  2. **Controller takeover mode** (Qualcomm UFS on ARM64 devices): pairs `wvdufs.sys` (UFS Storport miniport with inline ICE wrapped-key decryption handed off from the bootloader) and `wvdhide.sys` (disk filter that hides the raw decrypted userdata disk from Windows while keeping it accessible to `winvdisks.sys`).
- **Windows boot disk support**: boot Windows directly from a disk image on an `ext4`/`f2fs` partition, configured via registry (`wvdctl boot`) or overridden dynamically at boot via the volatile UEFI runtime variable `AuxBootImage`.

## Components & Layout

| Path | Description |
|---|---|
| `core/` | Platform-independent image formats (`raw`, `vhd`, `vhdx`, `qcow2`), filesystem readers, GPT parser, and online compactor |
| `fs/` | Full `ext4` (`fs/e4/`) and `f2fs` (`fs/f2/`) writers, kernel-mode shims (`fs/shim/`, `fs/km/`), and Linux cross-build script (`fs/mkkm.sh`) |
| `drivers/winvdisks/` | Virtual disk bus driver (`winvdisks.sys`) |
| `drivers/wvdufs/` | Qualcomm UFS Storport miniport (`wvdufs.sys`) built on `external/winufs`, adding userdata write support, MSVC ARM64 SMC, and opt-in RPMB (disabled by default) |
| `drivers/wvdhide/` | Disk filter driver (`wvdhide.sys`) hiding the decrypted Android userdata disk from Windows |
| `tools/wvdctl/` | Command-line utility (`wvdctl.exe`) for driver installation, attach/detach, create/remove, listing, and boot-disk configuration |
| `include/` | Shared IOCTL, version, GPT, and inter-driver headers |
| `tests/host/` | Linux (ASan/UBSan) and Windows host test suites verifying formats, filesystems, crash consistency, and compaction against `qemu-img` and native `fsck` tools |
| `tests/device/` | VM and WinPE/Windows boot, hiding, and stress test harnesses |
| `external/` | Third-party dependencies: vendored `winufs` (MIT) and submodules `zlib`, `zstd` |
| `build.ps1` | Windows Visual Studio / WDK build script for drivers, `wvdctl`, and host tests |
| `release.sh` | Source & binary release packaging script with license collection and SHA-256 verification |

## Quick Start (`wvdctl`)

All drivers must be signed (or test-signed with Test Mode enabled) before installation on Windows ARM64.

```cmd
wvdctl install winvdisks.inf
wvdctl attach -w C:\path\to\disk.vhdx
wvdctl attach -p {PARTITION-GUID} "/auxos/disks/Windows.vhdx"
wvdctl attach -w -p {PARTITION-GUID} "/auxos/disks/Windows.vhdx"
wvdctl create -p {PARTITION-GUID} "/auxos/disks/data.vhdx" 32G
wvdctl list
wvdctl detach 1
```

- Omit `-w` to attach read-only.
- `wvdctl detach` asks Windows to cleanly unmount filesystems first (`CM_Query_And_Remove_SubTree`); use `wvdctl detach -f` only for forced removal.
- `wvdctl boot` configures the boot-time virtual disk under `Parameters\Boot\Disk`.
- `wvdhide.sys` is not installed by `wvdctl install`; install it offline together with `winvdisks.sys` and `wvdufs.sys` when deploying controller takeover mode.

## Building from Source

### Prerequisites

- **Linux host** (for building the `ext4`/`f2fs` ARM64 writer objects): `clang` 21 (with `llvm-nm`) targeting `aarch64-pc-windows-msvc`.
  > Note: `fs/e4/` and `fs/f2/` use GNU C23 (`-std=gnu2x`) extensions that MSVC does not support, so they are cross-compiled with `clang` into MSVC-compatible ARM64 `.obj` files before linking on Windows. Clang 23 currently rejects `-mno-ms-bitfields` for this target; use Clang 21.
- **Windows host** (for drivers and CLI): Visual Studio with ARM64 C++ build tools and Windows Driver Kit (WDK 10).

### 1. Clone with submodules

```sh
git clone --recursive https://github.com/AuxiliaryOS/winvdisks.git
cd winvdisks
```

### 2. Build ARM64 `ext4`/`f2fs` writers (Linux)

```sh
bash fs/mkkm.sh fs/arm64
bash fs/mkkm.sh -c
```

`fs/mkkm.sh` compiles the `ext4` and `f2fs` writers into `fs/arm64/*.obj` and writes `fs/arm64/manifest.txt` containing SHA-256 checksums of every input source file and output object. `build.ps1 winvdisks` verifies `fs/arm64/manifest.txt` and refuses to link if the objects do not match the current sources.

### 3. Build Windows drivers and tools (Windows)

Copy the source tree together with the generated `fs/arm64/` directory to the Windows build machine, then run:

```powershell
# Build all three drivers + wvdctl.exe (verifies matching DriverVer across INFs and wvd_version.h)
.\build.ps1 package -Out ..\out

# Or build individual targets:
.\build.ps1 winvdisks -Out ..\out   # winvdisks.sys, winvdisks.inf, wvdctl.exe, test tools
.\build.ps1 wvdufs    -Out ..\out   # wvdufs.sys, wvdufs.inf
.\build.ps1 wvdhide   -Out ..\out   # wvdhide.sys, wvdhide.inf
.\build.ps1 host      -Out ..\out   # x64 host test runner (wvdtest.exe)
```

Sign the resulting `.sys`, `.cat`, and `.exe` files with your certificate (`signtool` / `inf2cat`).

### 4. Package a release archive (Linux)

```sh
./release.sh /path/to/release-out [/path/to/signed-build-out]
```

## Testing

### Linux host tests (ASan + UBSan)

```sh
fs/mkv.sh                                        # Build host ext4/f2fs writers
tests/host/build.sh /tmp/wvd-host-out            # Build wvdtest (ASan + UBSan)
tests/host/make_fixtures.py /tmp/wvd-fixtures    # Generate format fixtures via qemu-img
tests/host/run.sh /tmp/wvd-host-out/wvdtest /tmp/wvd-fixtures 300 1
tests/host/vseq.sh . /tmp/wvd-host-out /tmp/wvd-vseq files # VHDX grow-ahead & sequence tests
tests/host/fs.sh /tmp/wvd-host-out/wvdtest /tmp/wvd-fs-work 4000 1   # Requires root
tests/host/gpt.sh /tmp/wvd-gpt                   # GPT partition table parser tests
```

### Windows host tests

```powershell
.\build.ps1 host -Out ..\out
.\tests\host\run.ps1 -Test ..\out\wvdtest.exe -Fixtures ..\wvd-fixtures
```

## Known Limitations & Safety Notes

- **Hibernation & crash dumps**: Not yet supported on virtual disks.
- **Android CE-encrypted paths** (e.g., `/sdcard`): Not supported; store images in metadata-encrypted directories without per-file CE encryption.
- **NTFS direct writes**: In-place writes to already allocated blocks only (no block allocation or metadata updates); volumes with unplayed journals are refused for writing.
- **External modification**: Do not defragment, move, or rewrite an image file on a mounted Windows volume while it is attached via direct partition access.
- **Differencing parents**: Do not modify a parent image after creating child differencing disks.
- **RPMB**: Disabled by default (`Parameters\Device\Rpmb = 0`); enabling RPMB writes (`2`) is irreversible on hardware.

## License & Third-Party Notices

- Original project code is licensed under **GPL-2.0-or-later** — see [LICENSE](LICENSE).
- Files ported from QEMU carry additional **MIT** notices — see [LICENSES/MIT.txt](LICENSES/MIT.txt).
- `winvdisks.sys` and `wvdufs.sys` incorporate **GPL-2.0-only** components (including Linux-derived F2FS Unicode case-folding tables in `fs/f2/`, see [fs/f2/utf8data.md](fs/f2/utf8data.md), and `drivers/wvdufs/smc.c`), so the compiled driver binaries as a whole are distributed under **GPL-2.0-only**.
- Third-party components retain their respective licenses:
  - `external/winufs` (vendored, based on `lateautumn233/winufs`): MIT
  - `external/zlib` (submodule): zlib License
  - `external/zstd` (submodule): Dual BSD-3-Clause / GPL-2.0
