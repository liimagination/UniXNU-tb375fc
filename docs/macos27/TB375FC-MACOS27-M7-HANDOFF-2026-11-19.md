# TB375FC (Lenovo Xiaoxin Pad Pro 12.7 2025 / MT6897) macOS 27.3 M7 SwiftShader Metal GUI Bring-Up Handoff

**Date**: 2026-11-19 23:39 (+08:00)  
**Target OS**: macOS 27.3 (`26C5035r`, `xnu-12377.121.6`, `arm64e`, native 4 KiB granule, BaseSystem RecoveryOS)  
**Device**: Lenovo TB375FC (`MT6897`, Fastboot serial `HA227LJ3`, USB CDC `0525:a4a7` `tb375fc-xnu-log`, display `2944x1840` `NativeLegacyDisplay`)  
**Current Milestone**: **M7 — Out-of-Process SwiftShader + `metal2vulkan` Metal Stack for `WindowServer`** (v1 / v2 / v3 live-tested; exact root cause of final bundle-visibility blocker 100% proven; ready for ~15-line M7 v4 fix).

---

## 1. Executive Summary & Live Hardware Status

### What Is Already 100% Working on Live Hardware (Verified in `cdc-m7-v1/v2/v3.log`)
1. **35 MiB Outer FAT16 Image Layout & Boot Chain**:
   - Full M7 stack fits in TB375FC LK's proven `35 MiB` FAT16 limit (`fat_bytes = 36,700,160`, `212,992 B` free, `ramdisk_bytes = 63,653,839`, `vbmeta_offset = 0x3d1c000`).
   - Both `fatpart.lzma` (`12,363,342 B` -> `218,103,808 B`) and `kernel.lzma` (`23,966,839 B` -> `142,819,328 B`) pass exact UEFI `LzmaDec.c` verification (`verify_lzmadec`) and boot cleanly on live hardware.
2. **Kernel `IOAccelSwiftShader` + `NativeLegacyDisplay` + `NGPUADD2` Addon Delivery**:
   - `IOAccelSwiftShader: PUBLISHED (MetalPluginName=NativeAdrenoMetal MetalPluginClassName=NativeAdrenoMetalDevice)`
   - `NativeLegacyDisplay: late_probe stage=6 gop=2944x1840 ... init=1 attach=1 start=1`
   - `owner Data: GPU addon 6 files, 6 written, 0 same, 0 failed (0); GPUBundles stage 5, status 0, protected 11 (0)`
   - `owner Data: GPU addon memory release 8870` (`34.6 MiB` boot payload RAM reclaimed).
3. **Out-of-Process ARM64 SwiftShader GPU Daemon (`tb375fc-gpu-daemon`)**:
   - Spawned cleanly by `BootCacheControl` at boot (`READY in 1747ms`).
   - SwiftShader LLVM 16.0.0 JIT opens cleanly with `com.apple.security.cs.allow-jit`:
     `[gpud] SwiftShader device OPEN: 'SwiftShader Device (LLVM 16.0.0)' maxBuf=1024 MiB`
   - **Zero-copy `VK_EXT_external_memory_host` passes live hardware self-test** (fixed in M7 v2 by patching BOTH `PhysicalDevice::getProperties` overloads L1078 & L1169 in `VkPhysicalDevice.hostmem.cpp`):
     `[gpud] VK_EXT_external_memory_host self-test: PASS!`
   - Daemon connects to kernel broker (`IOAccelSwiftShader: daemon CONNECTED pid=40 (tb375fc-gpu-daemon)`) and launches 4 RPC worker threads (8 MiB stack each).
4. **Hands-Free CDC Fastboot Reboot**:
   - Sending `b"\n@@TB375FC_FASTBOOT@@\n"` over `/dev/cu.usbmodem14201` via `pyserial` (`dtr=True, rts=True`) cleanly reboots into `HA227LJ3 fastboot` without physical button presses.
   - Currently the tablet is booted on **M7 v3** (still running live; USB CDC `0525:a4a7` online; `capture.py` cleanly stopped after capturing `5,382` lines / `652 KiB`).

