# TB375FC Zero-Local-Files Resume & macOS 27 Migration Guide

**Updated**: 2026-12-15 (+08:00)  
**Target Hardware**: Lenovo Xiaoxin Pad Pro 12.7 2025 (**TB375FC**, MT6897 / Dimensity 8300, Mali-G615 MC5 Arch 11.8 `gpu_id=0xb8a31030`, 8 GiB LPDDR5X, 256 GB UFS 4.0 LUN2, 2944×1840 120/144 Hz Dual-DSI Tianma NT36532, 4× AW883xx SmartPA, MT6637 Wi-Fi 6 / BT)  
**Device Serial**: `HA227LJ3` (active slot `a`, bootloader unlocked; currently restored to stock Android as of 2026-12-13 23:40)

This guide enables a brand-new Mac / fresh agent session with **ZERO local files** to immediately:
1. Continue **macOS 27.3 (`26C5035r`)** development (and port our battle-tested iPadOS 27 `v20at` NativeMali + hardware drivers onto macOS 27),
2. Resume **iPadOS 27.0.1 (`24A446`)** (`v20at` → `v20au`), or
3. Perform an emergency **Stock Android** restore from anywhere.

---

## 1. GitHub Repositories & Releases Map

| Repository / Release | Visibility | Branch / Tag | Purpose |
|---|---|---|---|
| `https://github.com/liimagination/UniXNU-tb375fc` | Public (DMCA-clean) | `feat/ipados27-nativemali-120hz` | All clean-room original/MIT/BSD drivers (`v20at` NativeMali-G615, `air-to-valhall-v11`, `csf-mali-v11`, `metal-plan`, VDEC, Audio, Wi-Fi 6, BT, Backlight, Touch/Stylus, 120 Hz DSI, ArmCpu, UFS, UniShelf `v1.1.0`, `tb375fc-ipa-install`, `m2d-root` scripts, `UniXNU` local diffs, docs). Zero Apple/MTK/Novatek proprietary binaries or private keys. |
| `https://github.com/liimagination/UniXNU-tb375fc` | Public (DMCA-clean) | `feat/mali-panvk-m2v2` | Historical macOS 27 Boot 161 PanVK + m2v2 clean-room baseline. |
| `https://github.com/liimagination/UniXNU-tb375fc-private-backup` | **Private** | `main` & `backup/ipados27-v20at` | Complete self-contained backup: macOS 27 Boot 161/162/70 + iPadOS 27 `v20at` sources, `m2d-root` drivers/scripts, `m2d-bootstrap/` (`DarwinBoot*.efi`, `XnuLz.efi`, `ipados27-data-seed-64g.dbr`, policies, ADT, trustcache, VerifiedRoot dev key), `macos27-board/` (`tb375fc_defconfig`, `tb375fc.dts`, `live-fdt.dtb`, `pack-vendor-fat.py`), `firmware/` (`mali_csffw.bin`, Novatek touch FW), `prebuilt-gpu/`, `prebuilt-kernel/`, `unixnu-local-patches/`, and all handoff docs. |
| Private Release `ipados27-v20at` | **Private** | `ipados27-v20at` | Uncompressed flash-ready `vendor_boot_a-ipados27-nativemali-120hz-v20at.img` (`64 MiB`), `boot-payload.img`, `NativeAdrenoMetal-v20at.bundle.tar.gz`, `ShengAudio-v20at.driver.tar.gz`, `UniShelf-v1.1.0.ipa`, `tb375fc-ipa-install-v20at`, `live-cdc-nativemali-120hz-v20at.log.gz`, `SHA256SUMS-v20at.txt`. |
| Private Release `macos27-boot162` | **Private** | `macos27-boot162` | Uncompressed flash-ready macOS 27.3 Desktop Boot 162 (`vendor_boot_a-desktop-tier3-boot162.img`) + Boot 161 (`vendor_boot_a-desktop-tier3-boot161.img`), `boot-payload.img`, `macos-data-seed-128g.dbr`, `SHA256SUMS-macos27.txt`. |
| Private Release `tb375fc-stock-android-recovery` | **Private** | `tb375fc-stock-android-recovery` | Emergency stock Android restore kit: `boot_a.stock.img` (`64 MiB`), `vendor_boot_a.stock.img` (`64 MiB`), `init_boot_a.before-payload.img` (`8 MiB`), `fastboot-noclear` (macOS binary), `SHA256SUMS-stock.txt`. |

> **What is intentionally NOT on GitHub (and how to re-acquire it on any clean Mac)**:
> - Apple public IPSWs / DMGs (`iPadOS 27.0.1 24A446` ~15 GB, `macOS 27.3 26C5035r` ~16 GB): re-download directly from Apple CDN using `fetch_24a446_roots.py` or `UniXNU`'s `./unixnu fetch`!
> - Intermediate build outputs (`*.o`, `*.cpo`, Cargo `target/`, `ipados27-m2d-fileset.macho` 96 MB, `kernel.macho` 136 MB): regenerated reproducibly from upstream `UniXNU` + `source/unixnu-local-patches/` + our build scripts.
> - On-device UFS LUN2 partitions: your tablet ALREADY has the 14.67 GiB iPadOS 27 VerifiedRoot, 64 GiB iPadOS 27 APFS Data, 128 GiB macOS 27 APFS Data, and stock Android `userdata` safely persisted on UFS LUN2!

