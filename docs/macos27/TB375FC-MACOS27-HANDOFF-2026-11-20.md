# TB375FC macOS 27.3 交接 · 2026-11-20

目标是在联想 TB375FC（MT6897）上启动完整 macOS 27.3（`26C5035r`），进入可操作的桌面。**用户已暂停这个目标。本次交接只整理现有证据。** 工作区为 `/Users/imagination/Documents/Unixnu`。

## 当前进度

| 环节 | 已验证结果 |
| --- | --- |
| 启动与内核交接 | UniXNU 通过 `vendor_boot_a` 内的 35 MiB FAT16 读取负载，XnuLz 解压，DarwinBoot 交给 XNU，XNU 已在实机执行。 |
| Recovery 用户态 | BaseSystem 从 UFS 读取，`launchd`、USB CDC、WindowServer 和图形守护进程均有实机日志。 |
| Recovery 图形 | M7 v4 修复临时 Data 卷挂载后找不到插件的问题。WindowServer 已创建 Metal 设备，尚无首帧提交和显示完成的证据。用户最后报告停在苹果 Logo。 |
| 完整系统启动 | 桌面内核已预链接，含新系统卷 UUID 和校验策略的启动镜像已离线打包、解压并回读。完整系统卷尚未部署，桌面候选未上板。 |
| 内部存储 | 候选系统卷需要 16.39 GiB，该区段仍属于 Android 的 `userdata`。待核对实际文件系统和加密映射后确定部署方案。 |

最近一次成功实机刷写是把 M7 v4 写入槽 `a` 的 `vendor_boot_a`。日志记录发送、写入、重启均返回 `OKAY`，本轮只涉及这个分区。截至交接采样，Mac 仍有 `/dev/cu.usbmodem14A01`，采集进程 PID 为 `23522`，文件最后时间戳为内核启动后 386.435711 秒。USB 端口出现只代表主机仍枚举到了串口。当前画面和进程是否仍在运行需要在恢复任务时重新确认。[刷写日志](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v4/flash-20261120.HqoVE2) · [CDC 日志](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v4/cdc-m7-v4.log)

## M7 v4 实机证据

以下时间是内核启动后的秒数。交接采样时日志为 4,335 行、512,900 字节。

| 时间 | 记录 |
| --- | --- |
| 60.90 s | APFS 上的 `GPUBundles` 目录引用保留成功，GPU addon 写入 6 个文件。 |
| 244.82 s | Recovery 的 `mount_tmpfs` 完成，临时 Data 卷覆盖原挂载点。早前的持续 UFS 读取跨过了这个阶段。 |
| 255.52 s | `firmlink_err=0 verify1=0(apfs) verify2=0(apfs)`。用户态 `statfs` 和 `stat` 成功，`rootless_trust=0`。SwiftShader 的 `VK_EXT_external_memory_host` 自检也通过。 |
| 301.84–302.22 s | WindowServer PID 97 读取 `MetalPluginName`、`MetalPluginClassName` 并连接 broker。 |
| 302.22–342.99 s | `0x7001` 在发送 `OP_DEVICE_OPEN` 前记录。守护进程收到该请求。`0x7002` 标记设备打开返回前，`0x7003` 在插件调用 `iogpu::install` 返回后记录。 |
| 386.44 s | 最后可见的日志在报告内存压力和回收 `trustd`、`smd`。这轮采集未见图形守护进程的首个成功提交或 `NativeLegacyDisplay` 的退帧记录。 |

v3 中 `/Library` 指向 `System/Volumes/Data/Library`，临时 Data 卷覆盖了原 APFS 路径。v4 在覆盖前持有 APFS 目录引用，覆盖后通过 firmlink 恢复路径，并用内核两次查找和用户态访问交叉验证。保留这些证据作为已通过的基线。接下来需要查的是 Metal 设备创建后的命令队列与首帧提交。现有日志不足以判定卡在某一个 API，也不足以判定内存压力致因。[v3 日志](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v3/cdc-m7-v3.log) · [v4 日志](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v4/cdc-m7-v4.log) · [v4 构建脚本](../postmmu-diag/m5-gui/m7-metal/kernel/build_m7_kernel.py) · [图形 broker](../postmmu-diag/m5-gui/m7-metal/kernel/IOAccelSwiftShaderBroker.cpp)

## 完整系统启动候选