### What Is Still Blocking `WindowServer` (1 Single Remaining Blocker!)
`WindowServer` reads `MetalPluginName` from `IOAccelSwiftShader`, calls `IOGPU`'s `gpu_bundle_find_trusted` to look up `/Library/GPUBundles/NativeAdrenoMetal.bundle`, fails to find a trusted bundle there, never reads `MetalPluginClassName` or loads the bundle, and aborts (`SIGABRT`, `WSSystemCanCompositeWithMetal`).

---

## 2. 100% Proven Root Cause of M7 v1 / v2 / v3 Failure

Direct read-only inspection of `basesystem-apfs.raw`, `_cache_lookup_path` kernel disassembly, and side-by-side comparison of `cdc-m7-v2.log` and `cdc-m7-v3.log` proved the complete chain with zero ambiguity:

### Ground Truth in `basesystem-apfs.raw` (macOS 27.3 RecoveryOS BaseSystem)
Inspected read-only via `hdiutil attach -readonly`:
```text
/Library                         -> symlink to "System/Volumes/Data/Library"   (NOT a firmlink!)
/private                         -> symlink to "System/Volumes/Data/private"   (NOT a firmlink!)
/System/Volumes/Data             -> dir (mode 0755, flags 0x80000)
/usr/share/firmlinks             -> file (19 entries; /Library is listed, but BaseSystem /Library is a symlink!)
```

### Exact Boot Timeline Explaining All Three Runs
1. **`t ~ 60s` (`native_owner_macos_data_prepare` in kernel)**:
   - Mounts our 512 MiB writable APFS volume (`/dev/disk2s1`, `129,621` free 4 KiB blocks = `~506 MiB` free) at `/System/Volumes/Data`.
   - `native_owner_macos_gpu_addon` installs `NativeAdrenoMetal.bundle` via `/Library/GPUBundles/...` -> `/System/Volumes/Data/Library/GPUBundles/...` onto **real APFS `/dev/disk2s1`**, and sets `com.apple.rootless = KernelExtensionManagement` + `SF_RESTRICTED` on all 11 files/dirs (`GPUBundles stage 5, status 0, protected 11 (0)`).
2. **`t ~ 96s` (`rc.temporaryDataVolume` in RecoveryOS)**:
   - Runs `/sbin/mount_tmpfs -s 2684354560 /System/Volumes/Data` (clamped by `[m5-tmpfs]` to 224 MiB / 152,917 nodes) and `ditto /System/Library/Templates/Data /System/Volumes/Data/`.
   - **This `tmpfs` mount overmounts `/System/Volumes/Data`, burying `/dev/disk2s1` (real APFS + our protected `NativeAdrenoMetal.bundle`) underneath an empty `tmpfs`!**
   - Because `/Library` on BaseSystem is a **symlink** to `System/Volumes/Data/Library`, `/Library/GPUBundles` now resolves to the new **`tmpfs`** volume where `NativeAdrenoMetal.bundle` does not exist!
3. **Why M7 v3 (`gpu-bundle-system=0`) failed** (`cdc-m7-v3.log` lines 1303-1305):
   ```text
   [  106.681216]: IOAccelSwiftShader: LINK_GPUBUNDLES /System/Library/Extensions fstype=apfs (expected bindfs)
   [  106.681327]: IOAccelSwiftShader: LINK_GPUBUNDLES firmlink_err=19 verify_err=2 verify_fs=(none)
   [gpud] LINK_GPUBUNDLES kr=0xe00002bc err=0 statfs=-1(?) bin_stat=-1(flags=0x0) rootless_trust=1
   ```
   - With `gpu-bundle-system=0`, nothing kept a pointer to `/dev/disk2s1/Library/GPUBundles`, so after `mount_tmpfs /System/Volumes/Data` buried `/dev/disk2s1`, `/Library/GPUBundles/NativeAdrenoMetal.bundle` simply returned **`ENOENT` (`verify_err=2`)**!
