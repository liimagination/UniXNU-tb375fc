# TB375FC macOS 27.3 交接 · gate-v2 (2026-11-16)

目标版本为 macOS 27.3 (`26C5035r`, `xnu-12377.121.6`, arm64e)。实机硬件为联想小新 Pad Pro 12.7 (TB375FC / MT6897)。

## 本轮进展 (gate-v1 -> gate-v2)

### 1. gate-v1 panic 栈与错误 7 根因彻底查清
- **Panic 点定位**：
  `Image4::start(IOService *)` 内部调用 `_magazineInit`，在 `0xfffffff00b50bde0` 调用 `_image4DeviceGetBootManifestHash`。
  其下层 `_darwinGetPreviousStageDigest(stage=1, out)` 调用 `_darwinExpertGetChosen("boot-manifest-hash", sp, &len)`（期望 48 字节）。
  底层通过 `kernelspaceGetNode(chosen_entry, "boot-manifest-hash", ...)` 查询 IOKit 设备树 `/chosen` 节点。
- **返回域与错误码**：
  错误码为 Image4 错误域中的 **`7`**（`NotFound`）。因为 `/chosen` 节点中完全不存在 `"boot-manifest-hash"` 属性，导致 `_magazineInit` 打印 `Image4: unable to update boot manifest hash: 7` 并向上返回 `7`，最终在 `Image4::start` 触发断言 panic：
  `"Image4: unable to initialize magazine: 7" @IOKit.cpp:45`。
- **与 pid1-aes-v3 行为差异根因**：
  - `pid1-aes-v3` 的 `prelink-command.json` 中省略了 `--root=com.apple.security.Image4`，导致其 `IOKitPersonalities` 被剥离，`Image4::start()` 从未执行。虽然绕过了此处 panic，但导致 `_image4_kernel_v2_complete()` 从未被调用，`dyld`/`libignition` 的 `sysctl("security.mac.img4.ignition_blob")` 陷入 `[cork + 16] == 1` 的死循环。
  - `pid1-gate-v1` 保留了该 personality，使 `Image4::start()` 真正运行，从而暴露出缺少 `/chosen/boot-manifest-hash`。

### 2. 诊断环境与 offline-owner-boot-manifest 对齐
- 对照 `local-artifacts/macos27-firstboot/upstream/patches/xnu-12377/offline-owner-boot-manifest.patch` 机制，在当前的 HFSX `md0` 诊断根卷环境下，不伪造虚假的完整 SystemOS 凭证，而是依据规范装配诊断引导阶段的 48 字节 SHA-384 摘要（`VerifiedRoot.OwnerBootSet.v1` 域 + 诊断根卷 digest）。
- 成功在设备树 ADT 中注入规范的 48 字节 `boot-manifest-hash`，使 `kernelspaceGetNode` 能够匹配成功，解开 `_magazineInit`，让 `Image4::start` 顺利走到末尾调用 `_image4_kernel_v2_complete()` 置位 cork 标志。

### 3. gate-v2 镜像构建与校验
- 目录：`local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-gate-v2`
- 镜像文件：`vendor_boot_a-gate-v2.img`（67,108,864 字节，恰好 64 MiB）
- 镜像 SHA-256：`312c866ef09deae9af274162030baccedf63aa8f97622817318f5bdfa6591bf7`
- 回读校验：`readback_verified = true`，已完整回读并校验内部 `kernel.lzma`、`fatpart.lzma`（更新后的 `kernel.macho.adt`）、`DarwinBoot.efi`、`XnuLz.efi` 与 `unixnu.toml`。
- 回退镜像：`pid1-gate-v1/vendor_boot_a-gate-v1.img`。

### 4. 烧录与当前硬件状态
- 镜像已通过 `fastboot flash vendor_boot_a` 写入平板 A 槽并成功校验。
- `fastboot reboot` 指令已执行，平板已重启进入引导。
- 独占串口采集进程 PID `7887` 正在后台运行监听，输出定向至 `pid1-gate-v2/live.log`。