- 最新桌面 `vendor_boot_a-desktop.img` 为 67,108,864 字节，SHA-256 为 `981f3ece2349d7958b1bb0ea8f2614d135da2c4bf5c5fa34c79728efb6f710f2`。它更新了启动目标 UUID、`RootPolicies` 以及 XnuLz 的内核和设备树偏移，并设置 `apfs-boot-shim=0` 使用完整系统的 APFS 启动工具。此前的 `b5954269…` 是同名镜像的上一版。[最新镜像](../postmmu-diag/m5-gui/desktop-root/desktop-payload/vendor_boot_a-desktop.img) · [离线校验](../postmmu-diag/m5-gui/desktop-root/desktop-payload/verification.json)
- 桌面内核原始大小 142,835,712 字节，压缩后 23,947,297 字节。内层 FAT 为 218,103,808 字节，压缩后 12,345,345 字节。内核与内层 FAT 均用 XnuLz 所用解码器验证。预链接检查未发现缺失或 stub 符号，显示驱动和 IOAccel 接口验证通过。这些是主机侧检查，完整系统的挂载与图形表现仍待上板。[内核构建日志](../postmmu-diag/m5-gui/desktop-root/desktop-kernel-build.log) · [FAT 文件偏移](../postmmu-diag/m5-gui/desktop-root/desktop-payload/Layout.h)
- 构建顺序从 `build_desktop_storage.py` 开始，再运行 `build_desktop_kernel.py`、`build_desktop_payload.py` 和 `build_desktop_loader.py`。内核和 FAT 以 `pack_m7_35mib.py` 的 `lzma_alone` 压缩，字典分别为 16 MiB 和 8 MiB，`nice_len=273`，用 `m7-metal/pack/verify_lzmadec` 比对原始文件。最终由 `pack_desktop_vendor.py` 包装并回读。重跑预链接时换一个输出目录或保留旧目录后重建，预链接工具会拒绝覆盖已有候选。[构建目录](../postmmu-diag/m5-gui/desktop-root/) · [通用打包函数](../postmmu-diag/m5-gui/m7-metal/pack/pack_m7_35mib.py)

### 系统卷与存储边界

| 卷 | 原始大小 | APFS UUID |
| --- | ---: | --- |
| OS（Macintosh HD） | 14,493,417,472 B | `84581E99-85BE-4957-AC53-2947E887B3E4` |
| SystemOS | 2,917,138,432 B | `6678E466-2F88-4C56-9408-DC7361BAA0BA` |
| App | 54,525,952 B | `F2AEA010-C8EB-4AF8-92A9-4B90781CD668` |

三个卷与三份独立块哈希表、SHNGROOT v2 头合计占用 17,603,493,888 字节（16.39 GiB，含对齐）。签名与内容块均已在主机侧校验。布局记录包含每个源文件的完整路径、SHA-256 和偏移。解析器已接受这六个条目，并拒绝损坏校验和和相互重叠的布局。[系统卷布局](../postmmu-diag/m5-gui/desktop-root/desktop-layout.json) · [OS 块校验](../postmmu-diag/m5-gui/desktop-root/verified-os.log) · [Cryptex 块校验](../postmmu-diag/m5-gui/desktop-root/verified-cryptex.log) · [布局测试](../postmmu-diag/m5-gui/desktop-root/upstream-parser-check.log)

- 实机 GPT 记录中，UFS LUN 2 的 `userdata` 占 LBA `2803712..62410743`，逻辑块为 4096 字节。
- 当前桌面内核按候选布局读取 LBA `49914112..54211839`，相对 `userdata` 起点的字节区间为 `[192964198400, 210567692288)`。它避开已部署的 Recovery 区域，仍在 `userdata` GPT 边界内。旧 GPT 与 Recovery 镜像的边界无法证明 Android 已释放该区间。
- 恢复任务后先用 root ADB 读取当前 GPT、`/data` 文件系统边界和 device-mapper 映射。若当前文件系统仍覆盖该区间，先确定独立系统分区或其他存储方案。缩容、修改 GPT、写入 `userdata` 需要具体方案与用户确认。若最终落点改变，重新生成布局头和编译期 LBA，重建桌面内核、负载和外层镜像。[实机 GPT 日志](../postmmu-diag/m3m4-combined/live-m3m4-v2.log) · [上游分区工具条件](../upstream/docs/porting/dual-system-partition.md)

## 恢复工作时的执行顺序