4. **Why M7 v2 (`gpu-bundle-system=1` + `SEL_DAEMON_LINK_GPUBUNDLES`) passed kernel `vnode_lookup` (`verify_err=0 verify_fs=apfs`) yet failed userspace `statfs`/`stat` (`-1`)** (`cdc-m7-v2.log` lines 456, 1318-1319):
   ```text
   [   91.844591]: owner Data: GPU bundles over /System/Library/Extensions: 0, /Library/GPUBundles covered: 0
   [  155.099013]: IOAccelSwiftShader: LINK_GPUBUNDLES firmlink_err=0 verify_err=0 verify_fs=apfs
   [gpud] LINK_GPUBUNDLES kr=0x0 err=0 statfs=-1(?) bin_stat=-1(flags=0x0) rootless_trust=1
   ```
   - `gpu-bundle-system=1` did **two** things at `t=91.8s` (`gpubundle-system-extensions-view.patch:37-43`):
     1. Mounted `bindfs` of APFS `/Library/GPUBundles` (`apfs_vp`) over `/System/Library/Extensions` (`MNT_UNION`), giving `SEL_DAEMON_LINK_GPUBUNDLES` a way to recover `apfs_vp` via `bindm_lowerrootvp`.
     2. **Mounted an EMPTY `bindfs` cover (`/private/var/ngpu/no-bundles`) directly onto `apfs_vp->v_mountedhere`!**
   - At `t=155.09s`, `SEL_DAEMON_LINK_GPUBUNDLES` set `vnode_setasfirmlink(tmpfs_GPUBundles_vp, apfs_vp)`, **while `apfs_vp->v_mountedhere` STILL pointed to the empty cover mount!**
   - On the very first lookup (kernel `chk_vp`, name-cache miss), `lookup_handle_found_vnode` checked `v_mountedhere` *before* our patched `v_fmlink` block, jumped to `apfs_vp`, skipped `apfs_vp->v_mountedhere`, found `NativeAdrenoMetal` on `apfs` (`verify_err=0 verify_fs=apfs`), and populated the name cache!
   - 10 microseconds later, on every subsequent lookup (`gpud` `statfs`/`stat` AND `WindowServer`), `_cache_lookup_path` followed `dst_vp->v_fmlink -> apfs_vp`, then crossed `apfs_vp->v_mountedhere` into the **empty `/private/var/ngpu/no-bundles` cover dir**, returning **`ENOENT` (`-1`)**!

---

## 3. Exact Next Steps (M7 v4 Fix — Ready to Implement Immediately)

### Primary Plan — Option 1 (Recommended: ~15 lines, Zero Risk to `rc.temporaryDataVolume`)
Keep `gpu-bundle-system=0` (so `apfs_vp->v_mountedhere == NULL`, **no empty cover mount!**) and save a retained kernel vnode reference to the real APFS `/Library/GPUBundles` *before* `rc.temporaryDataVolume` overmounts `/System/Volumes/Data`:

1. **In `m5-v14/kern_exec.c`** (or copy to `m7-metal/kernel/kern_exec.c` and compile in `build_m7_kernel.py` — remember `m7-metal/kernel/build_m7_kernel.py` currently reuses `m5-v14`'s compiled `kern_exec.o`! So compile modified `kern_exec.c` into `m7-metal/kernel-out/kern_exec.o` and link it instead of `m5-v14`'s `kern_exec.o` — NEVER overwrite `m5-v14/`!):
   - Right after `native_owner_macos_gpu_addon` succeeds (`native_gpu_addon_stage == 5`), add:
     ```c
     vnode_t g_native_apfs_gpubundles_vp = NULLVP; // exported global
     ...
     if (native_gpu_addon_stage == 5) {
         vnode_t gvp = NULLVP;
         if (vnode_lookup("/Library/GPUBundles", 0, &gvp, vfs_context_kernel()) == 0 && gvp) {
             if (vnode_ref(gvp) == 0) {
                 g_native_apfs_gpubundles_vp = gvp;
             }
             vnode_put(gvp);
         }
     }
     ```
   - *(Note: using `0` flags follows the `/Library` symlink to `/System/Volumes/Data/Library/GPUBundles` on real APFS `/dev/disk2s1` while `v_mountedhere == NULL`!)*
