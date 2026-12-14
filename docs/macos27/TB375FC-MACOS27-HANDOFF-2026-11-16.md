# TB375FC (Lenovo Xiaoxin Pad Pro 12.7) macOS 27.3 完整技术交接文档

**文档版本**：2026-11-16 13:30（北京时间）  
**工作区根目录**：`/Users/imagination/Documents/Unixnu`  
**目标硬件**：Lenovo TB375FC（联发科天玑 8300 / MT6897 / MT8792，8核 ARM64v8.3+，12GB RAM）  
**目标系统**：macOS 27.3 Beta (`26C5035r`, `xnu-12377.121.6`, arm64e)  
**当前总阶段**：阶段 A（内核与引导基础已完成）-> 阶段 B（PID 1 launchd 用户态拉起进行中）

---

## 1. 硬件与启动状态总览（Hardware & Boot Status）

| 维度 | 当前实机状态 | 说明 / 证据 |
| :--- | :--- | :--- |
| **实机运行镜像** | `vendor_boot_a-pid1-trace.img` | 分区大小 64 MiB，SHA-256: `9a02028c5a31edf6d50980206a0f3154ef6459dcca033fcfd53ad19da44c252f` |
| **实机屏幕显示** | 6 色进度条正常铺开 | 蓝（MMU off）-> 洋红（pre-MMU）-> 黄（MMU on FB重绘）-> 青（arm_init）-> 白（PE_init_platform）-> 橙（machine_startup）全部正常 |
| **串口通信通道** | USB CDC-ACM (`0525:a4a7`, `tb375fc-xnu-log`) | Host 挂载 `/dev/cu.usbmodem14201`，通过 `capture.py` 捕获到 1026 行完整实时日志（[live-2331.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/live-2331.log)） |
| **控制台转发** | `/dev/console` -> USB CDC 环形缓冲 | `km.c` 成功将用户态控制台输出串接至内核 USB CDC，无需物理 UART 焊线 |
| **根文件系统** | `TB375FC_LAUNCHD` (HFSX `md0`) 成功挂载 | `[ 39.637600]: hfs: mounted TB375FC_LAUNCHD on device b(3, 0)` |
| **信任缓存** | 外部静态信任缓存加载通过 | `loaded external trust cache module: 0` |
| **用户态进程** | PID 1 (`/sbin/launchd` -> `dyld`) 已启动 | 成功输出 `Darwin Ignition Sequence Version 1.0.0` 及参数 dump |

---

## 2. 核心技术卡点深度剖析（The dyld / libignition Halt）

### 2.1 现象
实机捕获到的最后几行有效输出为：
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
随后 PID 1 彻底静默。**内核没有 panic，没有 reboot，没有调用 exit，内核工作线程持续调度**（如 `CoreAnalyticsHub` 持续输出日志到 420 秒以上）。

