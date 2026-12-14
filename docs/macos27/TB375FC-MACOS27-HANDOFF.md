# TB375FC macOS 27.3 实机移植交接

更新：2026-11-12（下午，postmmu-diag 已刷入待实机报告）。目标设备为 Lenovo TB375FC / yili（MT6897），目标系统为 macOS 27.3，build `26C5035r`。本文件接续的是**平板原生启动 macOS**；旧的 `MACOS-HANDOFF.md` 主要记录了把 iPadOS 27 构建环境迁到 Mac 的工作。

## 当前结论

**macOS XNU 已在实机执行，并通过 MMU 开启后的检查点。** 还没有确认进入 `arm_init`、完成平台初始化、挂载根卷或启动 `launchd`。

| 测试 | 实机结果 | 能确认的范围 |
|---|---|---|
| 历史 `boot-payload.img` + 实验 `init_boot_a` | 出现 `TB375FC payload FAT detected` | UEFI 能从 LK 传入的 initrd 找到 FAT，读取外部配置 |
| 配套 `boot-payload.img` + 原厂 `init_boot_a` + 2 MiB `vendor_boot_a` 探针 | 显示独立的 `TB375FC vendor_boot probe`，`FS=1`，`FAT=687B6898` | 证实被读取的 FAT 来自 `vendor_boot_a` |
| macOS 27.3 完整内核负载 | 出现 macOS 菜单，XnuLz 解压，DarwinBoot 显示绿条 | 大 FAT 已挂载，内核已解压，加载器走到退出 UEFI 服务及跳转前 |
| 入口探针 | 用户确认紫条 | XNU 入口已执行，走到写入 `SCTLR_EL1` 前 |
| MMU 后探针 | 用户确认自动重启 | XNU 越过开启 MMU 的指令，执行到延时重启探针。这一版在该点主动终止启动 |
| 取消重启、加入 panic 屏显的镜像 | DarwinBoot 主机解析、LZMA 和 FAT 回读通过 | 仅离线验证，未刷入；缺少计划中的 MMU 后阶段输出 |
| postmmu-diag v1 六标记 | 实机停在紫条后（屏幕冻结：菜单文本+绿/蓝/紫条，无黄条） | 两个 bug：①AFTER_MMU 洞穴未重执行位移的 `mov x0,#0x300000`，CPACR 写入残值导致 FP 陷阱进异常向量死循环；②framebuffer 在内核基址之下、其 GB 无有效 L1 表项，映射被跳过。v1 已被 v2 取代，镜像文件保留在 postmmu-diag/v1 备份 |
| postmmu-diag v2 六标记 | 实机仍停在紫条后 | v2 的恒等映射 fallback 页（bootstrap_pagetables 第 5 页）在内存窗口较大时已被 V=P 第二个 L2 占用，映射被跳过；而画条洞穴仍无条件经恒等映射访问 FB → 走表失败死循环。v2 已被 v3 取代 |
| postmmu-diag v3 六标记 | **实机六条带全部点亮**（蓝→紫→黄→青→白→橙），panic 屏显完整工作（寄存器/调用帧/pages+free） | MMU 后输出通道彻底打通！panic 本身是探针自伤：FB 块描述符写在内核 GB 的 L2 槽位里，kernel_bootstrap 后期的 arm_vm_page_granular 重新保护扫描把块拆成 L3，派生表项缺 HINT 位 → arm_vm_init.c 断言（ARM_PTE_HINT 不匹配）。已推进到 machine_startup 之后的内核启动线程（vm_page 已计数：pages=0x93b6f free=0x5cb3f） |
| postmmu-diag v4 六标记 | 实机停在紫条后 | 设备内存窗口 2.4GB → bootstrap 8 页全满（V=P 3 L2 + KVA 3 L2 + 2 L1），没有空闲页；"首项为零"扫描误选内核自己的 KVA L2（映射从 entry 57 开始，前 56 项全零）并覆盖 entry 511 的活动映射 → MMU 一开即损坏。v2 紫条冻结同根（误选 V=P L2 #1） |
| postmmu-diag v5 六标记（当前轮） | 已刷入 `vendor_boot_a` 并重启，等实机报告 | FB 块写进内核自己 GB 的 KVA L2 **entry 0**（映像从 entry ~56 开始，前 56 项真空闲；granular 保护扫描只走已映射区域 ≥ segLOWEST，永不触碰）；槽 VA = `0xfffffff000000000` 存入 `vinfo.v_baseaddr`；所有画条/panic 屏显走 TTBR1 + cbz 保护。不需要任何空闲页，不可能损坏活动映射 |

