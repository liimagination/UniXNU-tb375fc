# TB375FC macOS 27.3 Bring-Up — Handoff Document (2026-11-19, Milestone M5)

## 1. Executive Summary & Current Status

- **Target Hardware**: Lenovo Xiaoxin Pad Pro 12.7 (2025) / **TB375FC** (`MT6897` Dimensity 8300)
  - Fastboot Serial: `HA227LJ3` | Fastboot Product: `P98300DA2`
  - USB CDC-ACM Live Console: `0525:a4a7` (`tb375fc-xnu-log`, `/dev/cu.usbmodem*`)
- **Target OS**: macOS 27.3 (`26C5035r`, `xnu-12377.121.6`, `arm64e`, native 4 KiB granule)
- **Milestones Completed & Hardware-Verified**:
  - **M1**: 47-bit user VA fix (`pmap_user_va_bits`), EL0 `launchd` PID 1.
  - **M2**: Bidirectional USB CDC-ACM root shell (`tb375fc-macos27# `) + hands-free `reboot-to-fastboot` (`@@TB375FC_FASTBOOT@@` / `sysctl -w kern.msgbuf=19710003`).
  - **M3**: MT6897 `Tb375fcUfs` cold UFS 4.0 HS-G5 2x2 bring-up (`init rc=0`), 100% read-only `IOBlockStorageDevice`, `/dev/disk0` + 82 GPT slices (`/dev/disk0s1..disk0s82`).
  - **M4**: `NativeLegacyDisplay` (`IOMobileFramebufferLegacy` 483-slot PAC-aligned GOP display + `NativeGOPPresenter` + 60 Hz software vsync), `2944x1840` at `phys=0xfd619000`.
- **Milestone M5 Status (Current)**:
  - ✅ **M5.1**: Rootless `512 MiB` APFS `Data` seed built & verified (`data-m5a.raw` / `data-m5a.dbr`, UUID `A5D52703-375F-4D35-8D00-DA7A5EED2703`).
  - ✅ **M5.2**: `BaseSystem` APFS container (`1.76 GB`, UUID `FC4B5040-F65A-4655-9241-F8082AF5CA0A`) + `SHNGROOT` v1 manifest (`LBA 49,465,344` = `userdata` + `178 GiB`) **100% FLASHED TO TABLET UFS** (all slices `01/14..07/14` + `sub_01..sub_14` verified `Writing 'userdata' OKAY`). **Never needs to be re-flashed!**
  - ✅ **M5.3 / M5.4**: M5 kernel (`xnu-cdc-board-diag.macho`), `apple_boot_logo.h`, `XnuLz-m5.efi`, and `vendor_boot_a-va47-m5-v1.img` built and readback-verified.
  - ❌ **M5-v1 First Boot Failed Before USB CDC Enumeration**: After flashing `vendor_boot_a-va47-m5-v1.img` and running `fastboot reboot` (`23:51:46`), `MT65xx Preloader` enumerated briefly (`23:51:52`–`23:51:54`) and disconnected; **`0525:a4a7` (`tb375fc-xnu-log`) never enumerated**.

---

## 2. Root Cause Analysis of M5-v1 Boot Failure

### What Failed
In every working TB375FC kernel (`m3m4-v5`, `pid1-va47-shell-v1`, etc.), `tb375fc_cdc_xnu_init` runs at `STARTUP(EARLY_BOOT, STARTUP_RANK_LAST)` — within ~1 second of entering XNU — and immediately enumerates USB CDC `0525:a4a7`. Because `0525:a4a7` never appeared after `23:51:54`, the boot failed **before `EARLY_BOOT`** (either inside `DarwinBoot.efi` or during `arm_vm_init` / early platform init).

### Exact Diff Between Working M4 (`vendor_boot_a-va47-m3m4-v5.img`) and Failing M5-v1 (`vendor_boot_a-va47-m5-v1.img`)

All outer/inner FAT structures, `vendor_boot` offsets (`ramdisk_bytes=63653839`, `fat_offset_in_ramdisk=25913496`, `fat_bytes=36700160`), `DarwinBoot.efi` binary (`35,840` bytes), and `XnuLz.efi` kernel-size patch (`0x8834000`) were verified identical in structure. The **critical early-boot regressions** are in `m5-gui/kernel.macho.adt`:

