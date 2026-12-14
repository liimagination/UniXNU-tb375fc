# TB375FC macOS 27.3 Bring-Up — Progress & Handoff Document (2026-11-19, M5-v9 → M5-v10)

## 1. Executive Summary & Current Status

- **Target Hardware**: Lenovo Xiaoxin Pad Pro 12.7 (2025) / **TB375FC** (`MT6897` Dimensity 8300, `2944×1840` GOP framebuffer @ `0xfd619000`)
  - Fastboot Serial: `HA227LJ3` | Fastboot Product: `P98300DA2`
  - USB CDC-ACM Live Console: `0525:a4a7` (`tb375fc-xnu-log`, `/dev/cu.usbmodem*`)
  - **Current Physical State (14:15 CST)**: Tablet USB is **unplugged** from host Mac. `vendor_boot_a` currently holds **`M5-v9`** (`vendor_boot_a-va47-m5-v9.img`), and `userdata` permanently holds the **`1.76 GB` `BaseSystem` APFS + `SHNGROOT` manifest** (never needs re-flashing).
- **Target OS**: macOS 27.3 (`26C5035r`, `xnu-12377.121.6`, `arm64e`, native 4 KiB granule)
- **Overall Milestone Status**:
  - ✅ **M1–M4**: 47-bit user VA, bidirectional USB CDC console + hands-free `@@TB375FC_FASTBOOT@@`, 100% read-only MT6897 UFS 4.0 driver (`Tb375fcUfs`), 483-slot PAC-aligned `NativeLegacyDisplay` (`IOMobileFramebufferLegacy`).
  - ✅ **M5 Storage (`userdata` + `NativeRamBlock`)**: `BaseSystem` APFS (`UUID FC4B5040-F65A-4655-9241-F8082AF5CA0A`) @ `LBA 49,465,344` + `512 MiB` RW `Data` seed (`UUID A5D52703-375F-4D35-8D00-DA7A5EED2703`).
  - ✅ **M5-v9 Full Userspace + Aqua Session Boot (MAJOR BREAKTHROUGH!)**:
    - All 8 boot/userspace blockers from `M5-v1` through `M5-v8` are **SOLVED**.
    - **`M5-v9` ran live on hardware for 724+ seconds with ZERO kernel panics** (`135,168+` UFS reads, `error=0`, PID 238+).
    - Verified live in `m5-v9-live.log` & `m5-v9-live-part2.log`:
      - `BaseSystem` RO root + RW `Data` (`9 firmlinks set, status 0`), `Hardware`/`VM`/`Preboot` cryptex view, `tmpfs`, `apfs_boot_util` & `prebootensurer` shims all succeeded.
      - `WindowServer[91]` reached **`job state = running`** with SkyLight `CompositorSW` patch applied (`text-fixup: dyld_shared_cache_arm64e.01+0x24dfd58 (8 bytes) applied`).
      - `Installer Progress[63]` (`Progress UI App Starting`), `recoveryosd[76]` (`Establishing an Aqua Session...` → `Aqua session established.`), `powerd[49]` (`Display is turned on`), `MenuBarAgent[127]`, `RecoveryOS Agent[134]`, and `IOMFB_bics_daemon[50]` all started cleanly.
  - 🔧 **Remaining Single Issue (100% Root-Caused, Ready for `M5-v10`)**:
    - Physical screen stays on the **Apple boot logo** because `WindowServer[91]` ran **headless** (never discovered `NativeLegacyDisplay`).
    - **Exact root cause proved by disassembling `26C5035r` `IOMobileFramebuffer.framework` & `IOGraphicsFamily`** (see Section 3). No code has been edited for `M5-v10` yet — next session can apply the exact fixes in Section 4, build `M5-v10`, and flash immediately!

---

## 2. Complete Fix History (`M5-v1` → `M5-v9`)