---

## 2. Starting macOS 27 Work Without Any Local Files (Next Phase!)

### Step 1: Clone the Private Backup + Upstream UniXNU
```bash
mkdir -p ~/Unixnu-fresh && cd ~/Unixnu-fresh
git clone https://github.com/liimagination/UniXNU-tb375fc-private-backup.git backup
git clone --recursive https://github.com/UniXNU/UniXNU.git upstream-macos27
# Optional: check out the exact Boot 161/162 UniXNU base commit and apply local diff
cd upstream-macos27
# Base commit recorded in backup/source/unixnu-local-patches/macos27-upstream-commit.txt
# Apply backup/source/unixnu-local-patches/macos27-upstream.patch & macos27-xnuprelink.patch
```

### Step 2: Flash macOS 27.3 Boot 162 (or Boot 161) Instantly from Release
Download `macos27-boot162` release assets from `https://github.com/liimagination/UniXNU-tb375fc-private-backup/releases/tag/macos27-boot162` (and `fastboot-noclear` from `backup/prebuilt-gpu/fastboot-noclear` or `tb375fc-stock-android-recovery` release):
```bash
FB=./backup/prebuilt-gpu/fastboot-noclear
$FB -s HA227LJ3 flash boot_a boot-payload.img
$FB -s HA227LJ3 flash vendor_boot_a vendor_boot_a-desktop-tier3-boot162.img
$FB -s HA227LJ3 reboot
```
- `boot162` (`SHA-256 f8b72ab2...`) boots all the way to macOS 27.3 Desktop with USB CDC shell (`cdc-sh`), Finder, Mali-G615, Wi-Fi 6 (`en0`), and 128 GiB persistent UFS LUN2 APFS Data.
- `boot161` (`SHA-256 cb822c07...`) is the preserved golden reference right before `boot162`.

### Step 3: High-Leverage Drivers Ready to Port from iPadOS 27 `v20at` → macOS 27!
During iPadOS 27 bring-up (`v20a → v20at`), we replaced the early macOS 27 PanVK+m2v2 stack and solved EVERY major MT6897 hardware bring-up challenge. All of these are now cleanly backed up in `backup/source/ipados27-nativemali/`:

| Subsystem | iPadOS 27 `v20at` Source Path (in `backup/source/ipados27-nativemali/`) | Why Port to macOS 27 |
|---|---|---|
| **GPU (Pure NativeMetal-on-Mali-G615)** | `air-to-valhall/` (`v11`), `csf-mali-v11/`, `rust/`, `schema/`, `objc/NativeMaliMetalV2.mm`, `kdriver/Tb375fcMaliDriver.cpp` | Direct AIR → Valhall CSF v11 (eliminates PanVK + m2v2 overhead!), `111/119 r=32`, 52 ETC2/ASTC formats, `fmt=540 CrYCb8` NEON, `0` MMU faults across 48k+ flips, `1400 MHz` BURST / `265 MHz @ 0.60 V` IDLE + GPUEB `ACTIVE_SLEEP`. |
| **120 Hz Dual-DSI Display & True Standby (`-3.35 W`)** | `kdriver/NativeLegacyDisplay.cpp`, `gop-m3/`, `kdriver/Tb375fcBacklight.cpp` | Locked `119.34 Hz` zero-copy flip (`dt=8380 us`), MIPI DCS `0x28/0x10` true standby sleep (`-3.35 W`), dual `@0x36` I2C13/I2C3 backlight control. |
| **Hardware Video Decode (MT6897 VDEC)** | `vdec/Tb375fcVdec.cpp`, `vdec/Tb375fcVideoToolbox.mm` | Lock-free H.264/HEVC 1080p/4K hardware decode (`avgDec=3.5–8.1 ms`, native `'420v'`, `0` frame drops). |
| **Quad-Speaker Audio (4× AW883xx + AFE)** | `kdriver/Tb375fcAudio.cpp`, `audio-m9/`, `audio-hal/ShengAudioPlugIn.c` | Full MT6897 AFE + 4× AW883xx SmartPA + CoreAudio HAL with automatic idle `pd=1` amp power-down. |
| **Wi-Fi 6 (MT6637) & Bluetooth** | `wifi-m6/`, `kdriver/Tb375fcWifiNet.cpp`, `bt-m8/`, `kdriver/Tb375fcBluetooth.cpp` | Stable native `en0` Wi-Fi 6 (`135k+ rx, 0 err/drop`) & native HCI Bluetooth. |
| **Touch + Stylus + Hardware Buttons** | `touch-m4/`, `kdriver/Tb375fcTouchProbe.cpp`, `kdriver/Tb375fcButtonsProbe.cpp` | NT36532 EINT9 + E-core CPU 2 worker + Lenovo/Apple Pencil HID + volume/power buttons. |
| **CPU Scheduler & Power** | `kdriver/ArmCpu.cpp`, `kdriver/build_nativemali_kernel.py` | MT6897 OPP table (`1000/1200/1400..3350 MHz`), DRAM DVFS (`3094/8528`), Big-core QoS steering, battery/charger (`PWR:LOG`). |

