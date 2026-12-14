# TB375FC macOS 27.3 交接文档（给下一个会话/GPT）

更新：2026-11-12 17:40。接续 `TB375FC-MACOS27-HANDOFF.md`（通用交接）与本文档。目标设备 Lenovo TB375FC / yili（MT6897），目标系统 macOS 27.3 build `26C5035r`（XNU xnu-12377.121.6）。工作区 `/Users/imagination/Documents/Unixnu`。

## 一、当前状态（一句话）

诊断镜像链路已完全打通并验证：六条彩带（蓝→紫→黄→青→白→橙）全部点亮，panic 屏显完整工作（寄存器/调用帧/VM 统计全上屏）。内核已跑过 `arm_init` 全程、进入 `machine_startup → kernel_bootstrap → kernel_bootstrap_thread`，最终在**正常启动后期的 `machine_lockdown` 步骤**里，`arm_vm_page_granular_helper` 的一个 assert（`arm_vm_init.c:1376`，ARM_PTE_HINT 不匹配）触发 BRK 异常 panic。**该 panic 与我们的探针无关（已证明，见下），是移植内核自身的第一个真实断言失败。**

## 二、实机证据链（本会话五轮刷机）

| 版本 | 实机结果 | 结论 |
|---|---|---|
| v1 | 紫条后冻结 | 洞穴丢位移指令 `mov x0,#0x300000`（CPACR_FPEN_ENABLE），FP 陷阱进异常向量 |
| v2 | 紫条后冻结 | fallback 页误选（"首项为零"检查在映射起点非 0 号项的 L2 上误报） |
| v3 | **六条带全亮 + panic 屏显完整** | MMU 后输出通道打通；panic 为 ARM_PTE_HINT 断言 |
| v4 | 紫条后冻结 | 内存窗口 2.4GB → bootstrap 8 页全满，无空闲页；扫描误选内核自己的 L2 并覆盖活动表项 |
| v5 | **六条带全亮 + panic 屏显**（与 v3 的 dump 逐位相同） | v3/v5 槽位不同（L2 entry 511 vs entry 0）但 panic 完全一致 → **断言与探针无关，是内核自身问题** |

### v5 panic 屏幕转写（照片 `handoff/evidence/`，或原始照片）

```
arm_vm_init.c:1376 Assertion failed: !kva_active || (ppte[i] == ARM_PTE_EMPTY) || ((ppte[i] & ARM_PTE_HINT) == (ptmp & ARM_PTE_HINT)) at pc 0xfffffff00c262c88, lr 0xfffffff00bb8a5ac (saved state: 0xfffffff01eb42c9e0)
x0:  0xfffffff00b423c9e0  x1:  0x0690000048ba0083  x2:  0x0000000048ba0000  x3:  0xfffffff029c92000
x4:  0xfffffff00079a001   x5:  0xfffffff0abcff4d8   x6:  0xfffffffa1eb42cf8  x7:  0xfffffff04bc4fa68
x8:  0xfffffff0007eb95c   x9:  0x0000000005b20000   x10: 0x0000000000000000  x11: 0xfffffff007200000
x12: 0x0000000000000010   x13: 0x0000000048ba4000   x14: 0xfffffff007000000  x15: 0x000000000000000d
x16: 0x0000000000000010   x17: 0x0000000048bac2ab   x18: 0x0000000000000000  x19: 0x00000001841ab0000(低清存疑)
x20: 0xfffffff000700060   x21: 0xfffffff00700c000   x22: 0xfffffff0707a0000  x23: 0x47cb0000
x24: 0xfffffff0b8020360   x25: 0xfffffff0071a0000   x26: 0x069000000000383   x27: 0xfffffff0c70f0000
x28: 0xfffffff007220000   fp:  0xfffffff0abcff4db0  lr:  0xfffffff00bb8a5ac  sp:  0xfffffff0abcf4db0
pc:  0xfffffff00c262c88   cpsr: 0x0b040204          esr: 0x000000000b040204  far: 0xfffffff00383cd5c
frames: fffffff00c2633f0 fffffff00c263bd8 fffffff00bb8e874 fffffff00c262c88 fffffff00bb8a638 fffffff00bb88100 fffffff00bb96c84 fffffff00c231b70 fffffff00bb845d0
pages=0x0000000000093b6f free=0x000000000005cb3f
```