| Version | Symptom / Blocker | Root Cause | Verified Fix (in `build_m5_kernel_and_pack.py`) |
|---|---|---|---|
| **M5-v1** | Silent hang before USB CDC (`EARLY_BOOT`) | `darwinboot-memory-size=0x56000000` (`1,376 MiB`) + `darwinboot-memory-excluded` (64 slots) + `chip-id=0x6050` | Reverted to `chip-id=0x0207`, `excl=False`, contiguous window `0x1C000000` (`448 MiB`). |
| **M5-v2** | APFS root seal panic (`@apfs_vfsops.c:2921`) | `apfs.kext` requires `"Virtual Interface"` to bypass physical seal check | Set `"Protocol Characteristics" -> "Physical Interconnect": "Virtual Interface"` on `Tb375fcUfs` & `NativeRamBlock`. |
| **M5-v3** | `native_owner_data_firmlinks` panic (`status=2`) | `BaseSystem` ships `/private`, `/Users`, `/Library`, `/cores`, `/opt` as `VLNK` symlinks into `Data` | Patched `kern_exec.c` to accept `VLNK` whose resolved target is a `VDIR` on the `Data` mount. |
| **M5-v4** | `mount-phase-1` failure (`apfs_boot_util` `SIGABRT`) + low RAM | `apfs_boot_util` aborts without Apple Silicon preboot metadata; `256 MiB` too tight | Expanded RAM to `448 MiB` (`0x1C000000`) + `/usr/bin/true` union-mount shim over `apfs_boot_util`. |
| **M5-v5** | `restore-datapartition` failure | `com.apple.filesystems.tmpfs` not prelinked; `/usr/libexec/prebootensurer` exited `70` | Prelinked & preloaded `com.apple.filesystems.tmpfs` + `/usr/bin/true` union shim over `prebootensurer`. |
| **M5-v6** | `mount_tmpfs` returned `EINVAL` | Default `max_nodes=1,000,000` exceeded 30% of `448 MiB` RAM | Added `tmpfs` `max_nodes` clamp in `vfs_syscalls.c` (`(pages * PAGE_SIZE) / 1536`). |
| **M5-v7** | `initproc exited` (`SIGABRT` in PID 1 `launchd`) | Diagnosed in **M5-v8** (`no-lc=1` + clean `kern_newsysctl.c` miss log) | Logged exact missing Darwin 26 sysctl: `pid1 name2oid miss: "security.mac.lockdown_mode_state_public"`. |
| **M5-v8 → M5-v9** | Missing `lockdown_mode_state_public` sysctl | XNU `lockdown_mode.c` only exported `lockdown_mode_state` | Added 1-line `SYSCTL_INT(..., lockdown_mode_state_public, CTLFLAG_RD \| CTLFLAG_LOCKED \| CTLFLAG_ANYBODY, ...)` → **Full macOS 27.3 Aqua boot with zero panics!** |