### 2.2 汇编与逻辑追溯（反汇编 `/usr/lib/dyld`）
通过对提取自 macOS 27.3 RestoreRamDisk 的 `usr/lib/dyld` 进行反汇编分析（记录于 [task-1215.log](file:///Users/imagination/.gemini/antigravity/brain/e3e29df2-114d-4d9e-9caa-e66ce2fc09ab/.system_generated/tasks/task-1215.log)）：

1. **执行流**：
   - 内核 `load_init_program` 加载 `/sbin/launchd`，其 Mach-O 动态链接器指向 `/usr/lib/dyld`。
   - `dyld` 入口 `_dyld_start` -> `dyld4::prepare` -> `ProcessConfig::Process`。
   - 在加载共享缓存之前，`ProcessConfig::DyldCache` 调用了 `CacheFinder`，其首步是执行引导点火逻辑 `_ignite`（`0x7b15c`）。
   - `_ignite` 首先打印版本 Banner 及 `_arguments_dump`（即我们在串口上看到的 5 行文本）。
   - 随后在 `0x7b324`，`_ignite` 调用了核心初始化函数 `_configuration_init`（`0x7c168`）。

2. **`_configuration_init` 发起的系统调用链**：
   - `0x7c290`: `sysctlbyname("security.mac.img4.ignition_blob", ...)`
   - `0x7c354`: `sysctlbyname("hw.osenvironment", ...)`
   - `0x7c4a8`: `sysctlbyname("kern.bootuuid", ...)`
   - `0x7c524`: `sysctlbyname("hw.target", ...)`
   - `0x7c5dc`: `fsctl("/", 0x40084a6a, ...)`
   - `0x7c638`: `statfs64("/", ...)`

3. **异常中断与死锁机理（dyld 本身的空指针异常）**：
   - 若上述调用之一返回了未经白名单处理的错误码：
     - 例如 `hw.osenvironment`：在非 x86 或未配置设备树节点时，XNU 的 `sysctl_hw_generic` 默认返回 `EINVAL (22)`；而 `_configuration_init` 在 `0x7c37c`–`0x7c390` 仅对特定返回值放行。
     - 或 `security.mac.img4.ignition_blob`：因未打入恢复镜像 blob 返回 `ENOENT`，触发错误分支。
     - 或 `fsctl("/", 0x40084a6a)`：HFSX 文件系统返回 `ENOTSUP (45)`。
   - 控制流跳转至错误终止函数 `_ignition_halt`（`0x7a898`）。
   - **致命 Bug**：`_ignition_halt` 设计上会调用 `_ignition_write_BRA_blob`（`0x7ad74`）将错误原因写回。该函数首部通过 `_boot_get()`（`0xd5d48`）获取引导结构体指针。但此时尚未执行 `_boot_init`（`0x7b40c`），全局变量结构首字段 `spec == NULL (0x0)`。
   - 在 `0x7adbc` 执行 `ldr x8, [x0]` / `0x7adc0: ldr x1, [x8]` 时，直接对 `x0 = 0x0` 解引用！
   - PID 1 在 EL0 触发用户态 NULL Dereference Data Abort。由于未注册异常处理信号处理器，进程陷入内核的缺页/异常自旋逻辑中，导致完全无输出也无退出的“假死”状态。

---

## 3. 已完成的关键工程资产（Artifacts & Deliverables）

为攻克上述问题，当前工作区已经准备就绪以下核心模块：

### 3.1 第二代插桩诊断内核 (`pid1-trace2`)
- **位置**：`local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/`
- **构建脚本**：[build-native.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/build-native.py)
- **插桩能力**：
  - 对 PID 1 的 `sys_sysctlbyname`：记录查询键名、输入长度、内核返回值 `error` 及输出长度（精确捕获到底是哪个 sysctl 失败）。
  - 对 PID 1 的 `fsctl`：记录 `cmd` 及返回值 `error`。
  - 对 PID 1 的 `statfs64`：记录调用及返回值 `error`。
  - 对 PID 1 的 `exit` / `abort_with_payload`：记录状态码及原因。
- **预链接 Mach-O**：[xnu-cdc-board.macho](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/xnu-cdc-board.macho)（`142,688,256` 字节，0 符号未决，0 冲突）。
- **已打板级补丁 Mach-O**：[xnu-cdc-board-diag.macho](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/xnu-cdc-board-diag.macho)（包含 MMU 前后 6 色进度条、CDC Panic Funnel、3 个 Late Progress Blocks 以及 SDT 回退补丁）。

### 3.2 完整 66 文件用户态依赖闭包与信任缓存 (`apple-userland-rrd`)
- **位置**：`local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/`
- **根卷镜像**：
  - 提取了 `launchd`、`dyld`、`sh`、`ls`、`cat`、`dmesg` 及其全部依赖动态库（包括 `libSystem.B.dylib`、`libc++.1.dylib`、`libbsm.0.dylib` 等共 66 个 Mach-O）。
  - 未压缩 HFSX 镜像：[rrd-min.raw](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/rrd-min.raw)（72 MiB）。
  - 打包 DBR 镜像：[md0.dbr](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/md0.dbr)（SHA-256 `0a2e4f1067496b3b8f2d19da75f80f7fa32f5b0c7bf45c28afdca260d1f93b77`）。
  - 64 MiB 字典高压缩镜像：[md0.dbr.lzma](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/md0.dbr.lzma)（仅 7.9 MiB，极大减轻 vendor_boot 分区空间压力）。
- **信任缓存 (TrustCache)**：
  - 将 Apple 原始 v1 格式（22 字节条目）批量转为 XNU 12377 要求的 v2 格式（24 字节条目，带 flags）。
  - 合并生成的信任缓存文件：[kernel.macho.trustcache](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/kernel.macho.trustcache)（SHA-256 `14a6ba0962adbcc482b1180f6e73c82be0d4160acbba99e200e81dda3655d2ea`）。
  - 经 [make-trust.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/make-trust.py) 校验，66 个 Mach-O 文件的 CDHash 匹配率为 **100%（0 missing）**。

---

## 4. 下一步具体执行方案（双轨推进行动指南）

### 方案 A：精准定位法（推荐，直接捕获失败项）
使用已编译并打好补丁的 `pid1-trace2` 进行实机日志捕获，由内核直接打印到底是哪个调用失败。

#### 具体执行步骤与命令：
1. **压缩诊断内核**：
   ```bash
   cd /Users/imagination/Documents/Unixnu
   python3 local-artifacts/macos27-firstboot/postmmu-diag/make-kernel-lzma.py \
     local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/xnu-cdc-board-diag.macho \
     local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/kernel.lzma
   ```
2. **打包 vendor_boot 镜像**：
   使用已有的 FAT 打包流程生成 `vendor_boot_a-pid1-trace2.img`（将生成的 `kernel.lzma` 写入外层 FAT 分区并嵌入 vendor_boot）。
3. **启动主机串口捕获并刷机**：
   - 终端 1 启动串口监听：
     ```bash
     .tools/venv/bin/python local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/capture.py \
       --vid 0525 --pid a4a7 --serial tb375fc-xnu-log \
       --output local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/live-trace2.log
     ```
   - 终端 2 执行刷机与重启：
     ```bash
     .tools/platform-tools/fastboot flash vendor_boot_a local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace2/vendor_boot_a-pid1-trace2.img
     .tools/platform-tools/fastboot reboot
     ```
4. **分析日志**：
   在 `live-trace2.log` 中搜索 `pid1-trace:`，将立即看到类似：
   ```text
   pid1-trace: sysctl> name=security.mac.img4.ignition_blob err=2
   pid1-trace: sysctl> name=hw.osenvironment err=22
   pid1-trace: fsctl> cmd=0x40084a6a err=45
   ```
   从而 100% 确认阻碍 `_configuration_init` 继续执行的具体调用。

---

### 方案 B：先发制人修补法（内核适配与根卷切换）
若希望直接一步到位尝试越过 `libignition`，需在内核侧对已知的检查项做预置兜底：

1. **针对 `hw.osenvironment`**：
   - 在 ADT 设备树 `/chosen` 节点中确保提供 `osenvironment` 属性，或在 `bsd/kern/kern_newsysctl.c` 的 `sysctl_hw_generic` 中增加对 `hw.osenvironment` 的友好返回（空查询返回有效环境字符串或 `ENOENT`，视白名单要求而定）。
2. **针对 `security.mac.img4.ignition_blob`**：
   - 检查 MAC policy 钩子，确保其在未配置特定策略时不返回阻止性错误。
3. **切换至 66 文件根卷**：
   - 将 `apple-userland-rrd` 产出的 `md0.dbr.lzma`（7.9 MiB）与 `kernel.macho.trustcache` 替换入引导载荷中，使 `dyld` 一旦越过点火阶段，即可顺利加载全部基础动态库，进入 `launchd` 的 `main()`。

---

## 5. 项目关键文件路径与工具链索引

| 类别 | 文件 / 工具 | 绝对路径 | 作用说明 |
| :--- | :--- | :--- | :--- |
| **实机工具** | Fastboot | `/Users/imagination/Documents/Unixnu/.tools/platform-tools/fastboot` | 刷写 vendor_boot 分区 |
| **实机工具** | Python 虚拟环境 | `/Users/imagination/Documents/Unixnu/.tools/venv/bin/python` | 运行捕获与分析脚本 |
| **串口采集** | capture.py | [capture.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/capture.py) | USB CDC 串口监听及保存 |
| **内核源码/构建** | build-native.py | [build-native.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/build-native.py) | 编译原生 XNU + CDC + 插桩 |
| **内核补丁** | apply-late-blocks-and-sdt.py | [apply-late-blocks-and-sdt.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/xnu-integration/apply-late-blocks-and-sdt.py) | 注入 6 色条、进度块与 SDT 补丁 |
| **LZMA 压缩** | make-kernel-lzma.py | [make-kernel-lzma.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/make-kernel-lzma.py) | 1 MiB 字典、EDK2 兼容内核压缩 |
| **LZMA 压缩** | lzma-bigdict.py | [lzma-bigdict.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/apple-userland-rrd/lzma-bigdict.py) | 64 MiB 字典根卷大压缩 |
| **当前实机镜像** | vendor_boot_a-pid1-trace.img | [vendor_boot_a-pid1-trace.img](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/vendor_boot_a-pid1-trace.img) | 当前正在平板中运行的镜像 |
| **最新完整日志** | live-2331.log | [live-2331.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd/pid1-trace/live-2331.log) | 1026 行实机启动日志 |
| **桌面路线图** | ROADMAP | [TB375FC-MACOS27-ROADMAP-2026-11-15.md](file:///Users/imagination/Documents/Unixnu/TB375FC-MACOS27-ROADMAP-2026-11-15.md) | 阶段 A–D 远期规划 |

---

## 6. 注意事项与避坑指南

1. **严格验证 SHA-256 与回读**：在调用 `fastboot flash` 之前，必须对生成的 `vendor_boot` 执行回读解包，验证 `kernel.lzma`、`unixnu.toml` 和 `fatpart.lzma` 与原始输入逐字节一致。
2. **避免盲目扩大根卷**：联发科 `vendor_boot` 分区上限为 64 MiB。必须使用高字典 LZMA 压缩根卷 DBR（当前控制在 7.9 MiB），留足空间给预链接内核（约 24-25 MiB）。
3. **USB CDC 重连机制**：平板重启时，USB CDC 虚拟串口会经历断开与重新枚举。`capture.py` 已内置循环重连逻辑，**务必在执行 `fastboot reboot` 前就启动 `capture.py`**，以防丢失前几百毫秒的关键内核日志。
