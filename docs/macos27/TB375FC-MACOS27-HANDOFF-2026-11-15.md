# TB375FC macOS 27.3 交接文档

更新于 2026-11-16 13:15（北京时间）。工作区根目录为 `/Users/imagination/Documents/Unixnu`。

---

## 1. 当前实机状态与最新进展

1. **USB CDC 实时日志与控制台转发（已实机验证通过）**
   - 平板当前运行镜像：[vendor_boot_a-pid1-trace.img](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/vendor_boot_a-pid1-trace.img)（SHA-256 `9a02028c5a31edf6d50980206a0f3154ef6459dcca033fcfd53ad19da44c252f`）。
   - 最新实机启动日志：[live-2331.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/live-2331.log)（共 1026 行）。
   - 根卷 `TB375FC_LAUNCHD`（HFSX `md0`）挂载成功，外部静态信任缓存加载成功（`loaded external trust cache module: 0`），用户态 `/dev/console`（`km.c`）已接入 USB CDC 环形缓冲。
   - 实机捕获到 PID 1（`/sbin/launchd` -> `/usr/lib/dyld`）的用户态输出：
     ```text
     [   39.637600]: hfs: mounted TB375FC_LAUNCHD on device b(3, 0)
     [   39.642052]: load_init_program: attempting to load /sbin/launchd
     [   39.746804]: system_is_base_system: 0
     [   39.750481]: userspace bootshared_region: 0x634a39540d311ea9 [1(launchd)] check_np(0x16eef0928) vm_shared_region_start_address() returned 0x1
     Darwin Ignition Sequence Version 1.0.0: Wed Oct 28 21:34:12 PDT 2026; root:libignition-64~30353/libignition_core/RELEASE_ARM64E
     libignition: 1: arguments           :
     libignition: 1:   ignition level    : 0x5
     libignition: 1:   force dylib root  : 0x0
     libignition: 1:   halt after stage  : n/a
     ```

