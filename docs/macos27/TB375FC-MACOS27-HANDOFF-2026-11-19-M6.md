# TB375FC macOS 27.3 交接记录 M6

日期：2026-11-19（Asia/Shanghai）

## 当前目标

在 Lenovo TB375FC（MT6897）上启动 macOS 27.3，并最终进入桌面。当前已能进入 macOS Recovery/Aqua 启动阶段。M5-v14 的启动记录显示系统拉起过 WindowServer，但 WindowServer 因缺少合适的 Metal 设备而退出，尚未到桌面。

## 本轮实机操作

平板进入 fastboot 后，主机识别到序列号 `HA227LJ3`。只读核对结果如下：

- product：`P98300DA2`
- 当前槽：`a`
- `vendor_boot_a` 容量：`0x4000000`（64 MiB）
- 写入镜像：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/vendor_boot_a-m5-cpu-vulkan-trial.img`
- 镜像大小：64 MiB
- SHA-256：`5693a93abaf9f810a8f76f648c4b0508425d1585bfb61297a1d3b46a98e8db66`
- 回退镜像 M5-v14：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m5-v14/vendor_boot_a-va47-m5-v14.img`
- 回退镜像 SHA-256：`17ac95ece69f69e7c3e1bb63b9c615f402138bde129cb3c8f0999884fbaca742`

刷写命令完成，`vendor_boot_a` 写入和 fastboot reboot 均返回 `OKAY`。刷写日志在 `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/flash-20261119.log`。

该镜像是 SwiftShader CPU Vulkan 运行时诊断版，包含 SwiftShader 和一个独立的 ARM64 测试程序。它验证软件 Vulkan 是否可初始化、渲染，并通过 IOSurface 在进程间共享结果。它不是完整桌面修复版，也不会自行替换或接通 WindowServer 的 Metal 后端。

## 实时日志

主机 CDC 采集脚本已启动，按 USB 身份匹配 `VID 0525 / PID a4a7 / serial tb375fc-xnu-log`，支持设备重新枚举后继续采集。当前文件为：

- 原始日志：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/cdc-20261119-170518.log`
- 采集状态：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/cdc-20261119-170518.status`

截至交接时原始日志为 0 字节，状态仍显示等待 CDC-ACM。最新主机检查没有发现 fastboot 设备，也没有看到匹配的 USB CDC 端口。刷写和重启成功不能证明新系统已完整启动。下一轮应先查看屏幕并确认平板是否仍在启动、是否重启、是否进入 fastboot，然后检查上述采集状态和日志文件大小。

## 已验证的完整系统卷准备

已下载并验证 Apple 26C5035r 对应的三个原始 APFS 镜像，SHA 与授权策略吻合，全部镜像块均通过主机侧校验：

| 卷 | UUID | 大小 |
|---|---|---:|
| OS | `84581E99-85BE-4957-AC53-2947E887B3E4` | 14,493,417,472 B |
| SystemOS | `6678E466-2F88-4C56-9408-DC7361BAA0BA` | 2,917,138,432 B |
| App | `F2AEA010-C8EB-4AF8-92A9-4B90781CD668` | 54,525,952 B |

SHNGROOT v2 桌面布局已由上游 C 解析器接受。解析器还拒绝了错误校验和及重新签名的重叠布局。三组分离式块哈希表约 130 MiB，ShengUfs 缓存方案估算的有线内存约 9.2 MiB。布局和策略文件位于 `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/desktop-root/`。

拟用 LUN2 userdata 已有 GPT 范围证据。桌面数据区从 LBA `49914112` 起，需要约 16.39 GiB，位于此前保留的 userdata 范围。当前没有证据表明这些桌面卷或布局已写入平板 userdata，也没有从设备读回验证。切勿把主机上的布局通过 fastboot 写到 userdata。数据卷的设备端写入需要单独准备、核对范围并取得用户明确确认。

## 下一步

1. 确认平板当前屏幕和启动状态。等待 USB CDC 枚举，读取原始日志，定位 CPU Vulkan 测试程序是否启动以及是否输出成功或失败结果。
2. 如果设备进入 fastboot，先读取 product、活动槽和 `vendor_boot_a` 分区大小，再对当前活动槽镜像做 SHA-256 回读。若启动失败，可按既有授权刷回 M5-v14 回退镜像。
3. 根据实机日志修复本轮所测软件 Vulkan 初始化或 IOSurface 跨进程共享问题。
4. 单独推进 WindowServer 到 CPU 软件 Metal/Vulkan 的设备和渲染服务适配。WindowServer 当前因没有合适 Metal 设备退出，这是进入桌面的主要已知卡点。
5. 把已验证的 OS、SystemOS、App 三卷布局接入 TB375FC UFS 驱动的只读、签名校验挂载路径。完成内核构建、静态验证和分区范围核查后，再决定是否进行 userdata 写入。
6. 只有看到 WindowServer 持续运行并呈现可交互桌面，才能判定目标完成。

## 本轮证据文件

- 刷写记录：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/flash-20261119.log`
- 镜像和打包校验：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/readback.log`
- 镜像参数：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/cpu-vulkan/board-trial-37mib/verification.json`
- 桌面布局校验：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/desktop-root/layout-check.log`
- 上游解析器检查：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/desktop-root/upstream-parser-check.log`
- 前轮 M5-v14 实时启动日志：`local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m5-v14-live.log`

## 交接结论

本轮确认的是已审计的 64 MiB `vendor_boot_a` 测试镜像成功写入且设备接受了重启请求。新一轮实机启动结果和 CDC 日志仍待取得。离桌面还有软件图形后端接入与完整 macOS 系统卷部署、挂载等工作，不能把 Recovery/Aqua 启动或本轮镜像刷写当作已进入 macOS 桌面。