（部分寄存器低清照片可能有一位误读，frames/pc/lr/pages/free 高置信。）

### 帧符号解析（已用 llvm-nm 对内核符号表解析完毕）

| 地址 | 符号 |
|---|---|
| pc `0xfffffff00c262c88` | `_arm_vm_page_granular_helper.cold.6+0xc` —— **`brk #0xbffc`（XNU assert 的编译形态：x8 预载断言消息指针 + BRK）** |
| lr `0xfffffff00bb8a5ac` | `_arm_vm_page_granular_helper+0x338` |
| `0xfffffff00c2633f0` | `_sleh_synchronous_sp1`（向量入口） |
| `0xfffffff00c263bd8` | `_sleh_synchronous+0x780` |
| `0xfffffff00bb8e874` | `_fleh_synchronous+0x18` |
| `0xfffffff00bb8a638` | `_update_or_defer_tte+0x48` |
| `0xfffffff00bb88100` | `_arm_vm_prot_finalize+0xa0` |
| `0xfffffff00bb96c84` | `_machine_lockdown+0x20` |
| `0xfffffff00c231b70` | `_thread_handoff_internal.cold.1+0x28` |
| `0xfffffff00bb845d0` | `_cpu_signal_internal+0x7c` |

**调用链**：`cpu_signal_internal → thread_handoff_internal → machine_lockdown → arm_vm_prot_finalize → update_or_defer_tte → arm_vm_page_granular_helper`（assert → BRK → fleh/sleh → panic_trap_to_debugger → panic → 我们的屏显）。`machine_lockdown` 是**正常启动后期的锁定步骤**（kernel_bootstrap 收尾），断言在正常流程中触发。

## 三、为什么断言会触发（分析，供修复参考）

断言位于 `arm_vm_page_granular_helper`（osfmk/arm64/arm_vm_init.c，源码见 `local-artifacts/kernel27-rebuild/out/feeds/xnu-3199e8bc/osfmk/arm64/arm_vm_init.c`，assert 在 1094 行附近）：`arm_vm_prot_finalize`（machine_lockdown 期间的最终保护扫描）重新计算某区间的 L3 表项模板 `ptmp`（含 `ARM_PTE_HINT`，contiguous hint），与现存 `ppte[i]` 的 HINT 位比较。内核自己的 bootstrap 块映射（2MB block，无 HINT）被该扫描拆分成 L3 时，派生表项无 HINT，而 `ptmp` 有 → 断言。

可能根源（按嫌疑排序）：
1. **早期保护阶段与 lockdown 阶段的 HINT 决策不一致**：早期 `arm_vm_page_granular_*`（kva_active=false）写入块映射时未带 hint；lockdown 的 finalize 重新计算时 `use_contiguous_hint` + 范围对齐使其带上 hint。真机 iBoot 环境（AuxKC/EXTRADATA 齐全、DT memory map 完整）可能使两阶段决策一致。注意源码中有 `SecureDTGetProperty(memory_map, "AuxKC")` → 失败则 `noAuxKC` 分支——我们的 DarwinBoot 提供的 DT 可能缺 AuxKC 属性，走了不同路径。
2. `use_contiguous_hint` / `granule` 参数在该调用点的取值（需反汇编 `_arm_vm_prot_finalize+0xa0` 与 `update_or_defer_tte` 的调用参数）。
3. `ARM_PTE_HINT_ENTRIES = 128`（512KB 对齐）相关：窗口/映像布局与真机不同导致 hint 对齐判断不同。

## 四、下一步行动清单（按优先级）

### 路线 A（快路径，推荐先做）：NOP 掉这条 assert 的主路径分支 = RELEASE 等价行为

RELEASE 构建中 assert 整个不存在，扫描会**继续执行 `update_or_defer_tte` 写入带 HINT 的 ptmp**——所以跳过断言 = RELEASE 语义，不是掩盖问题。做法：
1. 在 `granular_helper`（`0xfffffff00bb8a274` 起）主路径里找到**目标为 `0xfffffff00c262c7c`（.cold.6 入口）的 `b.cond` 分支**（扫 `0xbb8a274..0xbb8a700` 范围内 `(w & 0xFF000010) == 0x54000000` 且目标 == 0xc262c7c 的字）。
2. 把该分支 NOP（`0xD503201F`）。
3. 在 `postmmu-diag/patch-xnu-postmmu-diag.py` 的 main() 里加这步字节补丁（一行 `struct.pack_into`），走完整打包流程重刷。