2. **PID 1 停在 `halt after stage : n/a` 之后的精确原因**
   - 对 [dyld](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland/restore-executables/usr/lib/dyld) 的反汇编记录（[task-1215.log](file:///Users/imagination/.gemini/antigravity/brain/e3e29df2-114d-4d9e-9caa-e66ce2fc09ab/.system_generated/tasks/task-1215.log)）确认了调用顺序：
     1. `ProcessConfig::Process` 先执行，触发内核输出 `system_is_base_system: 0` 与 `check_np(...) returned 0x1`。
     2. 随后 `ProcessConfig::DyldCache` -> `CacheFinder` 调用 `_ignite`（`0x7b15c`）。
     3. `_ignite` 打印版本信息与 `_arguments_dump`（即日志中的 5 行 `libignition` 文本），随后在 `0x7b324` 调用 `_configuration_init`（`0x7c168`）。
     4. `_configuration_init` 依次调用：
        - `sysctlbyname("security.mac.img4.ignition_blob")`（`0x7c290`）
        - `sysctlbyname("hw.osenvironment")`（`0x7c354`）
        - `sysctlbyname("kern.bootuuid")`（`0x7c4a8`）
        - `sysctlbyname("hw.target")`（`0x7c524`）
        - `fsctl("/", 0x40084a6a)`（`0x7c5dc`）
        - `statfs64("/", ...)`（`0x7c638`）
     5. 若其中某一项返回了未在白名单中的错误码（例如 `hw.osenvironment` 在设备树无 `/chosen/osenvironment` 时返回 `EINVAL (22)`，而 `_configuration_init` 在 `0x7c37c`–`0x7c390` 仅允许 `EPERM (1)`、`ENOENT (2)`、`EINVAL (22)`，或 `security.mac.img4.ignition_blob` / `kern.bootuuid` / `hw.target` 返回非预期错误码），`_configuration_init` 会跳转到 `_ignition_halt`（`0x7a898`）。
     6. **为什么 `_ignition_halt` 没有输出日志也没有退出**：
        - `_ignition_halt` 在 `_boot_init`（`0x7b40c`）之前被调用，此时全局结构 `_boot_get()`（`0xd5d48`）的首字段 `spec` 仍为 `NULL (0x0)`。
        - `_ignition_halt` 对 PID 1 调用 `_ignition_write_BRA_blob`（`0x7ad74`），后者的 `0x7adbc: ldr x8, [x0]` / `0x7adc0: ldr x1, [x8]` 直接解引用了 `NULL` 指针，导致 PID 1 在用户态陷入缺页异常循环，而内核其余线程继续正常运行。

3. **已完成的新一轮构建产物（待打包刷机验证）**
   - **第二代追踪内核 (`pid1-trace2`)**：
     - 已在 [build-native.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/build-native.py) 中为 `--pid1-trace` 增加对 PID 1 的 `sys_sysctlbyname`、`fsctl`、`statfs64`、`reboot` 入口与返回值日志打印。
     - 原生内核与预链接 fileset 已编译完成：[xnu-cdc-board.macho](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/xnu-cdc-board.macho)（`142,688,256` 字节，`0` 未解析符号，`0` 冲突，日志见 [prelink.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/prelink.log)）。
   - **完整依赖闭包与信任缓存 (`apple-userland-rrd`)**：
     - 已从 `26C5035r` RestoreRamDisk 提取 `launchd + dyld + sh/ls/cat/dmesg` 全部 66 个 arm64e 依赖文件，生成未压缩的 72 MiB HFSX 根卷 [rrd-min.raw](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/rrd-min.raw) 及打包后的 [md0.dbr](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/md0.dbr)（SHA-256 `0a2e4f1067496b3b8f2d19da75f80f7fa32f5b0c7bf45c28afdca260d1f93b77`）与 [md0.dbr.lzma](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/md0.dbr.lzma)（7.9 MiB）。
     - 已将 `RestoreTrustCache`（v1 转 v2）合并进 [kernel.macho.trustcache](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/kernel.macho.trustcache)（SHA-256 `14a6ba0962adbcc482b1180f6e73c82be0d4160acbba99e200e81dda3655d2ea`），66 个文件的 CDHash 100% 命中（`missing []`）。

---

## 2. 下一步接手操作清单

1. **对 `pid1-trace2/xnu-cdc-board.macho` 应用板级补丁并打包**：
   - 运行 `patch-xnu-postmmu-diag.py` 与 `apply-late-blocks-and-sdt.py` 生成 `pid1-trace2/xnu-cdc-board-diag.macho`。
   - 压缩为 `kernel.lzma` 并打包进 `vendor_boot_a-pid1-trace2.img`。
2. **刷机并读取 `pid1-trace:` 日志**：
   - 启动 `capture.py` 后刷入 `vendor_boot_a-pid1-trace2.img`，从日志中的 `pid1-trace: sysctl> ...` / `pid1-trace: fsctl> ...` 直接确认 `_configuration_init` 中哪一项返回了非预期值。
3. **在内核中修正该项返回值并切换到 66 文件完整闭包根卷**：
   - 让 `_ignite` 顺利返回至 `dyld4::prepare`，加载 `libSystem.B.dylib` 并进入 `launchd` 的 `main`。

---

## 3. 关键文件索引

| 文件 | 路径 | 说明 |
| --- | --- | --- |
| 当前实机镜像 | [vendor_boot_a-pid1-trace.img](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/vendor_boot_a-pid1-trace.img) | SHA-256 `9a02028c5a31edf6d50980206a0f3154ef6459dcca033fcfd53ad19da44c252f` |
| 最新实机 USB 日志 | [live-2331.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/live-2331.log) | 包含内核启动、`TB375FC_LAUNCHD` 挂载与 `libignition` 输出 |
| 新一轮预链接内核 | [xnu-cdc-board.macho](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/xnu-cdc-board.macho) | 已加入 `sysctlbyname`/`fsctl`/`statfs64`/`reboot` 追踪 |
| 内核构建脚本 | [build-native.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/build-native.py) | 支持 `--pid1-trace` 追踪编译 |
| 66 文件根卷构建目录 | [apple-userland-rrd](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd) | 含 `rrd-min.raw`、`md0.dbr.lzma`、合并后的 `kernel.macho.trustcache` |
| 桌面路线图 | [TB375FC-MACOS27-ROADMAP-2026-11-15.md](file:///Users/imagination/Documents/Unixnu/TB375FC-MACOS27-ROADMAP-2026-11-15.md) | 阶段 A–D 详细推进计划 |
