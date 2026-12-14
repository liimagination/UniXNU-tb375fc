# TB375FC macOS 27.3 桌面路线图

更新于 2026-11-15 23:20（北京时间），接在 [交接文档](TB375FC-MACOS27-HANDOFF-2026-11-15.md) 之后。每个阶段都写明产物、验收信号和失败时的分支。所有日志判断都以 USB CDC 采集（`capture.py`，`0525:a4a7`）为准。

## 0. 现状基线（已确认）

| 项 | 状态 |
| --- | --- |
| XNU 内核到 BSD、`md0` HFSX 挂载、`devfs` | 实机通过 |
| USB CDC 实时日志 | 实机通过，0.62 s 枚举 |
| PID 1 | Apple `dyld` 进入 EL0，因缺 `libSystem.B.dylib` 停止 |
| 信任缓存 | 只加载 1 个模块（静态，445,664 B）；RestoreRamDisk 66 个闭包文件里只有 9 个 CDHash 命中 |
| vendor_boot 空间 | 64 MiB 分区，当前约用 56.7 MiB，剩约 10 MiB |
| 内层 FAT | 160 MiB 固定（`KNULZ_VOLUME_SIZE`），内核占 136 MiB，剩约 20 MiB |
| DarwinBoot 窗口 | 256 MiB，已用约 152 MiB，剩约 104 MiB |

今晚新发现：

- `26C5035r` RestoreRamDisk（`restore-apfs.raw`，APFS，319 MiB 内容）**没有 dyld 共享缓存**，系统库都是独立 dylib，所以可以只拷贝依赖闭包。
- `launchd + dyld` 闭包：60 个文件，原始 57.1 MiB，LZMA 后 7.4 MiB。加上 `sh/ls/cat/dmesg` 是 66 个文件，原始 58.7 MiB，LZMA 后 7.6 MiB。大头是 `libswiftCore`（19.7 MiB）和 `Combine`（4.8 MiB），因为 launchd 依赖 Swift。
- 闭包清单在 `/tmp/closure.txt`，脚本在 `/tmp/closure.py`（需要挪进工作区固定下来）。

---

## 阶段 A：让 `launchd` 进入 `main`（下一次刷机目标）

### A1. 信任缓存加入 RestoreTrustCache（进行中）
- 脚本：[make-trust.py](local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/make-trust.py)。
- **当前阻塞**：`141-22079-021.dmg.trustcache` 的 IM4P 载荷没有通过 v2 长度断言。可能是载荷用了 LZFSE/压缩、版本不同（v1 是 22 字节条目），或者 DER 字段取错了。
- 下一步：打印载荷前 32 字节 → 判断版本/压缩 → 必要时用 `source-snapshot/scripts/bundle-ipsw-trust.py` 的正规流程，用命令行重新生成（`bundle-ipsw-trust.py OUT STATIC RESTORE`）。
- 验收：66 个闭包文件的 arm64e CDHash 全部命中，`missing []`。
- 兜底：如果内核只接受模块 0，就用 `trust-append-module.py` 把 57 个缺失的 CDHash 写成一个工程模块，并在实机确认 `loaded external trust cache module: 1`。

### A2. 生成精简根卷 `rrd-min.hfsx`
- 内容：闭包 66 个文件（保留路径和符号链接）+ `/dev`（空）+ `/etc`、`/tmp`、`/var`、`/private`（从 RRD 拷贝符号链接结构）。
- 大小：先做 72 MiB HFSX（大小写敏感，`newfs_hfs -s`），用 `hdiutil create -fs HFSX -layout NONE`。
- `/System/Library/LaunchDaemons/` 先**留空**，只验证 launchd 自身能起来。
- 用 `packed_ramdisk.py pack` 打成 `DBRDISK1`。验收：DarwinBoot 测试解码器还原出的卷逐字节一致，`fsck_hfs -n` 通过。

### A3. 解决放不下的问题：ramdisk 移出内层 FAT
内层 FAT 只剩约 20 MiB，放不下约 60 MiB 的 DBR。选方案 1：
1. **（推荐）修改 XnuLz**：从**外层 FAT** 读取 `Payloads/md0.dbr.lzma`，用现有 `XnulzDecompress` 解压到 `AllocatePages` 缓冲区，再作为 `Request.Ramdisk` 交给 DarwinBoot。外层增加约 7.6 MiB，在 10 MiB 余量以内。
   - 改动点：[XnuLz.c](local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-console/XnuLzPkg/Application/XnuLz/XnuLz.c) 第 400 行附近 `ReadWholeFile(PayloadRoot, "md0-test.dbr")` → 先尝试外层 `md0.dbr.lzma`，不存在再回退到旧路径。
   - 外层 `payload.img`（28 MiB FAT16）需要扩到约 38 MiB，同时 `pack-vendor-fat.py` 要检查总长度 ≤ 64 MiB。
2. 备选：`KNULZ_VOLUME_SIZE` 从 160 MiB 改成 224 MiB。这样更简单，但 XnuLz 解压时要多占约 64 MiB RAM，而且 fatpart.lzma 的头部和断言都要改。
3. 再不够时：裁掉 vendor ramdisk 里 Android 的 25.9 MiB PLATFORM fragment。这项**有风险**，要先确认 UniXNU 固件不依赖它。