| ADT Property | Working M4 (`m3m4-v5`, all 25+ verified boots) | Failing M5-v1 (`m5-gui/kernel.macho.adt`) | Risk / Failure Mechanism |
|---|---|---|---|
| `/chosen/darwinboot-memory-size` | `0x10000000` (**256 MiB**) | `0x56000000` (**1,376 MiB**) | **PRIMARY ROOT CAUSE**: Changes `DarwinBoot.efi` from `AllocateWindow(256 MiB)` to `AllocateSpan(1,376 MiB)`. |
| `/chosen/darwinboot-memory-excluded` | **Absent (`None`)** | **Present (`1,024 B`, 64 pairs)** | **PRIMARY ROOT CAUSE**: Activates `AllocateSpan` + `DescribeWindow` + `DarwinFlush` over `1,376 MiB` after `ExitBootServices`. Either `DescribeWindow`/`AllocateSpan` returns `EFI_LOAD_ERROR` (`DARWINBOOT: boot refused; firmware retained`), OR `DarwinFlush`/`arm_vm_init` touches MT6897 TZ/ATF/SCP firewalled DRAM mislabeled as conventional memory in LK's UEFI map → instant SError/reset before `EARLY_BOOT`. |
| `/chosen/darwinboot-loader-inputs` | **Absent (`None`)** | **Present (`64 B`)** | Untested on TB375FC UEFI (`LocateInputs` / `DarwinDescribeInputs`). |
| `/chosen/chip-id` | `0x0207` | `0x6050` | **SECONDARY SUSPECT**: Every working TB375FC ADT used `0x0207`. Changing to `0x6050` may break early platform/CPU matching. |
| `/chosen/memory-map/PackedRAMDisk` | `RAMDisk` (`ramblock-root` proved `PackedRAMDisk` works with `0x10000000`!) | `PackedRAMDisk` | `ramblock-root/kernel.macho.adt` already proved `PackedRAMDisk` works cleanly on `mem=0x10000000, excl=False`. |
| `XnuLz-m5.efi` `boot-args` | `-v serial=3 timebase-hz=24000000 use_contiguous_hint=0 rd=md0` | `serial=3 timebase-hz=24000000 use_contiguous_hint=0` | Removing `-v` hides early serial/screen text if needed, though `tb375fc_cdc_xnu_init` does not depend on `-v`. |

> **Evidence from workspace**: Scanning all 35 `.adt` files in `postmmu-diag/` confirmed that **100% of working TB375FC boots** (including `ramblock-root/kernel.macho.adt` with `PackedRAMDisk=True`) used `mem=0x10000000` (`256 MiB`) and `excl=False`. `m5-gui/kernel.macho.adt` is the **only** ADT ever built with `mem=0x56000000` and `excl=True`.

---

## 3. Immediate Next Steps (M5-v2 Recovery Plan)

> **DO NOT RE-FLASH `userdata`!** The `1.76 GB` `BaseSystem` APFS container + `SHNGROOT` manifest is already permanently written to UFS LUN2 at `LBA 49,465,344`. Only `vendor_boot_a` (~3 minutes) needs to be updated.

### Step 1 — Build `vendor_boot_a-va47-m5-v2.img` (Safe ADT)
Edit `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/build_m5_kernel_and_pack.py` (`build_and_verify_m5_adt()`):
1. Revert `/chosen/darwinboot-memory-size` to `0x10000000` (256 MiB) — matching all 25+ working boots.
2. **Remove** `/chosen/darwinboot-memory-excluded` and `/chosen/darwinboot-loader-inputs`.
3. Keep `/chosen/chip-id` as `0x0207` (matching `m3m4-v5`).
4. Keep `/chosen/memory-map/PackedRAMDisk` (already proven working in `ramblock-root`), `/chosen/root-matching`, `/chosen/boot-uuid`, `/chosen/apfs-preboot-uuid` (`FC4B5040-F65A-4655-9241-F8082AF5CA0A`), `/chosen/text-fixups`, and `root/secure-root-prefix` removed.
5. Re-pack `vendor_boot_a-va47-m5-v2.img` (takes ~10 seconds; kernel binary does not even need recompiling if only ADT changes, though running `build_m5_kernel_and_pack.py` is fast).
   - *Note*: If more than 256 MiB RAM is later needed for `WindowServer` / `dyld_shared_cache` after USB CDC & `BaseSystem` mount are verified, probe the UEFI memory map via `DarwinBoot` / XNU CDC logs first rather than blindly setting `0x56000000` (`1,376 MiB`)!

### Step 2 — Flash ONLY `vendor_boot_a-va47-m5-v2.img` (~205 seconds)
Use the patched `fastboot-noclear` binary (see Section 4 for macOS USB rules):
```bash
FB=/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear
$FB -s HA227LJ3 getvar product   # MUST be P98300DA2
$FB -s HA227LJ3 flash vendor_boot_a /Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/vendor_boot_a-va47-m5-v2.img
$FB -s HA227LJ3 reboot
```
*(Fallback rollback image if ever needed: `/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m3m4-combined/vendor_boot_a-va47-m3m4-v5.img`.)*

