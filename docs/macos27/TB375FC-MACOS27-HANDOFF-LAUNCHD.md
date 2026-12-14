# TB375FC macOS 27.3 交接

当前实机版本为 gate-v2-lzfix，目标系统构建为 26C5035r。已通过 EFI、XNU、Image4 查询和早期 launchd 执行。当前停在用户态启动后的 pmap panic，桌面尚未验证。

## 本轮变更和验证

gate-v2 曾在选择 EFI 后返回 UniXNU 菜单。其 fatpart.lzma 使用 8 MiB 字典，且头部未给出解压大小。gate-v2-lzfix 恢复 gate-v1 的 1 MiB 字典和明确的 208 MiB 解压大小，回读验证了 LZMA 头、内核和 ADT。镜像保留 gate-v2 的诊断启动清单属性。

fastboot 确认将 64 MiB 镜像写入 A 槽 vendor_boot_a 并重启。镜像 SHA-256 为 `0698b9d1468deebe6f440c484b119e53fc843fb43a10db4e09be7346c0fb02ba`。实机选中 EFI 后未回菜单，USB CDC 收到本轮 XNU 日志。

## 当前卡点

日志记录 Image4 gate 的释放，随后 `ignition_blob` 返回 `error=0`。之后出现 `Hello from launchd.1`，并可见 PID 1 的系统调用返回。日志仍有 Image4 nonce 查询错误，影响待定。

末尾报错如下。

```text
pmap_enter_options_internal: attempt to map illegal VA 0x7b90004000 in pmap 0xfffffff3982f1958 @pmap.c:6290
frames fffffff00bb7189c ffffffb00bb72e1c ffffffb00ba76278 fffffff00ba784ec ffffffb00ba7b100 fffffff00ba7c4e0 fffffff00bb922fc ffffffb00c26d114 ffffffb00bb91874 ffffff810196a1fc
```

源码对应虚拟地址范围检查。尚未确认触发的是 pmap 上下界还是保留低地址检查，也未确认是哪一个线程发起映射。直接用 llvm-symbolizer 读取最终 Mach-O 没有得到可用结果。对原生链接产物做最近符号匹配也未得到可信调用栈。

## 接手所需文件

路径以本工作区为根。下文 D 指 `local-artifacts/macos27-firstboot/postmmu-diag/launchd-root/restore-v1/35m-launchd`。

- `D/pid1-gate-v2-lzfix/` 下的 `live.log`、`capture-status.log`、`flash.log`、`verification.json` 和 `vendor_boot_a-gate-v2-lzfix.img`。
- 同目录的 `pack.py`、`readback/kernel.macho`、`readback/kernel.macho.adt` 和 `xnu-cdc-board.json`。
- `D/pid1-gate-v2/` 下的 `xnu-cdc-board.map.json`、`prelink-command.json` 和 `native-cdc-klog.macho`。使用前核对它们与修复版内核的构建关系。
- 实验回退镜像位于 `D/pid1-gate-v1/vendor_boot_a-gate-v1.img`。该版曾进入 XNU 并在 Image4 初始化报错。
- 原厂 vendor_boot 基线为 `local-artifacts/macos27-firstboot/current-stock/vendor_boot_a.img`。恢复 Android 时还需核对 boot_a 和 init_boot_a 的配套镜像。
- USB 采集脚本为 `local-artifacts/macos27-firstboot/postmmu-diag/tb375fc-usb-cdc/capture.py`，目标为 VID 0525、PID a4a7、序列号 tb375fc-xnu-log。重启前检查串口占用，避免旧进程把新日志写进旧文件。

## 下一轮

1. 先核对本轮最终内核的段地址与预链接映射，再解析原始 panic 栈。用已知符号交叉验证地址归一化，确认请求映射的实际函数。
2. 若静态证据不足，在失败路径记录请求地址、pmap 上下界、低地址保留区和当前进程。根据结果查找调用方的地址来源与用户态布局。
3. 实机验收要看到 launchd 持续运行、越过本轮 panic 位置。之后验证完整 OS、SystemOS、App、Data 和 Cryptex 挂载，再验证 WindowServer 与输入。