> **Recommended macOS 27 Upgrade Order**:
> 1. Verify Boot 162 boots cleanly on your current tablet (and update to latest upstream `UniXNU` macOS 27 profile if needed).
> 2. Swap macOS 27 GPU stack from PanVK+m2v2 to **`NativeMaliMetalV2` (`air-to-valhall-v11` + `csf-mali-v11` + `metal-plan` + `Tb375fcMaliDriver`)** — instant jump in Desktop/WindowServer 120 Hz smoothness and shader reliability!
> 3. Port `Tb375fcAudio` + `ShengAudioPlugIn`, `Tb375fcBacklight`, `NativeLegacyDisplay` (`dsi-sleep=1`), `Tb375fcBluetooth`, and `Tb375fcVdec` from `ipados27-nativemali/`.

---

## 3. Resuming iPadOS 27 (`v20at` → `v20au`) Without Local Files

1. **Flash `v20at` directly**: Download `vendor_boot_a-ipados27-nativemali-120hz-v20at.img` + `boot-payload.img` from Private Release `ipados27-v20at`, verify `SHA256SUMS-v20at.txt`, and flash via `fastboot-noclear` (`boot_a` + `vendor_boot_a`).
2. **Full rebuild from zero local files**:
   - Clone `UniXNU` at commit `7307c26` + apply `backup/source/unixnu-local-patches/ipados27-*`.
   - Re-download Apple `24A446` IPSW/DMGs via `backup/source/ipados27-nativemali/m2d-scripts/fetch_24a446_roots.py`.
   - Copy `backup/source/m2d-bootstrap/*` (`DarwinBoot*.efi`, `XnuLz.efi`, `ipados27-data-seed-64g.dbr`, `keys/owner.*`, `kernel.macho.adt`, `kernel.macho.trustcache`) into `m2d-root/`.
   - Build Metal bundle (`build_native_mali_bundle.py`), kernel (`build_nativemali_kernel.py`), and pack (`pack_m2d.py` with Python 3.12).
3. **First two fixes queued for `v20au` (already 100% root-caused — see `notes/TB375FC-IPADOS27-HANDOFF.md` §0.0 三)**:
   - **Fix `Files` "我的 iPad" crash (`far=0x10`, `TNode::GetNodeFromPath + 692`)**: Sync `vfs_attrlist.c` (`ATTR_CMN_FSID`/`ATTR_CMN_DEVID`) with `vfs_syscalls.c` (`native-union-statfs-fsid.patch`) so `getattrlist("/")` and `getfsstat64()` agree on `f_fsid` and `TGlobalNodes::BootNode()` stops caching `NULL` (also fixes `DockFolderViewService`!).
   - **Fix UniShelf `导入 .ipa` no-op (`v1.1.1`)**: Restore `group.com.apple.DocumentManager` / `group.com.apple.FileProvider.LocalStorage` App Groups, switch to direct UIKit `UIDocumentPickerViewController` + error alert, and add direct `.ipa` URL download + built-in Wi-Fi web upload + `127.0.0.1:8766/scan`.
   - **Polish GPUEB `ACTIVE_SLEEP`**: Gate `gpuebEnsureAwake("ext")` in `Tb375fcMaliDriver.cpp` strictly to MMIO-touching selectors to stop ~2 Hz wake ping-pong during Screen-OFF.

---

## 4. Emergency Stock Android Restore (From ANY Mac)

Download all assets from Private Release `tb375fc-stock-android-recovery`:
```bash
shasum -a 256 -c SHA256SUMS-stock.txt
chmod +x fastboot-noclear
./fastboot-noclear -s HA227LJ3 flash boot_a boot_a.stock.img
./fastboot-noclear -s HA227LJ3 flash vendor_boot_a vendor_boot_a.stock.img
# Only needed if init_boot_a was ever modified:
# ./fastboot-noclear -s HA227LJ3 flash init_boot_a init_boot_a.before-payload.img
./fastboot-noclear -s HA227LJ3 reboot
```

---

## 5. Non-Negotiable Hardware Safety Guardrails (TB375FC / MT6897)

- **NEVER** use `fastboot flash userdata` or standard `fastboot` (always use `fastboot-noclear` — stock MediaTek `fastboot` can corrupt sparse/clear paths).
- **NEVER** write `disp_pwm0 + 0x08` (`0x14008008`) or pull panel power rails low during standby.
- **NEVER** drop `SLEEP` CPU OPP below `1000/1200/1400 MHz`, set `IOPMrootDomain` `gSleepDisabledFlag=0`, or call PSCI `CPU_SUSPEND` (returns `-2` without MCUPM FW).
- **NEVER** modify `pack_m2d.py` (`SHA-256 095737f38aa4e8d0ee000cb68e5110eee96812d17115b4210da4c6cbefbc3a95`).
- Keep speakers muted (`vol=0 cur=0`) during unattended hardware tests.