### Key Verified Lines in `m5-v9-live.log`
- `L224`: `Tb375fcUfs: SHNGROOT window[0] 'BaseSystem' @ lba=49465600 blocks=448512`
- `L231`: `Tb375fcUfs: NativeRamBlock started (PackedRAMDisk Data seed)`
- `L341`: `NativeLegacyDisplay: late_probe stage=6 gop=2944x1840 phys=0xfd619000 virt=0xfffffffa843c0000 bytes=0x14aa000 init=1 attach=1 start=1`
- `L361`: `NativeLegacyDisplay: display object not attached (kext 0)` *(Secondary bug — see Root Cause #2)*
- `L424`: `[m5-root] mounted rootdev=0x1000005 readonly=1 gPhysBase=0x48a04000 max_mem=0x1c000000`
- `L460`: `owner Data: 9 firmlinks set, 10 skipped, status 0`
- `L2546`: `com.apple.recoveryosd: Establishing an Aqua Session...`
- `L2551`: `Installer Progress[63]: Progress UI App Starting`
- `L2859`: `(system/com.apple.WindowServer [91]) <Notice>: job state = running`
- `L2950`: `text-fixup: dyld_shared_cache_arm64e.01+0x24dfd58 (8 bytes) applied`
- `L3339`: `powerd[49]: Display is turned on`

---

## 3. Binary-Verified Root Cause Analysis: Why Screen Stayed on Apple Logo in `M5-v9`

### What Was Verified GOOD (Do NOT Break)
- `libNativeLegacyDisplay.a` **was** compiled with `NATIVE_LEGACY_MACOS=1`, `NATIVE_LEGACY_CANCEL_SWAPS=1`, `NATIVE_LEGACY_DEFAULT_SURFACE=1`, and `m4-bootargs.h` auto-enables all `offline-legacy-*` flags + `fb-half=2` + `vsync=60`.
- All 9 pure virtual slots (`318, 320, 361, 362, 428, 429, 462, 463, 470`) and all 483 PAC discriminators in `__ZTV19NativeLegacyDisplay` were re-verified against `26C5035r` `kernelcache.decompressed` (`IOMobileGraphicsFamily`) and are 100% exact.
- `SKYLIGHT_FIXUP` (`dyld_shared_cache_arm64e.01,24dfd58,7f2303d5ff4302d1,c0035fd6ff4302d1`) patches `___WSSystemCanCompositeWithMetal_block_invoke` (`0x1828dfd58`) to `ret`, leaving `metal_lovin` (`0x1c6bdb638`) = `0`, so `_WSGetCompositorForAccelerator` cleanly selects `CompositorSW` and `CAWSManager::initialize_accelerated_compositing` disables Metal.

### Root Cause #1 (PRIMARY BLOCKER): Missing `/device-tree/arm-io/disp0` (`device_type = "display-subsystem"`) in `kernel.macho.adt`
Disassembly of `26C5035r` `IOMobileFramebuffer.framework` (`dyld_shared_cache_arm64e.07` inside `out/ipsw/26C5035r/022-22253-021.dmg`):
- `_iomfb_populate_all_display_infos` (`0x19aa0e208`) invokes `___iomfb_populate_all_display_infos_block_invoke` (`0x19aa0e2c4`):
  1. `0x19aa0e318..0x19aa0e348`: Calls `IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/arm-io")` and `IORegistryEntryGetChildIterator(arm_io, "IODeviceTree", &iter)`.
  2. `0x19aa0e3a4..0x19aa0e4a8`: For each **direct child of `/arm-io`** in the `IODeviceTree` plane, reads property `"device_type"` and compares the first 17 bytes against `"display-subsystem"` (or `"ext-display-subsystem"`), incrementing `s_expected_displays` (`[0x1c7db7ff8]`). (Fallback checks `"compatible" == "paravirtualizedgraphics"`.)
  3. **`0x19aa0e77c..0x19aa0e78c`**:
     ```asm
     ldr w8, [x27, #4088]   ; s_expected_displays
     ldr w9, [x21, #4092]   ; s_matched_displays (0)
     cmp w8, w9
     b.ls 0x19aa0e878       ; SKIP _iomfb_populate_thread & IOServiceAddMatchingNotification!
     ```
- **In `M5-v9` `kernel.macho.adt`, `/device-tree/arm-io` ONLY contains `/intc` (0 display nodes!)**:
  - `s_expected_displays == 0 <= s_matched_displays (0)` → **`_iomfb_populate_thread` (`0x19aa0e8b4`) and `IOServiceAddMatchingNotification("IOMobileFramebuffer")` (`0x19aa0ea10`) are NEVER RUN!**
  - `s_display_infos_len` stays `0` forever → `_IOMobileFramebufferGetMainDisplay` (`0x19aa0a7e8`) immediately returns `0xe00002c0` (`kIOReturnNoDevice`).
  - `WindowServer[91]` never discovers or opens `NativeLegacyDisplay` and composites completely headless.
- **Verified Classification After Fixing ADT (`iomfb_match_callback` at `0x19aa0eca0`)**:
  - Once `s_expected_displays >= 1`, `IOMobileFramebuffer` matches `IOServiceMatching("IOMobileFramebuffer")` (which matches `NativeLegacyDisplay` via `IOMobileFramebufferLegacy -> IOMobileFramebuffer -> IOService`).
  - It checks only these `"IOService"`-plane properties on the matched service:
    - `"dfr"` (`0x1c38793c8`) — absent/false → not TouchBar
    - `"AppleTV"` (`0x1c38793e8`) — absent/false → not AppleTV external
    - `"external"` (`0x19aa0543c`) — absent/false → internal (`w20 = 1`)
    - `"primary"` (`0x19aa019e4`) — absent/0 → named `"primary"` (`0x19aa0ee54`), `is_main_display = 1`, `display_type = 0`!
    - `"IOMFBIntDcpUsedForExtWhenLidClose"` (`0x19aa0cc7c`) — absent/false → no spurious extra display.
  - **Conclusion**: Simply adding `/device-tree/arm-io/disp0` with `device_type = "display-subsystem\0"` unlocks full `IOMobileFramebuffer` enumeration and automatically registers `NativeLegacyDisplay` as the `"primary"` main display!

### Root Cause #2 (SECONDARY): `IODisplay::MetaClass::alloc()` Returns `NULL` in `26C5035r`
- Observed in `m5-v9-live.log:361`: `NativeLegacyDisplay: display object not attached (kext 0)`.
- Disassembly of `26C5035r` `com.apple.iokit.IOGraphicsFamily`:
  - `__ZNK9IODisplay9MetaClass5allocEv` (`0xfffffe000aabaee4`): `bti c; mov x0, #0; ret` (`IODisplay` is abstract).
  - `__ZNK12AppleDisplay9MetaClass5allocEv` (`0xfffffe000aabf4b8`): allocates concrete 432-byte `AppleDisplay`, whose direct superclass (`__ZN12AppleDisplay9MetaClassC2Ev`, `0xfffffe000aabf46c`) is `IODisplay` (`__ZN9IODisplay10gMetaClassE`, `0xfffffe000cc227f8`).
- Because `NativeLegacyDisplay.cpp:1188` only calls `OSMetaClass::allocClassWithName("IODisplay")`, no `IODisplay` child carrying `IODisplayEDID` / `ContainerID` was attached for `CoreDisplay`. Falling back to `OSMetaClass::allocClassWithName("AppleDisplay")` fixes this cleanly.

### Root Cause #3 (Preventive / Performance / Observability)
1. **Color Space / Pixel Format Risk (`Rec2020`/`oled-display=1` → 10-bit `'b3a8'`)**:
   - `m5-gui/kernel.macho.adt` `/product` currently inherits `Mac17,11` properties:
     - `artwork-display-gamut = b'Rec2020\x00'`
     - `ideal-screen-colorspace = b'P3A\x00'`
     - `oled-display = b'\x01\x00\x00\x00'`
   - `QuartzCore`'s `IOMFBDisplay::framebuffer_pixel_format` (`0x189b19048` in `dyld_shared_cache_arm64e.03`) can select `'b3a8'` (`0x62336138`, 10-bit) instead of `'BGRA'`/`'RGhA'`, which `NativeLegacyDisplay` rejects.
   - Fix: Set `artwork-display-gamut = b'sRGB\x00'`, `ideal-screen-colorspace = b'sRGB\x00'`, `oled-display = struct.pack('<I', 0)` (matching `upstream/docs/zh/devices/sheng.md:352`).
2. **Missing `"dot-pitch"` on `LegacyDisplayProbe.cpp` Provider**:
   - Without `"dot-pitch"`, `publishDisplayAttributes` omits `MaxHorizontalImageSize`/`MaxVerticalImageSize` and EDID reports `0×0 mm`.
   - Fix: Set `"dot-pitch"` = `273` DPI (`struct.pack('<I', 273)` as 4-byte `OSData` — `2944×1840` on 12.7" → `274×171 mm`).
3. **Slow Device-Memory Mapping (`kIOMapInhibitCache`)**:
   - `NativeLegacyDisplay.cpp:1000` maps `bootMapping` with `kIOMapInhibitCache` (~79 MiB/s → ~270 ms per `21 MiB` frame).
   - Fix: Use `kIOMapWriteCombineCache` (fallback to `kIOMapInhibitCache` if `nullptr`), keeping `dsb sy` barriers after pixel stores.
4. **Silent Swap/Client Callbacks in `LegacyDisplayProbe.cpp`**:
   - Currently `native_legacy_client_*`, `native_legacy_swap_validation_observed`, `native_legacy_transfer_observed`, `native_legacy_retirement_observed`, and `native_legacy_vsync_observed` only bump silent counters with zero `IOLog`. Adding concise rate-limited `IOLog`s guarantees immediate visibility in `m5-v10-live.log`!

---

## 4. Exact Action Plan for Next Session (`M5-v10` → Visible macOS 27.3 GUI!)

### Step 1 — Update `postmmu-diag/m5-gui/build_m5_kernel_and_pack.py`
Keep `vendor_boot_a-va47-m5-v9.img` untouched as rollback and output **`vendor_boot_a-va47-m5-v10.img`**!

1. **ADT Patch (`build_and_verify_m5_adt()`)**:
   - Under `/device-tree/arm-io`, append child node `disp0`:
     ```python
     disp0_node = [
         [
             ['name', b'disp0\x00'],
             ['device_type', b'display-subsystem\x00'],
             ['compatible', b'tb375fc,display\x00'],
         ],
         [],
     ]
     arm_io = next(ch for ch in root[1] if get_name(ch) == 'arm-io')
     if not any(get_name(ch) == 'disp0' for ch in arm_io[1]):
         arm_io[1].append(disp0_node)
     ```
   - Under `/device-tree/product`, set:
     ```python
     product = next(ch for ch in root[1] if get_name(ch) == 'product')
     set_prop(product, 'artwork-display-gamut', b'sRGB\x00')
     set_prop(product, 'ideal-screen-colorspace', b'sRGB\x00')
     set_prop(product, 'oled-display', struct.pack('<I', 0))
     ```
   - Verify `DarwinBoot.c` `AdtNode` C validator still passes (`ok == 1`).

2. **Build Fresh `m5-gui/libNativeLegacyDisplay.a` (instead of reusing `m3m4-combined/libNativeLegacyDisplay.a`)**:
   - Copy `upstream/drivers/GopFramebuffer/NativeLegacyDisplay.cpp` → `m5-gui/NativeLegacyDisplay.cpp` and patch:
     - `attachDisplayObject`: if `OSMetaClass::allocClassWithName("IODisplay")` returns `nullptr`, fall back to `OSMetaClass::allocClassWithName("AppleDisplay")`.
     - `startHardware`: try `provider->mapDeviceMemoryWithIndex(0, kIOMapWriteCombineCache)` first, falling back to `kIOMapInhibitCache`.
     - Add `IOLog` in `setDigitalOutMode` (`colorID=%u timingID=%u -> 0x%x`) and `startHardware` (`publishDisplayAttributes=%d hotplug=1`).
   - Copy `m3m4-combined/LegacyDisplayProbe.cpp` → `m5-gui/LegacyDisplayProbe.cpp` and patch:
     - Set `"dot-pitch"` (`uint32_t pitch = 273; OSData::withBytes(&pitch, 4)`) and `"BuiltIn"` (`kOSBooleanTrue`) on `provider` (keep `provider->attach(root); provider->start(root);` clean — `IOMobileFramebuffer` counts `IODeviceTree:/arm-io/disp0` and matches `NativeLegacyDisplay` via `IOServiceMatching("IOMobileFramebuffer")`).
     - Add rate-limited `IOLog`s in:
       - `native_legacy_client_enter` & `native_legacy_client_observed` (first 16 calls: `type`, `status`, client class name)
       - `native_legacy_swap_validation_observed` (first 16 accepts + first 16 rejects: `accepted`, `reason`, `surface`, plus read `kRequestMasks` / `kRequestRect0` / `kRequestRect1` / `kRequestDims` / `kRequestOptions` from `request`)
       - `native_legacy_transfer_observed` (first 16 calls + any non-zero status: `status`, `bytes`)
       - `native_legacy_retirement_observed` (first 10, then every 60th)
       - `native_legacy_vsync_observed` (log start/first tick)
   - Reuse `m3m4-combined/OriginalLegacyFramebufferABI.h`, `m3m4-combined/m4-bootargs.h`, `m3m4-combined/objs/original-bindings.o`, `m3m4-combined/objs/original-adapters.o`, and `m3m4-combined/objs/NativeGOPPresenter.late.o`, plus run `patch_object_vtable_and_init()` + `globalize_symbol_in_macho` + `llvm-objcopy --remove-section=__DATA,__mod_init_func` + `verify_prelinked_vtable()` (verbatim from `m3m4-combined/build-m3m4.py`)!
   - Link `m5-gui/libNativeLegacyDisplay.a`, run `emit_prelink` (verify `missing=0, stubbed=0`), run `apply-late-blocks-and-sdt.py`, pack and full-readback-verify `vendor_boot_a-va47-m5-v10.img`.

### Step 2 — Flash `vendor_boot_a-va47-m5-v10.img` & Capture `m5-v10-live.log`
1. Reconnect tablet via USB:
   - If still running `M5-v9` (`0525:a4a7` `/dev/cu.usbmodem*`): send `@@TB375FC_FASTBOOT@@` over serial for hands-free reboot into Fastboot.
   - Or boot tablet into Fastboot manually (Volume Down + Power) and detect passively via `ioreg -p IOUSB -l -w0`.
2. Flash **ONLY `vendor_boot_a`** (~205 seconds at 320 KiB/s):
   ```bash
   FB=/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear
   $FB -s HA227LJ3 getvar product   # MUST be P98300DA2
   $FB -s HA227LJ3 flash vendor_boot_a /Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/vendor_boot_a-va47-m5-v10.img
   $FB -s HA227LJ3 reboot
   ```
3. Capture `/dev/cu.usbmodem*` → `m5-v10-live.log` and check for:
   - `NativeLegacyDisplay: display object attached (kext 0)`
   - `NativeLegacyDisplay: client ... status=0x0` (`WindowServer` opened `IOMobileFramebufferUserClient`!)
   - `NativeLegacyDisplay: setDigitalOutMode(100, 1000) -> 0x0`
   - `NativeLegacyDisplay: swap validated ... transfer ok ... retired ...`
   - **Check physical tablet screen** for macOS 27.3 Progress Bar / Menu Bar / Recovery UI!

### Step 3 — Potential Follow-Up Watchpoints (If `M5-v10` Opens Display But Rejects Swaps)
The new `validateSwap` `IOLog` will immediately pinpoint any remaining compositor contract issue for `M5-v11`:
- **2nd hardware cursor layer** (`surfaces[1] != nullptr` → `reason=2`): force software cursor or composite cursor layer in `NativeLegacyDisplay`.
- **Non-zero `options` / partial-rect swap** (`reason=3`): inspect exact `rect0`/`rect1`/`options` words logged by `validateSwap`.
- **Unexpected pixel format** (`reason=4`, `surface rejected fmt=...`): e.g., `'b3a8'` if `QuartzCore` still requests 10-bit despite `sRGB`.
- **`IOTimeSyncClockManager` warning** (`Assert: orderedLookup->getCount() > 0`): non-blocking in `M5-v9`, only relevant if anything later stalls on network/clock sync.

---

## 5. Critical Operational & Safety Rules (MUST OBEY)

1. **NEVER re-flash `userdata`!** The `1.76 GB` `BaseSystem` APFS + `SHNGROOT` manifest @ `LBA 49,465,344` is permanently flashed and verified on UFS.
2. **NEVER modify `boot_a`, `init_boot_a`, or LUN2 primary/secondary GPT (`pgpt`/`sgpt`).** Only flash `vendor_boot_a` (`67,108,864` bytes) after checking `product == P98300DA2` on `-s HA227LJ3`.
3. **NEVER run official macOS `fastboot` or `fastboot devices`!** (`ClearPipeStallBothEnds` `0xe00002ed` wedges MT6897 LK USB gadget.)
   - Always use `/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear`.
   - Always check USB presence passively via `ioreg -p IOUSB -l -w0`.
   - Remember LK Fastboot has a **30s initial idle timeout** and transfers at `320 KiB/s` (~205s for `64 MiB`).
4. **NEVER run `pkill` or `killall`.** Keep `Tb375fcUfsTransport` 100% physically read-only (`SCSI READ(10)` `0x28` only).
5. **Strict Workspace Boundary**: Keep ALL edits inside `/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/` (plus handoff markdown at repo root). **NEVER** read/write/modify `local-artifacts/ipados27-bringup/`, `tb375fc-ipados27-progress/`, `TB375FC-IPADOS27-*`, root `.cache/xnu-work`, or shared root directories (`UniXNU/`, `Platforms/`, `Silicon/`, `Common/`, `uefi-tb375fc/`).

---

## 6. Key File Paths & Artifacts

- **M5 Builder Script**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/build_m5_kernel_and_pack.py`
- **M4 Display Builder (Reference for PAC patcher + vtable verifier)**: `local-artifacts/macos27-firstboot/postmmu-diag/m3m4-combined/build-m3m4.py`
- **Upstream GOP Display Driver**: `local-artifacts/macos27-firstboot/upstream/drivers/GopFramebuffer/NativeLegacyDisplay.cpp`
- **Current Display Probe Glue**: `local-artifacts/macos27-firstboot/postmmu-diag/m3m4-combined/LegacyDisplayProbe.cpp`
- **Current Flashed Image (`M5-v9`, SHA-256 `eea9fb87...`)**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/vendor_boot_a-va47-m5-v9.img`
- **`M5-v9` Verification Report**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/verification-m5-v1.json`
- **`M5-v9` Live Hardware Logs**:
  - `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m5-v9-live.log` (498 KB)
  - `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/m5-v9-live-part2.log` (23 KB)
- **Patched Fastboot Binary**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear`
- **`26C5035r` BaseSystem DMG (for dyld_shared_cache inspection)**: `local-artifacts/macos27-firstboot/out/ipsw/26C5035r/022-22253-021.dmg`
- **Known-Good M4 Rollback Image**: `local-artifacts/macos27-firstboot/postmmu-diag/m3m4-combined/vendor_boot_a-va47-m3m4-v5.img`
- **Stock Android `vendor_boot_a` Backup**: `local-artifacts/macos27-firstboot/current-stock/vendor_boot_a.img`
