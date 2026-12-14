# TB375FC macOS 27.3 交接 · 2026-11-16

目标版本为 26C5035r。当前已在实机进入 XNU，挂载 HFSX 诊断根卷。gate-v1 本轮停在 Image4 初始化。桌面路线仍需完整系统卷与持续运行的 launchd。

## 实机证据

- gate-v1 只写入 A 槽的 vendor_boot_a。64 MiB 镜像回读通过，fastboot 确认写入与重启成功。镜像 SHA-256 为 df4e079b93fd9e97bfd25887bc96e35aa8afb4fc5155cae036f802270bc22718。
- 用户确认选择 EFI 后没有回菜单。USB CDC 枚举为 0525:a4a7、tb375fc-xnu-log、/dev/cu.usbmodem14201。旧 AES v3 采集进程抢占串口，本轮输出落在旧文件尾部。已停止旧进程，gate-v1 采集器已打开串口。关键片段另存为 recovered-usb-excerpt.log，原始混合日志保留。
- 本轮日志显示 AES 自测通过并注册，随后挂载 md0 上的 TB375FC_LAUNCHD。此前可见 nonce slot 读取错误、写入返回 30 和 NVRAM 同步缺少控制器。随后出现 `unable to update boot manifest hash: 7`，紧接着是 `unable to initialize magazine: 7`（IOKit.cpp:45）及内核栈。
- 旧 AES v3 的 startup-evidence.log 曾记录 PID 1 进入 ignition_blob 且无返回。gate-v1 本轮没有捕获 gate 事件或 ignition_blob 入口。尚未确认错误 7 的返回域、缺失输入，或为何两轮停止点不同。

## 所需文件

以下以工作区为根。D 指 `local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd`。

- `D/pid1-gate-v1/` 下的 `vendor_boot_a-gate-v1.img`、`verification.json`、`flash.log`、`reboot.log`、`recovered-usb-excerpt.log`。
- 同目录的 `build.py`、`pack.py`、`prelink-command.json`、`xnu-cdc-board-diag.macho` 和 `xnu-cdc-board.map.json`，供重建和调用栈定位。
- `D/pid1-aes-v3/` 下的 `startup-evidence.log`、原始混合 `live.log` 和实验回退镜像 `vendor_boot_a-aes-v3.img`。
- `local-artifacts/macos27-firstboot/current-stock/vendor_boot_a.img` 为原厂 vendor_boot 基线。恢复 Android 时按完整启动分区记录核对 boot_a 和 init_boot_a 的配套原厂镜像。
- `local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/capture.py`、`.tools/venv/bin/python` 和 `.tools/platform-tools/fastboot`。

## 接手顺序

1. 对照 gate-v1 的实际内核与映射表解析 panic 栈，定位打印 boot manifest hash 错误的调用及返回域。检查镜像内实际传给 XNU 的 ADT 和 IOKit 发布后的 /chosen 属性，区分缺失、大小不符、发布过晚，以及上游调用传播。
2. 对照本地 UniXNU 的 `patches/xnu-12377/offline-owner-boot-manifest.patch`。其中的 manifest 发布与验证根卷流程有关。当前 HFSX 根卷是诊断环境，不能据此假定完整根卷的前提已满足。保留真实错误与校验结果。
3. 下次采集先查串口占用，保留唯一采集进程，重启前打开新的日志文件。成功判据依次为本轮版本可识别、Image4 初始化返回、PID 1 越过 ignition，再验证完整系统卷及 WindowServer。