照片已保存在 [实机照片](local-artifacts/macos27-firstboot/handoff/evidence/)；其中最后一张绿条图只代表加载器交接。紫条和自动重启来自后续用户实机报告。部分探针 JSON 仍是打包时的 `hardware_tested=false`，应结合实机报告和 `flash.log` 阅读。

## 设备状态与回退

- 交接时电脑确认设备在 fastboot。设备序列号 `HA227LJ3`，fastboot product `P98300DA2`，活动槽 `a`，bootloader 已解锁。Android 最后确认版本是 `OS4.0.0.7.XAKCN`（Android 16）。`boot_a` 和 `vendor_boot_a` 各 64 MiB，`init_boot_a` 为 8 MiB。设备重新连接后要重新核对。
- 本轮（postmmu-diag v3）已刷入：`boot_a = initboot-history/boot-payload.img`、`init_boot_a = initboot-history/init_boot_a.before-payload.img`（原厂）不变，`vendor_boot_a = postmmu-diag/vendor_boot_a-postmmu-diag.img`（v3，image sha256 `f7cf480a…7354d2`，内核 `92205ea0…f9ece8`，flash.log/reboot.log 在同目录）。本镜像无主动重启：卡住时停在最后一个条带，panic 时屏幕显示文字。
- v1/v2 实机教训（重要）：①洞穴替换位移指令必须重执行——v1 丢了 `mov x0,#0x300000`（CPACR_FPEN_ENABLE），FP 陷阱进 LowExceptionVector（`b .`）死循环；②framebuffer PA 在内核基址之下，V=P 恒等映射不含它，且 bootstrap_pagetables 第 5 页在窗口较大时被 V=P 第二个 L2 占用——依赖恒等映射和固定回退页的方案（v1/v2）都会在紫条后死循环。v3 改用 KVA(TTBR1) 侧 L2 高位空闲槽 + cbz 保护，失败也会继续走。v1/v2 脚本备份为 patch-xnu-postmmu-diag-v1.py.bak / -v2.py.bak。
- 返回已验证的 UniXNU 菜单可用同一个 `boot_a`、原厂 `init_boot_a`，并把 `vendor_boot_a` 换回 `current-stock/vendor_boot_a-exact-fat-probe.img`。恢复 Android 需使用下表的三份原厂备份。恢复前核对哈希及设备身份，不跨槽使用。
- 当前 `vendor_boot_a.img` 备份来自这台平板的活动槽，设备端与主机 SHA-256 一致。ZUX 1.1.04.016 包中的同名文件是早期离线演练输入。两个版本不同。

## 接手需要带哪些文件

以下路径中，`S` 表示工作区下的 `local-artifacts/macos27-firstboot`。尽量保持相对路径。仅继续同一颗内核的探针和打包时，先带第一组；需要改 XNU 或 EFI 源码时，再带第二组。