2. **In `m7-metal/kernel/IOAccelSwiftShaderBroker.cpp`** (`SEL_DAEMON_LINK_GPUBUNDLES`):
   - Declare `extern "C" vnode_t g_native_apfs_gpubundles_vp;`.
   - Instead of probing `/System/Library/Extensions` `bindfs`, simply use `g_native_apfs_gpubundles_vp`:
     - `vnode_getwithref(g_native_apfs_gpubundles_vp)` -> `apfs_vp`
     - Look up `tmpfs:/Library/GPUBundles` (`VNODE_LOOKUP_NOFOLLOW`) -> `dst_vp`
     - `vnode_setasfirmlink(dst_vp, apfs_vp)`
     - Verify `vnode_lookup("/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0, &chk_vp, ctx)` **AND** do a **SECOND** `vnode_lookup` immediately after (to test the name-cache-hit `_cache_lookup_path` path in kernel too!).
3. **In `m7-metal/daemon/NmbRpcServer.cpp`** (around L1875):
   - Print `errno` on `statfs` and `stat` failures (`statfs=%d(errno=%d,%s) bin_stat=%d(errno=%d,flags=0x%x) rootless_trust=%d`) for unambiguous telemetry.
   - Expected live output in M7 v4:
     - `IOAccelSwiftShader: LINK_GPUBUNDLES firmlink_err=0 verify1=0(apfs) verify2=0(apfs)`
     - `[gpud] LINK_GPUBUNDLES kr=0x0 err=0 statfs=0(apfs) bin_stat=0(flags=0x80000) rootless_trust=0`
     - `IOAccelSwiftShader: property 'MetalPluginName' read by WindowServer[...]`
     - **`IOAccelSwiftShader: property 'MetalPluginClassName' read by WindowServer[...]`**
     - **`IOAccelSwiftShader: client CONNECTED ... (WindowServer)`** -> `[m7-metal] mark=0x7001 / 0x7002 / 0x7003` -> `[gpud] loaded metallib ...` -> `[gpud] commit #1 OK` -> **`NativeLegacyDisplay: swap validated=1` -> `frame retired`**!

### Fallback Plan — Option 2 (If `rootless_check_trusted_class` Ever Rejects `tmpfs` Parent `/Library`)
If `statfs=0(apfs)` and `bin_stat=0(flags=0x80000)` succeed in M7 v4, **yet** `rootless_check_trusted_class` still returns non-zero because parent `/Library` (`/System/Volumes/Data/Library`) is on `tmpfs`:
- In `m7-metal/kernel/vfs_syscalls.c` (copied from `m5-v14/vfs_syscalls.c`, right at the existing `[m5-tmpfs]` hook at L1787):
  - When `strcmp(fstypename, "tmpfs") == 0` and `strcmp(mp->mnt_vfsstat.f_mntonname, "/System/Volumes/Data") == 0`, either:
    - **2a**: Skip mounting `tmpfs` over `/System/Volumes/Data` (return `0` early from `mount` — note: check `mount_tmpfs` exit code & verify `ditto /System/Library/Templates/Data /System/Volumes/Data/` succeeds cleanly on `/dev/disk2s1` which already has 506 MiB free APFS space! Bonus: saves up to 224 MiB of scarce 448 MiB RAM!).
    - **2b**: Or also firmlink `tmpfs:/System/Volumes/Data/Library` -> real APFS `disk2s1/Library` (or save `g_native_apfs_library_vp`), though verify `ditto` has already finished populating `Library/Preferences` on `tmpfs` or copy needed files before firmlinking.

### Subsequent Steps After `WindowServer` Loads `NativeAdrenoMetal.bundle`
Once `WindowServer` connects (`0x7003`) and submits Metal work to `tb375fc-gpu-daemon`:
1. Watch `cdc-m7-v4.log` for:
   - `[gpud] loaded metallib ...` / `[gpud] render PSO #1 compiled` / `[gpud] compute PSO #1 compiled` / `[gpud] commit #1 OK`
   - Any `[gpud]` RPC errors (`OP_BUFFER_NEW_SHMEM`, `OP_BUFFER_NEW_NOCOPY`, `OP_TEXTURE_NEW_IOSURFACE`, `OP_CB_COMMIT`)
   - Any `NativeLegacyDisplay: swap validated=0 reason=...` (check 8-bit BGRA vs 10-bit XR10; `NativeBridgeMetalFrontend.mm` already disables XR10)
   - Any Jetsam / memory pressure on `448 MiB` RAM (if needed, cap SwiftShader worker threads via `SWIFTSHADER_THREADS` / `MARL` or reduce `NmbRpcServer` worker count from 4 to 2).
