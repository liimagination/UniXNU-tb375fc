# TB375FC iPadOS 27：macOS 重建执行计划

更新时间：2026-11-10。构建目标是当前 Mac 工作区中的 UniXNU 与 iPadOS 27.0.1 / 24A446 profile。WSL 输出不作为内核、参考内核、配置或打包输入。

## 当前进度

| 阶段 | 状态 | 验收条件 |
|---|---|---|
| Mac/Xcode 环境 | 完成 | Xcode 26.5、iPhoneOS SDK、项目工具可运行 |
| 27.0 native-only 编译 | 完成，但不是启动内核 | 本机编译记录、arm64e Mach-O 和哈希 |
| RELEASE-LTO 符号参考 | 已构建，ABI 待审 | Mac/Xcode 同版本 LTO `MH_EXECUTE` 已生成；隔离 reference 副本排除 67 个无实现的强制导出，不能视作完整 Apple ABI |
| 官方完整 `build kernel` | XNU 已链接 | 本机归档脚本完成；arm64e kernel 具备 chained fixups 和 split-segment v2 relocation |
| 严格 fileset 预链接 | 未通过 | 默认严格模式报告 30 个未映射引用（23 个目标地址），未接受候选 |
| Mac 新启动候选 | 未开始 | kernel、ADT、trust、payload、boot 包含本轮 Mac 产物并通过主机解析/哈希检查 |
| 设备调试通道 | 部分配置 | board 配置 `panic_screen=true`；没有已确认可用的 UART，Advanced Logger/二维码导出仍未接入 |
| 上机早期启动验证 | 待新候选 | 先按可用启动通路验证固件、菜单、payload、DarwinBoot、XNU 入口 |
| iPadOS 27 用户界面 | 未开始 | UFS/root/Data、用户态、显示/触控/GPU 逐阶段完成并确认桌面 |

## 当前已确认的构建缺口

1. Xcode 自带 `ld` 支持 LLVM 21 LTO；不需要搬入 WSL 链接器。
2. RELEASE-LTO reference 在 Mac 上成功链接，但本地 helper 会在隔离的 reference 副本中从 export 文件移除 67 个构建对象未提供的强制导出。它没有作为启动内核；这种处理是否符合 UniXNU 的 comparison kernel 预期仍待审查。
3. 严格 fileset 预链接的 relocation 阶段已通过。失败清单有 30 个未映射引用，归并为 23 个目标地址，分布于 AppleARMPlatform、PMGR、IOGPU、IOHID、Image4 等组件；其中 21 个是原 kernel 的 `__TEXT_EXEC` 函数入口，另有 1 个 `__TEXT,__const` 目标和 1 个 `__DATA,__common` 目标，尚无逐目标审查绑定。
4. 27.0 OS profile 已移除默认 `--allow-missing`。最终预链接必须严格通过；不允许用 stub 或实验性放行冒充通过。
5. 本机 `XNU_KERNEL_CHAINED_FIXUPS=1` 是 fileset layout 所需条件；不设置时 kernel 不含 `LC_SEGMENT_SPLIT_INFO`。本轮完整 Mac build 已用该变量重链。
6. TB375FC 的调试记录显示 8250 UART 虽在设备树中映射，但原系统禁用 UART 日志且平板没有已确认的串口引脚；Advanced Logger/二维码屏幕导出才是记录中的首选，目前尚未集成。调试终端 USB 协议只支持 giulia 后端，不能直接假设适用于 TB375FC。

## 下一步执行顺序

1. **审阅并固化 Mac 配置**：`./unixnu defconfig`、`./unixnu fetch`、`./unixnu status --json`；保存解析后的 OS profile、设备 defconfig、补丁序列、archive plan、XNU/SDK/compiler/kernelcache 哈希。确认本轮实际执行的是 Mac 原生工具。
2. **审查 reference 缺失导出**：核对 67 项记录与公开 XNU 和 Apple kernelcache ABI，确定符合官方文档的 RELEASE-LTO comparison kernel 生成方式；不将裁剪清单说成完整 ABI。
3. **核验 23 个缺失目标**：对照 kernelcache、XNU RELEASE-LTO 和 Mac DEVELOPMENT 内核的机器码与调用方，逐目标建立或拒绝映射；其中 21 个是函数入口。不得只凭地址顺序或不同编译配置下的偏移绑定。
4. **严格预链接**：继续使用 profile 固定的 24A446 kernelcache、根组件、安全初始化器及 Mac reference。报告必须 `mapping_complete=true`、无 missing/stub，并通过 regression policy；否则不生成可启动候选。
5. **生成独立 Mac 候选**：按 UniXNU build package/firmware/payload/bootimg 顺序生成。候选内所有引用文件均记录 SHA-256，生产解析器检查 Mach-O、ADT、trust/cache、FAT/FV/boot header 和分区容量。
6. **准备调试与尽早上机**：先接入或验证屏幕诊断/Advanced Logger QR 路径。候选通过主机验收后，先只读核对设备身份、当前槽位和启动通道；准备可验证的 stock Android 回退。按官方阶段观察 UEFI→UniXNU 菜单→payload→DarwinBoot→XNU entry；每一步保存屏幕/日志和镜像 hash。失败停在阶段边界，不跨阶段改动。
7. **继续到桌面**：XNU 入口后再推进 MT6897 平台初始化、UFS、OS/root/Data 卷、launchd、显示/触控/GPU。桌面出现并核对为 iPadOS 27 后才算达到最终目标。

## 官方路线

- `docs/zh/guide/requirements.md`：macOS 内核使用 Xcode 与 iPhoneOS SDK。
- `docs/zh/guide/build-kernel.md`：`defconfig → fetch/status → build kernel`，源码或 archive 变更需重建。
- `docs/zh/drivers/xnu-prelink.md`：iPadOS 27 先构建 RELEASE-LTO reference；严格模式默认缺失即停止。
- `docs/zh/concepts/prelink.md`：固定原厂 kernelcache、根组件和安全初始化器。
- `docs/zh/porting/bring-up.md`：UEFI、菜单、payload、DarwinBoot、XNU、root、用户态按阶段验收。

## 本机修改记录

- UniXNU iPadOS 27 profile 移除了默认 `--allow-missing`。
- Xcode 26.5 在 Mac 上完成 XNU 与所有所选 archive 构建；`XNU_KERNEL_CHAINED_FIXUPS=1` 后 strict prelink 的 layout/relocation 阶段通过。
- RELEASE-LTO helper 生成 16 MiB reference；隔离副本记录排除 67 个未定义强制导出，正式 ABI 审查未完成。
- strict prelink 拒绝候选：30 个未映射引用、23 个唯一目标（21 个 kernel 函数入口、1 个常量、1 个 common 数据）。原始诊断见 `UniXNU/out/tb375fc/ipados-27.0.1-24A446/tb375fc/kernel/kernel.failed.json`，逐目标地址/区域/引用组件/代码哈希见 `IPADOS27-UNRESOLVED-REBINDINGS.md`；未写入平板。
- Mac development kernel SHA-256：`f1160af6dd3f65dc649e5451b6dc6fb39fbb6dbff8ea35f91eed8b1c96a2f63f`；RELEASE-LTO reference SHA-256：`d7e423a82a2584a7a4b764de762bddcbb96ebbed631068835019627b6adb276e`。
- 未写入平板；未修改只读 Windows 原工作区。