### Step 3 — Capture USB CDC Boot Log
Wait ~20–25 seconds after `fastboot reboot` (15s `unixnu.toml` menu timeout + 5s LZMA decompress + XNU `EARLY_BOOT`), then capture `/dev/cu.usbmodem*` (`tb375fc-xnu-log`) and verify:
1. `[tb375fc-cdc]` enumerates and Apple Boot Logo renders on the `2944x1840` screen.
2. `Tb375fcUfs` discovers `SHNGROOT` at `LBA 49,465,344`, SHA-256 matches, publishes `"BaseSystem"`.
3. `NativeRamBlock` attaches `PackedRAMDisk` (`data-m5a.dbr`, `512 MiB` sparse APFS `Data`).
4. `bsd_init` mounts `BaseSystem` root + `native_owner_macos_data_prepare` mounts `/System/Volumes/Data` + firmlinks.
5. `launchd` -> `WindowServer` starts on `NativeLegacyDisplay` (`CompositorSW`).

---

## 4. Critical macOS + MT6897 Fastboot Operational Rules (Learned the Hard Way!)

1. **NEVER run official `fastboot` or `fastboot devices`!**
   - Official macOS `fastboot` sends two `ClearPipeStallBothEnds` (`CLEAR_FEATURE(ENDPOINT_HALT)`) control transfers that wedge MT6897 LK's `mtu3` USB gadget (`status 0xe00002ed`).
   - **Always use**: `/Users/imagination/Documents/Unixnu/local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear` (both `ClearPipeStallBothEnds` calls at `0x5c7bf` and `0x5c7f9` patched to `xor %eax,%eax; nop x4` and ad-hoc signed).
   - Check USB presence passively via `ioreg -p IOUSB -w0` (zero USB packets sent).
2. **Stop `adb` server and close `ChatGPT` / `Chrome` WebUSB before flashing**:
   - `adb` server polls USB every 1.0s; `ChatGPT` (`pid 485`) and `Chrome` grab exclusive `AppleUSBHostUserClient` locks on `Android@14a00000`. Run `adb kill-server` if `adb` is running.
3. **MT6897 Fastboot Transfer Speed & Battery**:
   - LK Fastboot transfers at a fixed `320 KiB/s` (`3.200s` per `1 MiB` `WritePipe` call) and only requests `256 mA` USB power (`UsbPowerSinkAllocation = 256`).
   - A `64 MiB` `vendor_boot_a` flash takes exactly **`205 seconds` (~3.4 minutes)**.
   - LK Fastboot has a **30-second initial idle timeout** if no command is sent after entering Fastboot; send `getvar product` promptly once `FASTBOOT mode...` appears.
4. **Do NOT attempt `fastboot reboot fastboot` (`fastbootd`)**:
   - `init_boot_a` and `boot_a` on this tablet hold the UEFI (`XnuLz`) boot stage. Never modify `boot_a`, `init_boot_a`, or LUN2 primary/secondary GPT (`pgpt`/`sgpt`).

---

## 5. Key File Paths (All Inside `local-artifacts/macos27-firstboot/`)

- **M5 Build & Pack Script**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/build_m5_kernel_and_pack.py`
- **M5 Storage Image Builder**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/build_m5_storage_images.py`
- **Patched Fastboot Binary**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/fastboot-noclear`
- **M5-v1 Verification Report**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/verification-m5-v1.json`
- **M5-v1 Image (Failing ADT)**: `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/vendor_boot_a-va47-m5-v1.img`
- **M5 `userdata` Sparse Slices (Already Flashed 100%)**:
  - `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/slices/slice_01.sparse.img` .. `slice_07.sparse.img`
  - `local-artifacts/macos27-firstboot/postmmu-diag/m5-gui/slices_64m/sub_01.sparse.img` .. `sub_14.sparse.img`
- **M4 Known-Good Rollback Image**: `local-artifacts/macos27-firstboot/postmmu-diag/m3m4-combined/vendor_boot_a-va47-m3m4-v5.img`
- **Stock Android `vendor_boot_a` Backup**: `local-artifacts/macos27-firstboot/current-stock/vendor_boot_a.img`
- **Strict Scope Boundary**: Never read/write/modify `local-artifacts/ipados27-bringup/`, `tb375fc-ipados27-progress/`, `TB375FC-IPADOS27-*`, root `.cache/xnu-work`, or shared root directories (`UniXNU/`, `Platforms/`, `Silicon/`, `Common/`).