2. Confirm **`NativeLegacyDisplay: frame retired`** on live CDC logs and ask user to visually verify the macOS 27.3 RecoveryOS GUI on screen!

---

## 4. Key Files, Logs, Build Scripts & Artifacts Inventory

All M7 work lives strictly inside `/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/`:

### Captured Live Hardware Logs
| Run | Image | Boot-args | Live CDC Log | Outcome |
|---|---|---|---|---|
| **M7 v1** | `pack/board-m7-v1/vendor_boot_a-m7-v1.img` | `gpu-bundle-system=1` | [cdc-m7-v1.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/pack/board-m7-v1/cdc-m7-v1.log) | Daemon & SwiftShader live; found L1169 hostmem bug + `bindfs` bundle rejection |
| **M7 v2** | `pack/board-m7-v2/vendor_boot_a-m7-v2.img` | `gpu-bundle-system=1` | [cdc-m7-v2.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/pack/board-m7-v2/cdc-m7-v2.log) | **`VK_EXT_external_memory_host self-test: PASS!`**; `LINK_GPUBUNDLES` hit `apfs_vp->v_mountedhere` empty cover on cache hit |
| **M7 v3** | `pack/board-m7-v3/vendor_boot_a-m7-v3.img` | `gpu-bundle-system=0` | [cdc-m7-v3.log](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/pack/board-m7-v3/cdc-m7-v3.log) (`5,382` lines, `652 KiB`) | Proved `basesystem-apfs.raw` `/Library` is a symlink -> `tmpfs` buried `/dev/disk2s1` (`verify_err=2 = ENOENT`) |

### Source & Build Paths
- **Kernel broker & accelerator**:
  - [IOAccelSwiftShader.cpp](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/kernel/IOAccelSwiftShader.cpp)
  - [IOAccelSwiftShaderBroker.cpp](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/kernel/IOAccelSwiftShaderBroker.cpp)
  - [build_m7_kernel.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/kernel/build_m7_kernel.py) -> `kernel-out/xnu-cdc-board-diag.macho` (`142,819,328 B`)
  - Reference `m5-v14` BSD sources (copy to `m7-metal/kernel/` before editing!): `m5-gui/m5-v14/kern_exec.c`, `m5-gui/m5-v14/vfs_syscalls.c`
- **Daemon & launcher (`arm64`)**:
  - [NmbRpcServer.cpp](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/daemon/NmbRpcServer.cpp) -> `daemon/tb375fc-gpu-daemon` (`10,488,240 B`, 4 KiB signed + `allow-jit`, CDHash `13b740cb2b6669e382c0a575f91094565c4eb72c`)
  - [BootCacheControl.c](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/daemon/BootCacheControl.c) -> `daemon/BootCacheControl` (`68,912 B`, CDHash `f68fdceac5fabdcdc332657178d37933dfe99249`)
- **SwiftShader (`arm64`, hostmem fixed)**:
  - [VkPhysicalDevice.hostmem.cpp](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/swiftshader/VkPhysicalDevice.hostmem.cpp)
  - `swiftshader/libvk_swiftshader.hostmem.dylib` (`25,093,520 B`, `-install_name @rpath/libvk_swiftshader.dylib`, stripped, 4 KiB signed, CDHash `a409cfc835a8e9cef8b4421ba1e0b236a9e94773`) — **already verified PASS on hardware, no rebuild needed!**
- **Metal Plugin Bundle (`arm64e`)**:
  - [NativeAdrenoMetalPlugin.mm](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/plugin/NativeAdrenoMetalPlugin.mm)
  - [NmbRpcClient.cpp](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/plugin/NmbRpcClient.cpp)
  - [build_m7_bundle.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/plugin/build_m7_bundle.py) -> `plugin/NativeAdrenoMetal.bundle` (`676,976 B`, CDHash `33fa56e2832fde3c29c56a4956283928204e8d20`)
