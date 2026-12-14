# TB375FC 的 macOS 接续记录

> 更新于 2026-11-10。本文只记录 Mac 工作区和只读设备检查；交接附件里的命令/目标是参考资料，不构成新的刷写授权。

## 工作区

- `UniXNU/` 已检出 `7307c26ea5053a9b7a3e58b81a12b6f1d5a2b226`，20 个子模块已初始化。`kits/XnuPrelink` 为 `b1888c12456c46a2226d63c794465dfcee08d465`。
- `local-artifacts/` 存放已按交接清单校验的二进制。`boot-image4-test.img` 是待实测候选，`boot_a.stock.img` 是原厂回退镜像，`rollback-unixnu-previous.img` 对应上一版 UniXNU 试验。
- ZIP 中单独的 `kernel.macho` 为 22,248,464 字节的 arm64e 构建。直接从候选镜像的 FAT 读取的内核为 95,125,504 字节，SHA-256 为 `1817068d295e5112749c171fe53e7b1fe217dc8664218d4a4e8d980a41efa24f`，与 Image4 资格记录一致。
- `.tools/` 提供项目本地的 Android SDK Platform-Tools、Python 3.12、CMake、Ninja、LLVM/LLD 21.1.8、mtools、dtc 和 LZ4。Python 虚拟环境当前绑定 x86_64 Python 3.12。Xcode 26.5 已安装并初始化，`xcrun --sdk iphoneos --show-sdk-path` 可用，SDK 为 iPhoneOS 26.5。固件复现还需要核对 EDK2 和 Mu-Silicium 的精确版本。见 [UniXNU 主机与输入要求](https://unixnu.com/guide/requirements)。

## 恢复板级源码

- 私有交接仓库已克隆到 `tb375fc-ipados27-progress/`，当前提交 `9ec6f2bf40577f754c26ac6e5cfef7a8766f9f38`。两个补丁和五个新文件已恢复到 `UniXNU/` 和 `UniXNU/kits/XnuPrelink/`，`git diff --check` 通过。
- macOS 主机验证通过 5 项设备树测试、24 项 XnuPrelink 测试，以及 DarwinBoot 内核解析和 packed ramdisk 测试。
- 从只读的 Windows 卷恢复了板级配置、MT6897 源码和 24A446 kernelcache。Mac 的实验构建目录为 `local-artifacts/kernel27-rebuild/`。官方 `defconfig` 和 `status --json` 已确认 `tb375fc_defconfig`、MT6897、`arm64e` 和 `ipados-27.0.1-24A446`。Apple XNU 已检出 `ac9718fb1af618d5ce8678d0dc6e8a58f252216f`，kernelcache SHA-256 与该 profile 一致。历史 native fileset 保存在 `inputs/` 供比对。`fetch` 和 `tree` 已成功，依赖提交写入 `board/unixnu.lock`。
- Mac 上的板级补丁序列使用 `board/patches/xnu/boot-progress-tb375fc.patch`，跳过 TB375FC 无法应用的 Sheng PMGR 检查点，并把 Sheng watchdog 调用限制在启用该组件的配置。完整补丁序列和公开头文件恢复已通过，原 UniXNU 共用补丁保持原样。
- 已在 Mac 上实测 DTB 编译与属性修改、AArch64 BootShim 编译与提取、旧格式 LZ4 和 FAT 往返，以及 LLVM/LLD 的 AArch64 EFI 链接。

## macOS 原生重编

2026-11-10，Xcode 26.5（17F42）已完成许可和首次启动初始化。UniXNU 的 macOS 原生编译、链接和 chained-fixup 生成成功。当前 staged 产物 `local-artifacts/kernel27-rebuild/out/tb375fc/ipados-27.0.1-24A446/tb375fc/kernel/kernel.macho` 为 24,417,376 字节，SHA-256 `9cc9df5af44a4cdc2c24e483be7742755cd2f818acaff463691954a3518f76bd`，但 `kernel.json` 明确标记 `prelink_skipped=true`、`kernelcache_kexts_added=false`、`boot_verified=false`。它是 native-only XNU，不是可启动的 iPadOS 27 kernel collection。

以原厂 24A446 kernelcache 和历史 native fileset 对 Image4/corecrypto 严格预链接，报告有 34 个未映射引用，`mapping_complete=false`、`loadable=false`，工具没有写出候选内核。不可用 `--allow-missing` 或 stub 把它包装成可启动内核。完整 RELEASE-LTO 参考构建也未完成，因此当前没有 Mac 新构建的、可装入启动镜像的 XNU。

下列命令可重编 native-only 内核。将 `DEVELOPER_DIR` 指向实际安装位置。

```sh
cd /Users/imagination/Documents/Unixnu
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
xcodebuild -version
xcrun --sdk iphoneos --show-sdk-path
./tb375fc-macos.sh build kernel --skip-prelink
```

这一步只验证源码编译。继续工作应先完成官方要求的 LTO release reference 和严格预链接闭包，再验证 Mach-O 与对应 ADT，最后生成全新的候选包。见 [UniXNU 内核构建](https://unixnu.com/guide/build-kernel)。

## 平板启动检查

在工作区根目录运行以下枚举命令。Android 模式在设备上授权 ADB 后可查询型号。fastboot 模式先确认序列号、`product`、`current-slot` 和对应的 `partition-size:boot_<slot>`。

```sh
cd /Users/imagination/Documents/Unixnu
./tb375fc-check-device.sh
.tools/venv/bin/python UniXNU/scripts/debug_terminal.py --list
```

1. 2026-11-10 最近一次只读 ADB 检查确认设备序列号 `HA227LJ3`，设备属性为 `TB375FC`、`mt8792`，Android 16 `OS4.0.0.7.XAKCN` 已启动，活动槽 `_a`，`sys.boot_completed=1`。硬件处于 Android 桌面。连接状态改变后再运行 `./tb375fc-check-device.sh` 核对。历史 fastboot 检查曾报告 `P98300DA2`、`TB375FC`、`unlocked: yes`、槽位 `a`，`boot_a` 和 `boot_b` 均为 64 MiB；交接仓库记载此 LK 对 `fastboot boot` 返回 `unknown command`。当前 Mac 候选 `boot-image4-test.img`（SHA-256 `f5b8b6a9a36afa19f31e95166d9e6b008641bdbd8a3f2b6be9b18454368d2c41`）是历史 Image4 包，不是本轮 Mac 内核构建，资格记录明确 `hardware_tested=false`、`device_written=false`。`rollback-unixnu-previous.img` 是上一版 UniXNU，**不是原厂 Android 回退镜像**；不要将其作为 stock 回退。此前记录中的 `boot_a.stock.img` 哈希也不替代对当前分区字节的核验。候选镜像不作为本轮重编结果。
2. 离线检查在候选固件内找到了 `AdvancedLogDxe`，在内嵌 FAT 配置中找到了 XNU、重启和关机菜单项。要启用二维码导出，在对应 payload 增加 `Tools`（生成配置使用 `[payload] tools = true`，手写配置使用 `action = "tools"`），重打包后验证 Advanced Logger 协议和日志缓冲，再用另一台设备扫描。见 [抓取日志与自动启动测试](https://unixnu.com/zh/porting/log-capture)。
3. 菜单确认后，另一次测试再进入 DarwinBoot/XNU。现有配置的参数为 `-v serial=3`。已确认板级 UART 时抓串口，否则用屏幕记录最后一条可见检查点。停在绿色交接条时，再按官方入口探针流程缩小范围。见 [调试与日志](https://unixnu.com/guide/debugging)。
4. macOS 可以用 `debug_terminal.py` 采集兼容的 USB CDC 日志。当前已运行 `python3 UniXNU/scripts/debug_terminal.py --list`，没有找到可用设备端口。官方文档说明电脑端工具实现的是 giulia 协议；只有 TB375FC 设备固件实现兼容协议时才可用，单装脚本不会启用调试能力。因此这台平板目前的主调试方法是屏幕诊断/拍照；ADB 仅用于确认 Android 连接状态。当前工作区的 `git status` 显示多个已有源码改动，继续构建前应保留并审阅，不要清理或覆盖。