**更省事的替代**：`sleh_synchronous` 对 BRK 异常的处理改为"ELR+=4 后 ERET 跳过"，一次跳过所有 BRK 型 assert（= 全 RELEASE 化）。风险：跳过真正的调试器陷阱；bring-up 阶段可接受。

### 路线 B（根因路径）：内核源码级修复 + 重编译

改 `use_contiguous_hint` 或保护参数使两阶段一致，然后按 `TB375FC-MACOS27-HANDOFF.md` 「源码与复现」节重编内核（unixnu defconfig/build 流程、板级补丁都在）。重编后探针脚本对同布局内核自动 rebase。

### 路线 C：检查 DT 的 AuxKC/EXTRADATA

DarwinBoot 构造的 device tree memory map 若缺 `AuxKC` 属性，arm_vm_init 走 `noAuxKC` 分支。对照真机 iPadOS 的 DT（`current-stock/live-fdt.dtb`）确认属性集合，必要时在 DarwinBoot 里补。

### 后续路线（早期内核稳定后）

按既定顺序：存储枚举 → APFS 根卷（**当前镜像没有 macOS 系统卷**，需要制作/挂载）→ launchd → 显示 → 输入。

## 五、诊断探针机制（已验证可用，勿重做）

- 补丁脚本：`local-artifacts/macos27-firstboot/postmmu-diag/patch-xnu-postmmu-diag.py`（v5）。对**内核副本**打补丁：六条彩带 + panic 屏显 + 无重启。
  - 蓝条=XNU 入口（MMU off）；紫条=MMU 前；黄条=MMU 后经预装映射画条成功；青条=进 arm_init（const_boot_args 已拷贝）；白条=首次 `PE_init_platform(FALSE,args)` 返回；橙条=即将进 `machine_startup`。
  - panic() 与 `panic_trap_to_debugger` 都重定向到屏显渲染器（`xnu-panic-screen-diag.c`，字体独立成块链接）。**第一条 panic 胜出**（最后行 marker 检查），后续 panic 静默 park。
  - cave B2（MMU 前执行）：读 boot args 视频记录 → 填内核 `vinfo`（vc_info 布局）→ 把 FB 2MB WRITECOMB 块描述符写进内核 GB 的 KVA L2 **entry 0**（映像从 entry 56 起，entry 0-55 永久空闲，保护扫描不会碰）；槽 VA=`0xfffffff000000000` 写入 `vinfo.v_baseaddr`。
  - **教训（血泪）**：①洞穴替换位移指令必须重执行（v1 丢 CPACR 值）；②内存窗口 2.4GB 时 bootstrap 8 页全满，勿扫描"空闲页"（v2/v4 误选活动表导致紫条冻结）；③勿把映射放进会被 granular 扫描的槽位（v3 断言）。
- 流程：`cp out/.../kernel.macho <副本>` → `python3 patch-xnu-postmmu-diag.py <副本> --uefi ../kernel27-rebuild/mu-silicium` → `make-kernel-lzma.py <副本> kernel.lzma`（LZMA-Alone props 0x5D/dict 1MiB/真实长度头）→ `fat16-replace.py probe-fat.img --blob kernel.lzma --verify <lzma.sha256>`（FAT16 原地替换，支持 LFN）→ `../pack-vendor-fat.py ../current-stock/vendor_boot_a.img probe-fat.img vendor_boot_a-*.img` → 端到端校验（解析成品取 FAT→读 kernel.lzma→解压比对内核 SHA-256）→ 刷机。
- **注意**：`kernel.lzma` 与 `kernel.macho` 的 SHA-256 不同，别混用；fastboot 发送 64MB 约 205 秒，**必须后台执行**否则超时被杀。

## 六、环境与工具（本机为 Intel Mac，与旧主机不同）