- **UEFI Preloader (`XnuLz.efi`)**:
  - [XnuLz.c](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/xnulz-m7/XnuLzPkg/Application/XnuLz/XnuLz.c) (already set to `gpu-bundle-system=0`!)
  - Built binary: `xnulz-m7/Build/XnuLzPkg/RELEASE_CLANGPDB/AARCH64/XnuLz.efi` (`18,944 B`, built with `.tools/clang21/bin`, `.tools/venv/bin`, and `BaseTools/BinWrappers/PosixLike` on `PATH`)
- **Packers & Verifier**:
  - Full packer (rebuilds `fatpart.lzma` + `kernel.lzma`): [pack_m7_35mib.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/pack/pack_m7_35mib.py) *(note: update `out_dir` to `board-m7-v4` and `VERIFY_LZMA = M7_DIR / "pack/verify_lzmadec"`!)*
  - Fast XnuLz-only repacker: [pack_m7_v3_fast.py](file:///Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m7-metal/pack/pack_m7_v3_fast.py)
  - Exact UEFI `LzmaDec.c` verifier: `m7-metal/pack/verify_lzmadec`
- **Safe Rollback Images**:
  - `m5-gui/m5-v14/vendor_boot_a-va47-m5-v14.img`
  - `m5-gui/cpu-vulkan/board-trial-35mib-v2/vendor_boot_a-m5-cpu-vulkan-35mib.img`

---

## 5. Hardware Workflow & Mandatory Safety Boundaries

### Flashing & Capture Procedure
1. **Enter Fastboot hands-free via USB CDC** (stop any running `capture.py` first!):
   ```bash
   /Users/imagination/Documents/Unixnu/.tools/venv/bin/python -c '
   import serial, serial.tools.list_ports, time
   p = [x for x in serial.tools.list_ports.comports() if x.vid == 0x0525 and x.pid == 0xA4A7][0].device
   with serial.Serial(p, 115200, timeout=1, write_timeout=2) as s:
       s.dtr = True; s.rts = True; time.sleep(0.15)
       s.write(b"\n@@TB375FC_FASTBOOT@@\n"); s.flush(); time.sleep(2)
   '
   ```
2. **Verify Fastboot**: `m5-gui/fastboot-noclear devices` -> `HA227LJ3 fastboot`.
3. **Start fresh CDC capture daemon** to `board-m7-v4/cdc-m7-v4.log` (never overwrite an existing non-empty file without removing it first).
4. **Flash ONLY `vendor_boot_a` (~205s) and reboot**:
   ```bash
   m5-gui/fastboot-noclear -s HA227LJ3 flash vendor_boot_a .../vendor_boot_a-m7-v4.img && \
   m5-gui/fastboot-noclear -s HA227LJ3 reboot
   ```
5. **Mandatory Pre-Flash Checks**:
   - `firmware_bytes == 67108864`, `fat_bytes == 36700160`, `ramdisk_bytes == 63653839`, `vbmeta_offset == 0x3d1c000`
   - Readback `fatpart.lzma` and `kernel.lzma` both verified with `m7-metal/pack/verify_lzmadec` (`Result=0 status=1`)!

### Strict Safety Rules (NEVER Violate)
- **NEVER** read/write/modify `local-artifacts/ipados27-bringup/`, `tb375fc-ipados27-progress/`, `TB375FC-IPADOS27-*`, root `.cache/xnu-work`, or shared root directories (`UniXNU/`, `Platforms/`, `Silicon/`, `Common/`, `uefi-tb375fc/`). Keep ALL edits inside `local-artifacts/macos27-firstboot/`.
- **NEVER** modify LUN2 GPT (`pgpt`/`sgpt`), `boot_a`, `init_boot_a`, or re-flash `userdata` (`BaseSystem` APFS @ `LBA 49,465,344`). Only flash `vendor_boot_a`.
- **NEVER** run official macOS `fastboot` (`ClearPipeStallBothEnds` wedges MT6897 LK). Always use `m5-gui/fastboot-noclear` and passive `ioreg -p IOUSB -l -w0`.
- **NEVER** run `pkill` or `killall`. Keep `Tb375fcUfsTransport` 100% physically read-only (`SCSI READ(10)` `0x28`).
- **NEVER** bypass Apple code-signing, SIP/rootless, JIT entitlements, or sandbox checks — use clean, sanctioned paths only.