| 优先级 | 文件或目录 | 用途 |
|---|---|---|
| 必带 | 本文档、`S/handoff/` | 实机截图、SHA-256 清单、两份未提交的源码补丁 |
| 必带 | `local-artifacts/boot_a.stock.img`、`S/initboot-history/init_boot_a.before-payload.img`、`S/current-stock/vendor_boot_a.img` | Android 三分区回退；其中 `vendor_boot_a.img` 也是本机打包底包 |
| 必带 | `S/initboot-history/boot-payload.img`、`S/current-stock/vendor_boot_a-exact-fat-probe.img` | 实机通过的固件与小 FAT 对照。历史 `init_boot_a.payload.img` 可一并带走，便于复现早期对照 |
| 必带 | `S/out/tb375fc/macos-27.3-26C5035r/tb375fc/kernel/kernel.macho` 和同目录 `kernel.json` | 未加探针、严格预链接通过的内核。约 136 MiB；以此文件为起点制作诊断副本 |
| 必带 | `S/current-stock/macos27-fat.img`、`S/payload-staging/kernel.macho.adt`、`S/payload-staging/fatpart.lzma` | 已实机读取的 FAT 模板，包含 EFI 文件、菜单和 ADT。ADT 从本机板级输入生成，私下交接 |
| 必带 | `S/pack-vendor-fat.py`、`S/entry-probe/patch-xnu-entry-probe.py`、`S/no-reset-diag/patch.py` | 分别用于打包、复现入口及重启探针、复现无重启 panic 屏显。打包脚本需要下述 UniXNU 源码布局 |
| 建议带 | `S/entry-probe/`、`S/post-mmu/`、`S/no-reset-diag/`、`S/postmmu-diag/` 内的 `vendor_boot_a-*.img`、同名 JSON 和已有刷写日志 | 对应紫条、MMU 后主动重启、未刷的 panic 屏显、本轮六标记镜像。postmmu-diag 还含本轮全部工具：`patch-xnu-postmmu-diag.py`（六标记+早期页表映射+panic 回退补丁）、`xnu-panic-screen-diag.c`、`make-kernel-lzma.py`、`fat16-replace.py`、`kernel.macho`（已打补丁）与 `kernel.macho.sha256`。大文件中同一份 `readback.lzma` 无需重复搬运 |
| 建议带 | `S/current-stock/live-fdt.dtb`、`S/current-stock/device-digest.txt`、`S/current-stock/vendor_boot_a-macos27.json` | 原厂设备树、设备端回退哈希、完整负载的实机记录 |
| 重编用 | `S/board/`、`local-artifacts/kernel27-rebuild/mt6897/` | 板级 defconfig、设备树、AMFI 栈补丁和板级链接补丁。保留 `board/mt6897` 到 MT6897 源码的链接，或更新 `board/local.toml` |
| 重编用 | `S/out/ipsw/26C5035r/`，至少 `kernelcache.decompressed` | 匹配的 Apple kernelcache；其余文件是已从同一 IPSW 提取的 ADT 和 trust caches |
| 重编用 | `S/uefi-app/{XnuLzPkg,DarwinBootPkg,Conf}/` | 已修改的 EFI 源码，包含 XnuLz 固定布局以及显式加载新版 DarwinBoot 的逻辑 |

在工作区根目录运行 `shasum -a 256 -c local-artifacts/macos27-firstboot/handoff/SHA256SUMS.txt`。如果只复制了部分文件，按清单逐个核对已复制的条目。固件备份、Apple 内核、ADT 与完整启动镜像只作私下交接。无需搬运完整 `out/`、重复回读、旧的 ZUX 离线候选或绑定旧主机的 Python 虚拟环境。

## 源码与复现