### A4. 用户态 `/dev/console` 接到 USB CDC
- 在 `cnputc`/`console_write` 路径加 `tb375fc_cdc_klog_putc` 调用（参照 [subr_log.c](local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/subr_log.c) 已有的 hook）。
- 验收：Mac 端能看到 `dyld[1]: ...` 文本。这样 A5 失败时可以直接读到 dyld 报错。

### A5. 打包、回读、刷机
- 新建 `pack-rrd.py`（以 `pack-usb-cdc.py` 为模板）：替换 trustcache、XnuLz.efi，加入 `md0.dbr.lzma`，保留内核 `4fd1ee66…`。
- 刷机前给出：路径、SHA-256、分区容量、回退文件 `vendor_boot_a-usb-cdc.img (c3e75698…)`。
- **验收信号（日志里按顺序出现）**：
  1. `hfs: mounted ... on device b(3,0)`
  2. dyld 不再报 `Library not loaded`
  3. launchd 的 `os_log`/console 输出，例如 `launchd[1]: ...`；或者因为 LaunchDaemons 为空，launchd 进入空闲但内核不 panic
- 失败分支：
  - `namespace 9 code 0x8` / CS_KILLED → 信任缓存模块没被内核注册，回到 A1 兜底。
  - dyld `code signature invalid` → 检查 16K 页对齐和 `mount -o` 标志。
  - `Symbol not found` → 闭包漏了 `LC_LOAD_UPWARD`/`@rpath`，扩展 `closure.py`。

---

## 阶段 B：有交互 shell

1. 在根卷放一个 `LaunchDaemon`：`/bin/sh` 绑定 `/dev/console`。RRD 自带 `bash/sh/ls/cat`，它们的 CDHash 都在 RestoreTrustCache 里。
2. **输入通道**：USB CDC 的 EP OUT 已经在描述符里声明。实现 bulk OUT 接收 → 写入 tty 输入（`ttyinput` 或 `cons` 层），让 Mac 端 `screen /dev/cu.usbmodem14201` 能打字。
3. 验收：在 Mac 上执行 `ls /`、`dmesg`、`ps` 能看到输出。
4. 这一步之后，调试效率会大幅提高：可以在平板上直接跑 `ioreg`、`launchctl list`、`log`。

## 阶段 C：完整 RestoreRamDisk / BaseSystem 根卷

1. 目标是用完整 319 MiB RRD 或 BaseSystem 做根。vendor_boot 放不下，需要新的块设备路径。
2. 选项（按可行性排序）：
   - **C-a USB 大容量存储 / Mac 作为盘**：不可行。平板是 device 角色，不能挂载 Mac 上的盘。
   - **C-b UFS 分区**：把根卷写进一个 Android 的空闲/可牺牲分区（如 `userdata` 的一段或 `super` 的副本槽），实现最小 UFS 读驱动或 RamBlock 读块，再让内核作为 IOMedia 挂载 APFS。工作量最大，但这是通往桌面的必要路径。参考交接文档中 RamBlock「虚表 ABI 已校验、存储类初始化顺序未解决」。
   - **C-c 通过 USB CDC 下载 ramdisk 到内存**：启动早期从 Mac 拉一个 300 MiB 镜像到 RAM（平板内存足够），作为 md0。可以绕开存储驱动，但需要扩大 DarwinBoot 窗口（`darwinboot-memory-size`），并在内核里写一个 USB 下载器。
3. 建议：先做 **C-c** 跑通完整 RRD 用户态（例如 `restored_external`、`syslogd`、`diskimagesiod`）。同时并行做 **C-b**，作为长期方案。

## 阶段 D：图形与输入，到达桌面

| 子项 | 内容 | 依赖 |
| --- | --- | --- |
| D1 帧缓冲 | 已有 `0x7b9b0000`、2944×1840 BGRX。需要一个 IOFramebuffer/IOMobileFramebuffer 兼容驱动（简单线性 FB）给 WindowServer | 内核 kext |
| D2 WindowServer | macOS 桌面需要 SkyLight + Metal。MT6897 的 Mali GPU 没有 Apple 驱动，**只能软件渲染**。需要确认 macOS 27 是否还保留无 GPU 的回退路径（Paravirtualized/`IOSurface` 软件路径） | 最大风险点 |
| D3 触摸/键盘 | MT6897 触控 IC 走 I2C/SPI，需要 HID 驱动；短期可用 USB CDC 注入事件 | 驱动 |
| D4 完整系统卷 | 桌面需要完整 macOS 系统卷（约 15 GB，含共享缓存），只能走 UFS（C-b） | C-b |

> [!WARNING]
> D2 是决定性风险：没有 Apple GPU 驱动时，macOS 桌面能否起来还没有在任何同类项目里看到证据。建议在 B 阶段完成后，先做一次可行性调研（WindowServer 在没有 Metal 设备时的行为），再决定是否投入 C-b 和 D。

---

## 近期执行顺序（下一次刷机）

1. 修好 A1 的 RestoreTrustCache 解析，做到 `missing []`
2. A2 生成 DBR 并通过解码校验
3. A3 方案 1 修改 XnuLz 并重新编译（EDK2 环境在 `apple-userland-console/Build`）
4. A4 console hook，重新链接内核（`build-native.py` → 补丁 → `kernel.lzma`）
5. A5 打包、回读，交给你确认后刷机，然后读 CDC 日志