- LLVM 19.1.7 x64：`/Users/imagination/tools/LLVM-19.1.7-macOS-X64/bin`（clang/ld.lld/llvm-nm/llvm-objcopy/llvm-readelf/llvm-mc/llvm-objdump；21.x 只有 ARM64 官方包，本机是 x86）。Xcode 自带 llvm-nm/llvm-objdump 也可用。
- fastboot/adb：`~/.tools/android-sdk/platform-tools`（已在 PATH）。
- 无 brew/mtools/dtc；FAT 操作用自写 `fat16-replace.py`，LZMA 用 Python 标准库。
- 设备：序列号 `HA227LJ3`，product `P98300DA2`，槽 a，已解锁。刷机前核对 `fastboot getvar serialno`。
- 当前 `vendor_boot_a` = v5 镜像（`6943d36b…`）；`boot_a` = `initboot-history/boot-payload.img`；`init_boot_a` = 原厂。回退三件套在 `current-stock/`（SHA256SUMS 校验）。

## 七、关键地址/布局事实（实测+源码实证）

- 内核段 VA 范围：`0xfffffff007004000 .. 0xfffffff00f818000`（span 0x8814000）；运行未滑动（panic pc 与文件符号精确吻合）。
- boot args：`physBase=0x47cb0000`（x23）、`VirtualBase=x22`、`Video.v_baseAddr=+0x28 / v_rowBytes=+0x38 / v_width=+0x40 / v_height=+0x48 / v_depth=+0x50`（均 u64）。
- `start_first_cpu`：x20=args PA 全程存活；x25=`bootstrap_pagetables`（TTBR0 V=P 根）；TTBR1=x25+0x1000；T0SZ_BOOT=25（TTBR 从 L1 走表，L1 index=VA[38:30]）；`set_mmu_ttb` 写 TTBR0；MMU 开启点=cave 校验的 `msr SCTLR_EL1,x0`（0xfffffff00bb94418），AFTER_MMU=+0x20（`mov x0,#0x300000` = CPACR_FPEN_ENABLE）。
- bootstrap 页表 8 页（`BOOTSTRAP_TABLE_SIZE=ARM_PGBYTES*8`）：p0=V=P L1，p1=KVA L1，p2-p7 按需分配 L2（内存窗口 2.4GB → V=P 3 + KVA 3，**8 页全满**）。
- `LowExceptionVectorBase` = `b .`（死循环）；XNU assert 编译为 `x8=消息指针; brk #0xbffc`，经 fleh/sleh → panic。
- KVA L2（内核 GB）映像映射从 entry 56 起；`VM_MIN_KERNEL_ADDRESS=0xFFFFFFFE00000000`（arm64），pmap 分配不会碰内核 GB 低位槽。
- 关键符号：`_arm_init=0xfffffff00c261860`、`_PE_init_platform=0xfffffff00c1ea438`、`_machine_startup=0xfffffff00bb96c08`、`_vinfo=0xfffffff00c93b008`、`_panic=0xfffffff00c223b08`、`_panic_trap_to_debugger=0xfffffff00b976498`、`_bootstrap_pagetables=0xfffffff007ddb000`、`_const_boot_args=0xfffffff007dd9370`。
- 初始化顺序（startup.c）：arm_init → machine_startup → kernel_bootstrap → kernel_bootstrap_thread（`initialize_screen` 在 startup.c:822，晚于本 panic 的 machine_lockdown）。

## 八、文件清单（本会话产出，全在 `local-artifacts/macos27-firstboot/postmmu-diag/`）

- `patch-xnu-postmmu-diag.py`（v5 当前版）+ `-v1/-v2/-v4.py.bak`（历史）
- `xnu-panic-screen-diag.c`（panic 渲染器，含 const_boot_args 回退 + 外置字体开关）
- `make-kernel-lzma.py`、`fat16-replace.py`
- `kernel.macho`（v5 已打补丁内核，SHA-256 见 `kernel.macho.sha256`）、`kernel.lzma`、`probe-fat.img`
- `vendor_boot_a-postmmu-diag.img`（v5，`6943d36b…`）+ `pack-v5.json`
- `flash.log` / `reboot.log`
- 上游探针脚本：`upstream/scripts/patch-xnu-entry-probe.py`、`xnu-panic-screen.c`、`probe-darwinboot-xnu.py`（QEMU 全量 harness）