- UniXNU 固定在 `0e2fb2bcdf11b104d28b0d4aae4f77a7945e3de5`，放在 `S/upstream/`，初始化递归子模块。DarwinBoot 子模块为 `5243c68ec332a227fe3680cd5da6d5a0e127035c`，XnuPrelink 为 `440589b0c31625f17edf363e24b3c82c51c70bb9`。分别在主仓库及 `kits/XnuPrelink` 下检查并应用 `handoff/unixnu-local.patch`、`handoff/xnuprelink-local.patch`。已有完整本地副本时先查 diff，避免重复应用。
- 板级配置使用 `tb375fc_defconfig`、`macos-27.3-26C5035r`、预链接 crypto provider 和 chained fixups。XNU 源码版本为 `xnu-12377.121.6`，提交 `ac9718fb1af618d5ce8678d0dc6e8a58f252216f`。先用 `unixnu defconfig tb375fc_defconfig -D <board> --out <out>`，再用 `unixnu build kernel --kernelcache <kernelcache.decompressed> -D <board> --out <out>`。已有内核通过严格预链接，`missing={}`、`stubbed={}`；实机观察另行记录。
- 主机已验证 Xcode 26.5、Python 3.12、LLVM/Clang 21.1.8、LLD、mtools、dtc 及 Android Platform-Tools。重编 EFI 时，还要带原来的 Mu_Basecore（`3ae80f514a7edfb6c3a2e6aa419e65f860be6112`）和本地 EDK2 包布局。原入口是 `local-artifacts/kernel27-rebuild/uefi-menu-only-20261110`，其中 `MdePkg` 和 `BaseTools` 链到 `mu-basecore-202511`，`UniXNUPkg` 链到 `platform-overlay-20261110/UniXNUPkg`；换主机要重建绝对符号链接。只复用已编译 EFI 文件时，这部分可暂缓。复现 panic 屏显需要 `UNIXNU_UEFI` 指向含 `FrameBufferSerialPortLib/Font.h` 的 Mu-Silicium 源码（本机为 `local-artifacts/kernel27-rebuild/mu-silicium`）。
- 已验证的交付路线是 `vendor_boot_a` 的 PLATFORM fragment 携带 FAT，随后由 XnuLz 解压并启动新版 DarwinBoot。`boot_a` 自带 ramdisk 未能复现外部配置，`init_boot_a` 的 8 MiB 放不下完整负载。实机通过的大 FAT 为 28 MiB，卷标为 `TB375FCESP`；保留该标签和布局。旧固件中的 DarwinBoot 源码读入上限为 128 MiB，当前内核为 142,688,256 字节，因此外置新版由 XnuLz 显式加载，并按该 EFI 镜像的 handle 获取 loader 协议。
- 只改同尺寸内核时，保持现有 `XnuLz.efi` 与 `fatpart.lzma` 配套，生成带实际解压长度的 LZMA-Alone 流，替换 FAT 中 `/EFI/UniXNU/Payloads/kernel.lzma`，回读并解压比对。内核或 ADT 尺寸变化时，要重建 FAT 模板、重新计算连续簇位置，并同步重编 XnuLz 的 `Layout.h`。最终用 `pack-vendor-fat.py <原厂 vendor_boot_a.img> <FAT> <新镜像>` 从原厂备份打包，确认保留 fragment 内容、DTB 和 bootconfig。候选沿用原厂 AVB 元数据，未重新签名。

## 接下来的单轮诊断

1. **先解决 MMU 后输出。** 确认能在早期页表中建立并验证独立的 framebuffer 映射，或找到能覆盖这些阶段的早期日志通道。现有 framebuffer 的虚拟映射在 `initialize_screen()` 建立，晚于 `arm_init` 开头和首次 `PE_init_platform(FALSE, args)`。蓝条和紫条用的是 MMU 前的地址；不能把画条代码直接搬到 MMU 后。现成 `XNU_BOOT_PROGRESS` 构建也依赖本板还未启用的 UFS / owner-root 诊断路径。
2. **同一镜像保留三个标记。** 分别记录进入 `arm_init`、首次 `PE_init_platform` 返回、即将进入 `machine_startup`，并保留 panic 屏显，取消主动重启。panic 屏显依赖可用的 framebuffer 映射，未见文字也可能是输出不可用。若选择早期映射，需验证物理范围、页属性、有效期和访存权限，避免探针自己触发异常。
3. **验证后只刷一轮诊断镜像。** 对最终内核运行新版 DarwinBoot 的主机 parser；回读 FAT 并校验解压 SHA-256。核对内核尺寸、XnuLz 布局、分区和回退文件后，只替换 `vendor_boot_a`。用户已在本会话要求完整诊断版验证通过后直接刷入。未达到覆盖要求的 panic-only 镜像不占用这轮。若仍无 MMU 后输出，转向早期日志定位，避免继续逐函数刷重启探针。
4. 有了最后一个检查点或 panic 文本后修对应路径。早期内核稳定后，再按存储枚举、APFS 根卷、`launchd`、显示和输入的顺序推进。当前首启镜像没有 macOS 系统卷。