1. 先确认用户希望恢复 Android 做只读存储检查，还是保留 Recovery 继续采集首帧证据。上一轮已提出这两个选项，目前没有收到选择。暂停状态下的最后确认是 CDC 串口仍存在。
2. 若保留 Recovery，先查看现有采集进程与日志末尾。用 `capture.py` 按 `0525:a4a7` 和 USB 串号 `tb375fc-xnu-log` 过滤，避免同开多个串口读取进程。若需要重启并已获授权，可用 `reboot-to-fastboot.py` 通过 CDC 发请求，再以 fastboot 枚举验证结果。串口路径和 PID 每次都重新查。[采集脚本](../postmmu-diag/tb375fc-usb-cdc/capture.py) · [重启脚本](../postmmu-diag/m3m4-combined/reboot-to-fastboot.py)
3. 首帧排查先从 WindowServer 的 `newCommandQueue`、首个 command buffer、守护进程的 `OP_CB_COMMIT` 到显示提交和完成逐段核对。若日志仍停在 `0x7003` 附近，优先补这一小段的调用和返回记录，并同时采样内存压力。用实机日志里的首帧提交、显示完成和用户看到的画面共同验证。
4. 若恢复 Android，先从下表核验槽 `a` 的回退文件。使用本地 `fastboot-noclear` 确认序列号 `HA227LJ3`、产品 `P98300DA2`、活动槽 `a`、`vendor_boot_a` 容量 `0x4000000`。既往 fastboot 出现 USB 错误 `e00002ed` 和迟到的 getvar 响应，逐条执行并以本次命令对应的 `OKAY` 为准。[fastboot 工具](../postmmu-diag/m5-gui/fastboot-noclear) · [历史 Android 恢复日志](../current-stock/restore-android.H7uUDE/)
5. 拿到独立、可验证的系统卷落点后，先部署并回读卷与校验表，再用匹配落点的 `vendor_boot_a-desktop.img` 启动。按顺序验证 `DesktopRoot` 识别、OS 只读根卷、SystemOS 和 App 挂载、`launchd`、WindowServer、首帧与实际桌面操作。最终验收是完整 macOS 桌面在 TB375FC 上可见且可操作。

## 交接文件和回退

| 用途 | 文件 | SHA-256 |
| --- | --- | --- |
| 当前实机 Recovery | [vendor_boot_a-m7-v4.img](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v4/vendor_boot_a-m7-v4.img) | `3c63012cac4afa981e8ecb34a23f460699b5ec09df6eb4b0a29a5f1d15599fe0` |
| v3 对照 | [vendor_boot_a-m7-v3.img](../postmmu-diag/m5-gui/m7-metal/pack/board-m7-v3/vendor_boot_a-m7-v3.img) | `63af51825068c8b9832e10b29e6720495d35491b1b75fbae85f605fa1f6c7762` |
| UniXNU 启动组合 | [boot-payload.img](../initboot-history/boot-payload.img) | `02b511bfac0cfa5fa6436e541c2b7c1cad6097e9870da93b514285e4a826a10f` |
| UniXNU 启动组合 | [init_boot_a.payload.img](../initboot-history/init_boot_a.payload.img) | `048398d9169e8239ee7f89e94e82d0a74fcab9d879ce7c4eb9cb262ac72ef118` |
| Android `boot_a` | [boot_a.stock.img](../../boot_a.stock.img) | `1ad2cb450587a101ec6fcb7e0db7cf0b3f9b9ff978cf972a7b52a909cb815357` |
| Android `init_boot_a` | [init_boot_a.before-payload.img](../initboot-history/init_boot_a.before-payload.img) | `175134b44de8ca3577acefb14aed68ecff26b23465bc024d471af159d95ce3f3` |
| Android `vendor_boot_a` | [vendor_boot_a.img](../current-stock/vendor_boot_a.img) | `07ceeb258275085e739ffc9e5ceb2ac4d407ca55c3edd67f1ea8661c310c6a91` |

接手者若不共享工作区，应先拿到本交接文件、v4 CDC 和刷写日志、v4 实机镜像、桌面候选和校验 JSON、桌面布局和构建脚本。需要重建系统卷布局时，再按布局 JSON 取三份原始 APFS 镜像、三份块哈希表、`desktop-shngroot-header.bin` 和 `desktop-root-policies.bin`。需要实机切换到 Android 时，带齐上表三个回退镜像。`boot-payload.img`、`init_boot_a.payload.img` 用于恢复 UniXNU 组合。旧 [11 月 19 日 M7 交接](TB375FC-MACOS27-M7-HANDOFF-2026-11-19.md) 可用于追溯 v1–v3，但它的实机状态和“下一轮做 v4”已过期。

## 次要问题 · 充电与电量

原厂设备树确认 MM8013 电量计与 MT6375 充电管理芯片。用户提供的低功耗充电页面可以作为读数设计参考，v4 自己的 CDC 没有电量百分比、剩余 mAh、充电电流或输入功率。当前也没有证据能判定 USB 在实验系统下是否净充电。后续可先在 CDC 加入这些只读遥测，记录插电脑后的电量趋势，再和独立充电器下的读数比较。此项作为并行诊断，主线仍以进入桌面为目标。[原厂设备树](../../ipados27-bringup/friend-26.5-ref/extracted/stock-vndrboot.dts)