## 九、给 GPT 的第一行动建议

1. 先做**路线 A 的第 1-3 步**（NOP 掉 granular_helper 里跳向 0xc262c7c 的 b.cond），重打包重刷——预期看到：不再 panic，boot 继续走到下一个断言/失败点（panic 屏显会告诉你），或直接跑得更远。
2. 同时/之后用路线 B/C 修根因。
3. 每次刷机前：核对设备序列号；每次打包后：跑端到端校验；每次实机后：把照片/panic 文字转写进本文档的实机证据链表格，更新 flash.log。

## 十、接手复核（2026-11-12）

- 已核对 v5 镜像 SHA-256 为 `6943d36b55023286d1e311c1cbcb7ce1dc436080ad7b4a979b3f49a98ca43896`。直接从该内核 collection 的 `com.apple.kernel` 成员确认 `0xfffffff00c262c88` 是 `brk #0xbffc`。
- 交接中「新 PTE 要加 HINT」的推测需要修正。对照片帧 `_arm_vm_prot_finalize+0xa0` 反汇编，其前一条调用进入 `arm_vm_page_granular_prot`，第七个参数 `w6=1`，即仅 `ARM64_GRANULE_ALLOW_BLOCK`。该调用不会给新 L3 模板加 HINT。若该帧对应触发断言的调用，更可能是旧映射带 HINT，而 finalize 试图清除。两个探针映射位置上的一致结果提高了可信度，但单靠两个结果无法排除共同的探针影响。
- 本轮保留断言及原有页表保护逻辑，使用 XNU 已支持的 `use_contiguous_hint=0` 作为对照。候选在 `local-artifacts/macos27-firstboot/postmmu-diag/no-hint/`。整包回读证实 v5 内核、阶段探针、DarwinBoot 和内层 FAT 模板不变，重编的 XnuLz 增加该参数。原 v5 保留用于回退。

## 十一、关闭 HINT 后的实机结果（2026-11-12）

- 新照片显示 `CPU configuration in device tree is invalid @AppleARMCPU.cpp:111`。原来的 `ARM_PTE_HINT` 断言这次未出现，启动走到 CPU 驱动匹配之后。照片保存在 `local-artifacts/macos27-firstboot/handoff/evidence/applearmcpu-panic.png`。
- 从已预链接 collection 读取元数据，`com.apple.driver.AppleARMPlatform` 的 `AppleARMCPU` personality 会在 `IOPlatformDevice` 上按名称 `cpu` 匹配。TB375FC 的构建已链接 `ArmCpu` 和 `ArmDTPlatform`。ArmCpu 默认只匹配启动核，其他核的启动需要显式 `smp=1`。
- 新对照使用隔离的 XnuPrelink 副本，只从 AppleARMPlatform 移除 AppleARMCPU personality，保留该组件和其他匹配规则。严格预链接仍为零未解析引用、零 stub。将实机 v5 探针字节移植到校验过的同一位置，确认可执行代码逐字节相同。保留 `use_contiguous_hint=0`。成品及验证记录在 `local-artifacts/macos27-firstboot/postmmu-diag/cpu-match/verified/`。

## 十二、GIC 设备树遗漏修复（2026-11-12）

最新 late-blocks 实机照片显示第一块青色标记，确认到达 PE_init_iokit 调用前。未见第二/第三块，不能据此锁定具体停点。整包回读发现实际 ADT 的 /arm-io 为空，缺少 ArmCpu::mapGic 强制要求的 /arm-io/intc。SoC DTSI 有 GIC 节点但没有 unixnu,adt-name，导致 ADT 导出遗漏。已根据编译 FDT 补节点，并与当前设备 live-fdt.dtb 核验地址；只修改 /arm-io/ranges 与 /arm-io/intc，保留内核和所有 EFI。候选及详细证据在 `local-artifacts/macos27-firstboot/postmmu-diag/gic-adt-fix/README.md`。成品 SHA-256 `bfc3fdf010e313fafcadd6b20f6ad6f34c9d76cc916739446cfcd032a3fad386`。整包回读通过，实机结果待照片确认。
