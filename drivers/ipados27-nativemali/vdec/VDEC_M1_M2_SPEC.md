# MT6897 (TB375FC) Hardware Video Decode (VDEC M1 / M2) Register & ABI Specification

Reverse-engineered directly from stock Android kernel modules and live device tree extracted from this exact Lenovo Xiaoxin Pad Pro 12.7 (2025) TB375FC (`MT6897`):
- `bench/android-extract/vcp_a.img` (6,291,456 B MKIMG)
- `bench/android-extract/modules/vcp.ko`, `mtk-mbox.ko`, `mtk_tinysys_ipi.ko`, `mtk_rpmsg_mbox.ko`, `mtk-vcodec-dec-v2.ko`, `mtk-vcodec-common.ko`
- `live-fdt.dts` (`vcp@1ec00000`, `vdec@16000000`, `mblock-36-me_vcp_reserved`, `power-controller@1c001000`, `iommu@1e810000`, `iommu@1e802000`)

---

## 1. Architecture Overview (MT6897 VDEC + VCP RV55)

On MT6897, MediaTek replaces the older userspace VCU daemon with **VCP (Video Co-Processor)**, a dual-hart RISC-V (`RV55`, `core-nums = 1`, `twohart = 1`) microcontroller running MediaTek TinySys firmware (`vcp_a.img`). The AP kernel (`mtk-vcodec-dec-v2.ko`) communicates with VCP over **TinySys Mailbox 0** (72-byte / 18-word shared SRAM channel) using the `vdec_vcp_ipi_msg` wire protocol (`AP_IPIMSG_DEC_*` `0xA000..`, `VCP_IPIMSG_DEC_*` `0xB000..` / `0xC000..`, `AP_IPIMSG_DEC_*_ACK` `0xD000..`).

Hardware decoding uses a two-stage pipeline (`mediatek,ipm = 2`, dual-core LAT + CORE):
- **LAT (Look-Ahead / entropy / cabac / tile parse)**: `VDEC_LAT_MISC` (`0x16010000`), `VDEC_LAT_VLD` (`0x16011000`), `VDEC_LAT_AVC_VLD` (`0x16012000`), `VDEC_AV1_VLD` (`0x16015800`), `VDEC_SOC_GCON` (`0x1600f000`), `smi-larb5` (`0x1600d000`), PD 12 (`VDE0`), GIC SPI `0x2c0` (704).
- **CORE (MC / MV / reconstruction / UFO / PP)**: `VDEC_VLD` (`0x16020000`), `VDEC_MC` (`0x16021000`), `VDEC_AVC_VLD` (`0x16022000`), `VDEC_MV` (`0x16023000`), `VDEC_MISC` (`0x16025000`), `VDEC_SYS` (`0x1602f000`), `smi-larb4` (`0x1602e000`), PD 13 (`VDE1`), GIC SPI `0x2bd` (701).
- Supported formats (from stock `media_codecs_c2.xml` & `vcp_dec_ipi_handler`): **H.264 (AVC)**, **H.265 (HEVC)**, **VP9**, **AV1** up to 4096×2176, **HEIF** up to 16383×16383.

---

## 2. VCP MMIO Physical Map & Register Offsets

All physical bases verified from `live-fdt.dts` (`vcp@1ec00000`) and `vcp.ko` (`vcp_device_probe`, `vcpreg` struct, `vcp_dump_last_regs`, `reset_vcp`, `vcp_l1c_flua`).

### 2.1 Core VCP MMIO Regions

| Region (`reg-names`) | Physical Base | Size | `vcpreg` Offset | Key Verified Registers |
|---|---:|---:|---:|---|
| `vcp_sram_base` | `0x1EA00000` | `0x40000` (256 KiB) | `+0x00` | `+0x0000` region info, `+0x0300` loader, `+0x2000` RV55_A image |
| `vcp_cfgreg` | `0x1EC24000` | `0x1000` | `+0x08` | `+0x00` `SYS_CTRL`, `+0x08` `SLP_PROT_EN`, `+0x18` `R_SEMAPHORE` (bit `(flag<<1)\|1`), `+0x94` `VCP_TO_SPM_REG` (AP writes `0xFF` on READY, `0x0` in `vcp_clr_spm_reg`), `+0x1B0` `DDREN_NEW_CTRL`, `+0x1B8` `DDREN_NEW_CTRL2`, `+0x1BC` `APSRC_CTRL2` |
| `vcp_cfgreg_core0` | `0x1EC30000` | `0x1000` | `+0x20` | `+0x00` `R_CORE0_SW_RSTN_CLR`, `+0x04` `R_CORE0_SW_RSTN_SET`, `+0x20/+24/+28/+2C` `CLK_SYS/BUS/APSRC/DDREN_REQ`, `+0x44` `R_CORE0_MEM_BASE`, `+0x48` `R_CORE0_MEM_SIZE`, `+0x54` hart0 status/ready, `+0x58` hart1 status/ready (`twohart=1`), `+0x70` `CORE0_STATUS` (stopped=`0x7` when `twohart=1`, `0x3` otherwise), `+0x80/+84/+88` hart0 `MON_PC/LR/SP`, `+0xD0/+D4/+D8` latched PC/LR/SP, `+0x160/+164/+168` hart1 `MON_PC/LR/SP`, `+0x170/+174/+178` hart1 latch |
| `vcp_intc_core0` | `0x1EC32000` | `0x1000` | `+0x28` | `+0x00..0x08` `IRQ_STA[0..2]`, `+0x18..0x20` `IRQ_EN[0..2]`, `+0x30..0x38` `IRQ_WAKEUP_EN[0..2]` |
| `vcp_pwr_ctl` | `0x1EC37000` | `0x1000` | `+0x30` | `+0x00` `SLP_EN`, `+0x68` `PWR_STATUS` |
| `vcp_cfgreg_core1` | `0x1EC40000` | `0x1000` | `+0x38` | Unused (`core-nums = 1`, `twohart = 1` on MT6897) |
| `vcp_bus_debug` | `0x1EC51000` | `0x1000` | `+0x50` | `+0x00` `BUS_DBG_CON`, `+0x408 + 4*i` (`bus-debug-num-ports = 13`) |
| `vcp_bus_tracker` | `0x1EC52000` | `0x1000` | `+0x58` | `+0x00..0x5C` tracker ctrl, `+0x100..` AR/AW logs |
| `vcp_l1creg` | `0x1EC60000` | `0x40000` | `+0x18` | `vcp_l1c_flua(id)`: `base + id*0x3000 + 0x4`: `val = (val & ~0x1E) \| 0x13` |
| `vcp_cfgreg_sec` | `0x1ECA5000` | `0x04` (full block `0x110`) | — | Secure-world VCP config + `mbox0..4_init` at `0x1ECA5020..0x1ECA5030` |
| `vcp_cfgreg_mmu` | `0x1E820000` | `0x04` | — | VCP MMU remap register |

### 2.2 VCP Platform Properties (`vcp@1ec00000`)
- `core-0 = "enable"`, `core-nums = 1`, `twohart = 1`, `vcp-hwvoter = "disable"`, `vcp-ao-feature` **absent** (`vcp_ao = 0` on MT6897).
- `vcp-sram-size = 0x40000` (256 KiB), `vcp-dram-size = 0x800000` (8 MiB), `mbox-count = 5`.
- `power-domains = <0x40 0x08>` → `power-controller@1c001000` (`mt6897-scpsys`) domain **8** (`MT6897_POWER_DOMAIN_MM_PROC_DORMANT`), parent `MMINFRA` (`mminfra_config@1e800000`, `hw-voter@10320000`).
- `clocks = <0x1a 0x4e, 0x1a 0x74, 0x1a 0xb9>` on `topckgen@10000000` (`clock-names = "mmup-sel", "mmup-clk", "mmup-26m"`).
- `fmeter-ck = 0x52`, `fmeter-type = 2`.
- `mediatek,smi = <0x99 0xa4>`: `mmsram-smi-2x1-sub-comm4@1e80e000` & `smi-mdp-2x1-subcommon@1e80c000`.
- `iommus = <0xda 0x50560>` (MDP-IOMMU `0x1E810000`, port `M4U_PORT_VDEC_VIDEO_UP_SEC`; `vcp-iommu-sec` uses `0x40560` NOR), `dma-ranges = <0x01 0x00 0x01 0x00 0x01 0x00>` (4 GiB window at `0x1_0000_0000`).
- GIC SPIs (`interrupts`): `0x359` (857, `wdt`), `0x35a` (858, `reserved`), `0x35b..0x35f` (859..863, `mbox0..mbox4`).

### 2.3 Reserved DRAM (`me_vcp_reserved`) & Shared DMA Memory (`vcp-mem-tbl`)

1. **Firmware Reserved DRAM (`mblock-36-me_vcp_reserved`)**:
   - Physical range: **`0xBEB00000` – `0xBF2FFFFF`** (`size = 0x800000`, 8 MiB, `no-map` in Android FDT).
   - `0xBEB00000 .. 0xBF0FFFFF` (6 MiB): **LK2 + TF-A decrypted/verified VCP RV55 DRAM image** (EMI-MPU protected).
   - `0xBF100000 .. 0xBF2FFFFF` (2 MiB, `vcp-secure-dump-offset = 0x600000`, `size = 0x200000`): TF-A secure coredump buffer (`vcp_sec_dump_base_phys`).
   - **XNU Safety Warning**: `tb375fc-ipados27.dts` currently declares `memory@40000000` (`8 GiB`) without an explicit `/reserved-memory` child for `0xBEB00000`. Ensure Mu-Silicium/UEFI memory map excludes LK2 mblock `0xBEB00000..0xBF2FFFFF` (EMI-MPU protected; AP writes/reads may SError or corrupt VCP firmware).

2. **AP↔VCP Shared Working/VSI Memory (`vcp-mem-tbl`, `vcp_reserve_memory_ioremap`)**:
   - Stock `vcp.ko` allocates 11 regions from `mtk_mm-uncached` DMA heap mapped through MDP-IOMMU (`vcp-mem-tbl` in `live-fdt.dts`):
     | Index | Size | Role |
     |---:|---:|---|
     | `0` | `0x078000` (480 KiB) | **`VDEC_MEM_ID`** (shared VDEC VSI / query-cap output / driver shared struct; `+0x70000` = VDEC debug/log) |
     | `1` | `0x012000` (72 KiB) | **`VENC_MEM_ID`** (allocated contiguously after `[0]` in single `0x20A000` buffer) |
     | `2` | `0x180000` (1.5 MiB) | **`VCP_A_LOGGER_MEM_ID`** (`VCP_VSI_LAST_LOG`, allocated contiguously after `[1]` in same `0x20A000` buffer) |
     | `3` | `0x000400` (1 KiB) | VDEC VCP data / property buffer (`set_vdec_vcp_data` & `0xC005/sub=6`) |
     | `4` | `0x000400` (1 KiB) | VENC VCP data / property buffer |
     | `5` | `0x000400` (1 KiB) | VDEC VCP log-config buffer (`set_vdec_vcp_data` & `0xC005/sub=6`) |
     | `6` | `0x000400` (1 KiB) | VENC VCP log-config buffer |
     | `7` | `0x100000` (1 MiB) | General VCP working / MMDVFS / feature buffer |
     | `8` | `0x001000` (4 KiB) | Misc shared page |
     | `9` | `0x001000` (4 KiB) | Misc shared page |
     | `10` | `0x000000` (or dump size) | Optional dump slot (maps to `vcp_sec_dump_base_phys` when `vcp-secure-dump = 1`) |
   - `vcp_reserve_memory_ioremap` computes `vcp_mem_base_phys = min(mblock[i].iova)` and `vcp_mem_size = max(mblock[i].iova + size) - vcp_mem_base_phys`.
   - **`R_CORE0_MEM_BASE` (`0x1EC30044`) encoding** (verified in `reset_vcp` `0x2484..0x2498` and `vcp_sys_reset_ws` `0x3a0c..0x3a18`):
     ```c
     uint32_t encoded_base = (uint32_t)(vcp_mem_base_phys & 0xFFFFFFFFULL) |
                             (uint32_t)((vcp_mem_base_phys >> 32) & 0xFULL);
     writel(encoded_base, vcp_cfgreg_core0 + 0x44);
     writel((uint32_t)vcp_mem_size, vcp_cfgreg_core0 + 0x48);
     ```
     Note: Since `vcp_mem_base_phys` is page-aligned (`bits[11:0] == 0`), bits `[35:32]` of the 36-bit bus address are packed into register bits `[3:0]`.

---

## 3. Exact ARM64 SMC ABI (`vcp.ko` → `__arm_smccc_smc`)

All SMC call sites in `vcp.ko` were disassembled (`vcp_enable_pm_clk`, `vcp_disable_pm_clk`, `vcp_enable_dapc`, `vcp_disable_dapc`, `reset_vcp`, `vcp_sys_reset_ws`, `init_module`, `vcp_aed`, `vcp_logger_ctrl_handler`). All calls use `smc #0` with unused argument registers `x3..x7 = 0`.

### 3.1 `MTK_SIP_TINYSYS_VCP_CONTROL = 0xC200052C`

| `x0` (FID) | `x1` (Sub-cmd) | `x2` | `x3` | `x4` | Purpose & Call Sites | Expected Return (`x0`) |
|---|---|---|---|---|---|---|
| `0xC200052C` | `0` (`DUMP_START`) | `0` | `0` | `0` | Start TF-A secure VCP RAM dump (`vcp_aed`) | `0` = OK |
| `0xC200052C` | `1` (`DUMP_POLLING`) | `0` | `0` | `0` | Poll TF-A secure dump progress (`vcp_aed`) | `0` = done, `-5` (`-EIO`) = error, `>0` = retry delay (ms) |
| `0xC200052C` | `2` (`RESET_SET`) | `1` (or `0`) | `0` | `0` | Assert VCP core reset (`CORE0_SW_RSTN_SET`). Called with `x2=1` in `vcp_disable_pm_clk`, `vcp_disable_dapc`, `init_module` (if `vcp_ao`), and `vcp_sys_reset_ws` (`x2=0` in recovery alt path). Always followed by `dsb sy`. | `0` = OK |
| `0xC200052C` | `3` (`RESET_RELEASE`) | `1` (`type != 0x10`) or `0` (`type == 0x10`) | `0` | `0` | Release VCP core reset (`CORE0_SW_RSTN_CLR`) in `reset_vcp(type)` and `vcp_sys_reset_ws`. Normal boot calls `reset_vcp(0)` → **`x1 = 3, x2 = 1`**. | `0` = OK; non-zero = TF-A error |
| `0xC200052C` | `4` (`SET_LOG_INFO`) | `last_log_buf_off` | `log_end_off` | `last_log_size` | Register logger ring offsets with TF-A (`vcp_logger_ctrl_handler`) | `0` = OK |

### 3.2 `MTK_SIP_TINYSYS_VCP_PM = 0xC200052E`

| `x0` (FID) | `x1` (Enable) | `x2..x7` | Purpose & Call Sites | Expected Return (`x0`) |
|---|---|---|---|---|
| `0xC200052E` | `1` | `0` | Enable VCP DevAPC / secure PM access (`vcp_enable_pm_clk`, `vcp_enable_dapc`). Called **immediately before** `vcp_enable_irqs()` + `reset_vcp(0)`. | `0` = OK |
| `0xC200052E` | `0` | `0` | Disable VCP DevAPC / secure PM access (`vcp_disable_pm_clk`, `vcp_disable_dapc`). Called **immediately after** `SMC(0xC200052C, 2, 1)` + `dsb sy`. | `0` = OK |

---

## 4. `vcp_a.img` Loading & VCP Boot Sequence

### 4.1 `vcp_a.img` Structure & Why AP Kernel Does NOT Load It

`vcp_a.img` (`6,291,456 B`, UFS partition `vcp_a`) is a MediaTek **MKIMG** container with **encrypted + RSA/PSS-signed** payloads (`cert1` + `cert2` following each segment):

| File Offset | Header | Payload Size | Load Addr | MKIMG Name |
|---:|---:|---:|---|---|
| `0x000000` | `0x200` | `0x030A00` (199,168 B) | `0xFFFFFFFF` | `tinysys-vcp-RV55_A` (SRAM loader + RTOS kernel → `0x1EA00000`) |
| `0x030C00` | `0x200` | `0x0006C5` | `0x12345678` | `cert1` |
| `0x0314D0` | `0x200` | `0x000423` | `0x12345678` | `cert2` |
| `0x031B00` | `0x200` | `0x1A1550` (1,709,392 B) | `0xFFFFFFFF` | `tinysys-vcp-RV55_A_dram` (DRAM code/data → `0xBEB00000`) |
| `0x1D3250` | `0x200` | `0x0006C5` | `0x12345678` | `cert1` |
| `0x1D3B20` | `0x200` | `0x000423` | `0x12345678` | `cert2` |

**Verified from `vcp.ko` symbol & relocation audit**: `vcp.ko` has **ZERO `request_firmware` calls** and **never copies `vcp_a.img` into SRAM or DRAM**. Instead:
1. During cold boot before UEFI/XNU starts, **LK2** reads `vcp_a` from UFS, hands it to **TF-A (EL3)** for signature verification and decryption, loads `RV55_A` into VCP SRAM (`0x1EA00000`) and `RV55_A_dram` into EMI-MPU-protected DRAM (`0xBEB00000..0xBF0FFFFF`), and leaves VCP held in reset (`CORE0_SW_RSTN`).
2. Therefore, XNU must **NOT** overwrite `0x1EA00000` or `0xBEB00000..0xBF2FFFFF`, and does **not** need `/System/Library/Firmware/vcp_a.img` for normal boot.

### 4.2 Exact VCP Power-On & Reset Release Sequence (`vcp_register_feature(1)` → `vcp_enable_pm_clk` → `reset_vcp(0)`)

1. **Clocks & Power Domain** (done by CCF/genpd on Android; verify/enable if gated on XNU):
   - Enable `mmup-26m`, `mmup-clk`, `mmup-sel` (`topckgen@10000000`).
   - Power on `scpsys@1c001000` domain **8** (`MM_PROC_DORMANT`, parent `MMINFRA`).
2. **Enable VCP DevAPC / Secure PM**:
   - `SMC(0xC200052E, x1=1, x2=0, x3=0, x4=0)` — expected `a0 == 0`.
3. **Program Shared Memory Window (`reset_vcp`)**:
   - Clean/invalidate CPU data cache for the shared DMA arena (`dc civac` + `dsb sy`).
   - Write `R_CORE0_MEM_BASE` (`0x1EC30044`) = `(uint32_t)base_lo | ((base_hi) & 0xF)`.
   - Write `R_CORE0_MEM_SIZE` (`0x1EC30048`) = `(uint32_t)arena_size`.
   - `dsb sy`.
4. **Release VCP RV55 Reset (`reset_vcp(0)`)**:
   - `SMC(0xC200052C, x1=3, x2=1, x3=0, x4=0)` — releases `CORE0_SW_RSTN_CLR`, expected `a0 == 0`.
5. **Wait for VCP Boot Ready Handshake (`vcp_A_ready_ipi_handler` + `vcp_wait_ready_sync`)**:
   - VCP RV55 hart0/hart1 boot from `0x1EA00000`, initialize `0xBEB00000` DRAM image, and send **`IPI_IN_VCP_READY_0` (`ipi_id = 5`)** on **MBOX 1** (bit 13 = `0x2000` in `0x1ECFC10C`, 1-word payload at `0x1ECFC068` = `0x40000`, VCP SRAM size).
   - AP verifies `payload == 0x40000`, clears bit `0x2000` in `0x1ECFC10C`, and writes **`0x000000FF`** to `vcp_cfgreg + 0x94` (`VCP_TO_SPM_REG`, PA `0x1EC24094`) as verified in `vcp_A_notify_ws` (`0x4338`).
   - Also check hart status registers `vcp_cfgreg_core0 + 0x54` (hart0) and `+ 0x58` (hart1), plus `MON_PC` (`+0x80` / `+0x160`) and `CORE0_STATUS` (`+0x70`) for diagnostics.

---

## 5. TinySys Mailbox Hardware & Pin Table (`mtk-mbox.ko` + `vcp.ko`)

### 5.1 Mailbox Hardware Layout (5 Mailboxes: `mbox0..4`)

Every mailbox has `is64d = 1` (64 × 32-bit SRAM slots = 256 bytes, 8 bytes / 2 slots per IRQ bit) and `opt = 0` (`MBOX_OPT_SMEM_MODE`: raw 32-bit payload words with **no** 16-byte mbox header).

| MBOX | SRAM Base (256 B) | `IRQ_SET` (AP→VCP) | `IRQ_CLR` (VCP→AP) | `INIT` (Sec) | GIC SPI | Primary Role |
|---:|---:|---:|---:|---:|---:|---|
| **0** | `0x1ECFB000` | `0x1ECFB100` | `0x1ECFB10C` | `0x1ECA5020` | `0x35B` (859) | **VDEC IPI (TX `ipi=0`, RX `ipi=1`, 72 B)** |
| **1** | `0x1ECFC000` | `0x1ECFC100` | `0x1ECFC10C` | `0x1ECA5024` | `0x35C` (860) | **VCP Control, Sleep, Logger, `VCP_READY_0` (`ipi=5`)** |
| **2** | `0x1ECFD000` | `0x1ECFD100` | `0x1ECFD10C` | `0x1ECA5028` | `0x35D` (861) | VENC IPI (TX `ipi=16`, RX `ipi=17`, 72 B) |
| **3** | `0x1ECFE000` | `0x1ECFE100` | `0x1ECFE10C` | `0x1ECA502C` | `0x35E` (862) | Core1 / Auxiliary (`VCP_READY_1` `ipi=26`) |
| **4** | `0x1ECFF000` | `0x1ECFF100` | `0x1ECFF10C` | `0x1ECA5030` | `0x35F` (863) | Aux 16-byte channel (`ipi=28/29`) |

### 5.2 Hardware TX / RX Protocol (`mtk-mbox.ko`)

- **TX (`mtk_mbox_write` + `mtk_mbox_trigger_irq`)**:
  1. Wait until `(readl(mboxN_set) & (1u << pin_idx)) == 0` (channel idle; VCP clears its side once consumed).
  2. Write `len_words` 32-bit little-endian words to `mboxN_base + (pin_idx * 8) + 4*i`.
  3. Execute `dsb sy`.
  4. Write `(1u << pin_idx)` to `mboxN_set` (`mboxN_base + 0x100`).
- **RX (`mtk_mbox_read_recv_irq` + `mtk_mbox_read` + `mtk_mbox_clr_irq`)**:
  1. Poll/IRQ read `st = readl(mboxN_clr)` (`mboxN_base + 0x10C`).
  2. If `(st & (1u << pin_idx)) != 0`:
     - Read `msg_size` 32-bit words from `mboxN_base + (pin_idx * 8) + 4*i`.
     - Execute `dsb ld`.
     - Write `(1u << pin_idx)` to `mboxN_clr` (`mboxN_base + 0x10C`) to acknowledge/clear.

### 5.3 Exact Computed Pin Tables (MBOX 0 & MBOX 1 — `mbox_setup_pin_table`, `is64d = 1`)

Send pins are packed first per mailbox, followed by recv pins; each entry advances `pin_idx += (msg_size + 1) >> 1`, `slot = pin_idx * 2`, `byte_offset = pin_idx * 8`:

#### MBOX 0 (`0x1ECFB000`) — VDEC Channel
| Dir | IPI ID | `pin_idx` | IRQ Bit | Slot | Byte Offset | Physical Addr | Size | Opt | Usage |
|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| **SEND** | **`0`** | `0` | `0x00000001` | `0` | `+0x00` | `0x1ECFB000` | 18 words (**72 B**) | — | `vdec_vcp_ipi_send` (`mtk_ipi_send(&vcp_ipidev, 0, ...)`) |
| **RECV** | **`1`** | `9` | `0x00000200` | `18` | `+0x48` | `0x1ECFB048` | 18 words (**72 B**) | NOTIFY (`0`) | `vdec_vcp_ipi_isr` (`mtk_ipi_register(&vcp_ipidev, 1, ...)`) |

#### MBOX 1 (`0x1ECFC000`) — VCP System & READY Channel
| Dir | IPI ID | `pin_idx` | IRQ Bit | Slot | Byte Offset | Physical Addr | Size | Opt | Usage |
|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| SEND | `2` | `0` | `0x00000001` | `0` | `+0x00` | `0x1ECFC000` | 2 words (8 B) | — | `IPI_OUT_C_SLEEP_0` |
| SEND | `3` | `1` | `0x00000002` | `2` | `+0x08` | `0x1ECFC008` | 2 words (8 B) | — | `IPI_OUT_TEST_0` / ctrl |
| SEND | `9,11,13` | `2..4` | `0x04..0x10` | `4..8` | `+0x10..+0x20` | `0x1ECFC010..20` | 2 words each | — | Feature ctrl |
| SEND | `15` | `5` | `0x00000020` | `10` | `+0x28` | `0x1ECFC028` | 4 words (16 B) | — | Logger / sync |
| RECV | `2` | `7` | `0x00000080` | `14` | `+0x38` | `0x1ECFC038` | 1 word (4 B) | ACK (`1`) | `IPI_OUT_C_SLEEP_0` ACK |
| RECV | `4` | `8` | `0x00000100` | `16` | `+0x40` | `0x1ECFC040` | 10 words (40 B) | NOTIFY | Logger / status |
| **RECV** | **`5`** | **`13`** | **`0x00002000`** | **`26`** | **`+0x68`** | **`0x1ECFC068`** | **1 word (4 B)** | **NOTIFY (`0`)** | **`IPI_IN_VCP_READY_0`** (payload = `0x40000`) |
| RECV | `6,10,12,14` | `14..17` | `0x4000..0x20000` | `28..34` | `+0x70..+0x88` | `0x1ECFC070..88` | 2 words each | NOTIFY | Feature events |
| RECV | `15` | `18` | `0x00040000` | `36` | `+0x90` | `0x1ECFC090` | 4 words (16 B) | ACK (`1`) | Sync ACK |

---

## 6. VDEC VCP/VCU IPI Protocol (`mtk-vcodec-dec-v2.ko`)

### 6.1 72-Byte MBOX 0 Wire Envelope (`struct vdec_vcp_ipi_msg`)

Verified in `vdec_vcp_ipi_send` (`0x9c20..0xa048`) and `vdec_vcp_ipi_isr` (`0xa7dc`):

```c
struct vdec_vcp_ipi_msg {
    uint32_t id;            /* +0x00: Sub-channel ID: 1 = IPI_VDEC_COMMON (normal), 2 = IPI_VDEC_RESOURCE (msg_id == 0xA006) */
    uint32_t len;           /* +0x04: Byte length of inner payload in share_obj (<= 64 B) */
    uint8_t  share_obj[64]; /* +0x08: Inner AP_IPIMSG_DEC_* / VCP_IPIMSG_DEC_* message */
}; /* sizeof == 72 bytes == 18 x uint32_t MBOX 0 slots */
```
- Word count sent to `mtk_ipi_send(&vcp_ipidev, 0, ...)`: `words = (len + 8 + 3) >> 2 = (len + 11) >> 2` (max 18 words).
- Feature registration before sending VDEC messages: `fops_vcodec_open` calls `vcp_register_feature(1)` (`VDEC_FEATURE_ID = 1`).

### 6.2 Complete Verified Inner Message ID Table (`vcp_dec_ipi_handler`, `0x8944..0x99b4`)

| Message ID | Direction | Name | Payload Length | Notes |
|---:|---|---|---:|---|
| `0xA000` | AP → VCP | `AP_IPIMSG_DEC_INIT` | 24 B | Create decoder instance (`vdec_vcp_init`) |
| `0xA001` | AP → VCP | `AP_IPIMSG_DEC_START` | 40 B | Decode 1 NALU / frame (`vdec_vcp_decode`) |
| `0xA002` | AP → VCP | `AP_IPIMSG_DEC_DEINIT` | 24 B | Destroy decoder instance (`vdec_vcp_deinit`) |
| `0xA003` | AP → VCP | `AP_IPIMSG_DEC_RESET` | 24 B | Reset/flush decoder (`vdec_vcp_reset`, `reset_type` at `+0x10`) |
| `0xA004` | AP → VCP | `AP_IPIMSG_DEC_SET_PARAM` | 64 B | Set VDEC parameter (`vdec_vcp_set_param`) |
| `0xA005` | AP → VCP | `AP_IPIMSG_DEC_QUERY_CAP` | 40 B | Query supported formats (`id=8`) or frame sizes (`id=9`) (`vdec_vcp_get_param`) |
| `0xA006` | AP → VCP | `AP_IPIMSG_DEC_RESOURCE` | 40–64 B | Sent with envelope `id = 2` (`IPI_VDEC_RESOURCE`) |
| `0xB000` | VCP → AP | `VCP_IPIMSG_DEC_INIT_ACK` | 24–32 B | Returns `vcu_inst_addr` (`+0x18`) → mapped into `vcp_get_reserve_mem_virt(0) + ((vcu_inst_addr & 0x0FFFFFFF) - (phys0 & 0x0FFFFFFF))` |
| `0xB001` | VCP → AP | `VCP_IPIMSG_DEC_START_ACK` | 24 B | Decode ACK (`status` at `+0x08`) |
| `0xB002` | VCP → AP | `VCP_IPIMSG_DEC_DEINIT_ACK` | 24 B | Sets ctx state to `MTK_STATE_FREE` |
| `0xB003` | VCP → AP | `VCP_IPIMSG_DEC_RESET_ACK` | 24 B | Reset ACK |
| `0xB004` | VCP → AP | `VCP_IPIMSG_DEC_SET_PARAM_ACK` | 24 B | Set-param ACK |
| `0xB005` | VCP → AP | `VCP_IPIMSG_DEC_QUERY_CAP_ACK` | 44 B | Returns `vcu_data_addr` (`+0x20`) inside `VDEC_MEM_ID [0]`; copies 2048 B (`id=8`) or 5120 B (`id=9`) |
| `0xB006` | VCP → AP | `VCP_IPIMSG_DEC_RESOURCE_ACK` | 24 B | Wakes `wq_res` |
| `0xC000` | VCP → AP | `VCP_IPIMSG_DEC_PUT_FRAME_BUFFER` | 40 B | VCP returns display/free FB → AP replies `0xD000` (40 B) |
| `0xC001` | VCP → AP | `VCP_IPIMSG_DEC_LOCK_CORE` | 40 B | Power/lock CORE (`+0x20 == 0`) or `mtk_vcodec_dec_pw_on` (`+0x20 != 0`) → AP replies `0xD001` |
| `0xC002` | VCP → AP | `VCP_IPIMSG_DEC_UNLOCK_CORE` | 40 B | Unlock/power-off CORE → AP replies `0xD002` |
| `0xC003` | VCP → AP | `VCP_IPIMSG_DEC_LOCK_LAT` | 40 B | Lock/prepare LAT (`hw_id=1`) → AP replies `0xD003` |
| `0xC004` | VCP → AP | `VCP_IPIMSG_DEC_UNLOCK_LAT` | 40 B | Unlock/unprepare LAT (`hw_id=1`) → AP replies `0xD004` |
| `0xC005` | VCP → AP | `VCP_IPIMSG_DEC_MEM_ALLOC` | 64 B | VCP requests DMA/working memory from AP (`handle_vdec_mem_alloc`). If `mem_type (+0x18) == 6` (`SHM`), AP also populates `msg+0x38` = `enc(phys3)` and `msg+0x3C` = `enc(phys5)` and replies `0xD005` (72 B). |
| `0xC006` | VCP → AP | `VCP_IPIMSG_DEC_MEM_FREE` | 64 B | Free working memory → AP replies `0xD006` (64 B) |
| `0xC007` | VCP → AP | `VCP_IPIMSG_DEC_WAITISR` | 40 B | VCP asks AP to wait on VDEC CORE/LAT HW IRQ (500 ms timeout) → AP replies `0xD007` with wait result in `+0x08` |
| `0xC009` | VCP → AP | `VCP_IPIMSG_DEC_CHECK_CODEC_ID` | 40 B | Verify codec FourCC + SVP mode → AP replies `0xD008` |

### 6.3 Exact Binary Struct Layouts (`share_obj` payloads)

```c
/* 0xA005: AP_IPIMSG_DEC_QUERY_CAP (40 bytes, verified in vdec_vcp_get_param 0xcde0..0xcf04) */
struct vdec_ap_ipi_query_cap {
    uint32_t msg_id;        /* +0x00: 0xA005 */
    uint32_t ctx_id;        /* +0x04: context id (e.g. 1) */
    uint64_t vcu_inst_addr; /* +0x08: 0 */
    uint64_t ap_inst_addr;  /* +0x10: non-zero AP instance/cookie pointer (echoed in ACK) */
    uint64_t ap_data_addr;  /* +0x18: AP destination buffer pointer (echoed in ACK) */
    uint32_t id;            /* +0x20: 8 = GET_PARAM_VDEC_CAP_SUPPORTED_FORMATS (2048 B),
                             *        9 = GET_PARAM_VDEC_CAP_FRAME_SIZES (5120 B) */
    uint32_t reserved;      /* +0x24: 0 */
}; /* sizeof == 40 bytes */

/* 0xB005: VCP_IPIMSG_DEC_QUERY_CAP_ACK (48 bytes, verified in handle_query_cap_ack_msg 0x93a0..0x93fc) */
struct vdec_vcp_ipi_query_cap_ack {
    uint32_t msg_id;        /* +0x00: 0xB005 */
    uint32_t ctx_id;        /* +0x04 */
    int32_t  status;        /* +0x08: 0 = success */
    uint32_t pad;           /* +0x0C */
    uint64_t ap_inst_addr;  /* +0x10: echoed AP cookie */
    uint64_t ap_data_addr;  /* +0x18: echoed AP data pointer */
    uint64_t vcu_data_addr; /* +0x20: VCP address inside VDEC_MEM_ID [0];
                             *        offset = (vcu_data_addr & 0x0FFFFFFF) - (mem0_phys & 0x0FFFFFFF) */
    uint32_t id;            /* +0x28: 8 (2048 B = 128 x 16 B) or 9 (5120 B = 128 x 40 B) */
    uint32_t reserved;      /* +0x2C */
}; /* sizeof == 48 bytes */

/* Format entry returned by id = 8 (128 entries x 16 B = 2048 B, verified in vdec_vcp_get_param 0xce50..0xce88) */
struct mtk_video_fmt {
    uint32_t fourcc;        /* +0x00: V4L2 FourCC (e.g. 'H264'=0x34363248, 'HEVC', 'VP90', 'AV01', 'MM21'/'NV12') */
    uint32_t type;          /* +0x04: 1 = bitstream (OUTPUT), 2 = frame (CAPTURE) */
    uint32_t num_planes;    /* +0x08 */
    uint32_t flags;         /* +0x0C */
}; /* sizeof == 16 bytes */

/* Frame-size entry returned by id = 9 (128 entries x 40 B = 5120 B, verified in vdec_vcp_get_param 0xcf30..0xcf88) */
struct mtk_codec_framesizes {
    uint32_t fourcc;        /* +0x00 */
    uint32_t profile;       /* +0x04 */
    uint32_t level;         /* +0x08 */
    uint32_t reserved;      /* +0x0C */
    uint32_t min_width;     /* +0x10 */
    uint32_t max_width;     /* +0x14 */
    uint32_t step_width;    /* +0x18 */
    uint32_t min_height;    /* +0x1C */
    uint32_t max_height;    /* +0x20 */
    uint32_t step_height;   /* +0x24 */
}; /* sizeof == 40 bytes */

/* 0xA000: AP_IPIMSG_DEC_INIT (24 bytes, verified in vdec_vcp_init 0xbebc..0xbfd4) */
struct vdec_ap_ipi_init {
    uint32_t msg_id;        /* +0x00: 0xA000 */
    uint32_t ctx_id;        /* +0x04 */
    uint64_t vcu_inst_addr; /* +0x08: 0 */
    uint64_t ap_inst_addr;  /* +0x10: non-zero AP instance pointer */
}; /* sizeof == 24 bytes */

/* 0xA001: AP_IPIMSG_DEC_START (40 bytes, verified in vdec_vcp_decode 0xc4a4..0xc514) */
struct vdec_ap_ipi_dec_start {
    uint32_t msg_id;        /* +0x00: 0xA001 */
    uint32_t ctx_id;        /* +0x04 */
    uint64_t vcu_inst_addr; /* +0x08: from 0xB000 INIT_ACK */
    uint32_t data[6];       /* +0x10: [0]=bs_size, [1]=nal_start_bytes, [2]=bs_flags, [3..5]=0 */
}; /* sizeof == 40 bytes */
```

---

## 7. M2 Hardware Decode Prerequisites (VDEC MMIO, Power, Clocks, SMI, IOMMU, IRQs)

### 7.1 VDEC Hardware MMIO Regions (`vdec@16000000`)

| Index | Name (`reg-names`) | Physical Base | Size | Pipeline Stage |
|---:|---|---:|---:|---|
| 0 | `VDEC_BASE` | `0x16000000` | `0x1000` | Top / common |
| 1 | `VDEC_SYS` | `0x1602F000` | `0x1000` | CORE syscon / clock gate (`CORE_MT_CG_VDEC0`, clk #3) |
| 2 | `VDEC_VLD` | `0x16020000` | `0x1000` | CORE VLD |
| 3 | `VDEC_MC` | `0x16021000` | `0x1000` | CORE Motion Compensation |
| 4 | `VDEC_MV` | `0x16023000` | `0x1000` | CORE Motion Vector |
| 5 | `VDEC_MISC` | `0x16025000` | `0x4000` | CORE MISC & IRQ (`+0xA4` IRQ status/clear: bit 16 = pending, clear via `\|= 0x11` then `&= ~0x10`; `+0x19C` bit 4 = mask) |
| 6 | `VDEC_LAT_MISC` | `0x16010000` | `0x1000` | LAT MISC & IRQ (same `+0xA4` status/clear sequence) |
| 7 | `VDEC_LAT_VLD` | `0x16011000` | `0x0400` | LAT VLD |
| 8 | `VDEC_SOC_GCON` | `0x1600F000` | `0x1000` | SOC/LAT syscon / clock gates (`SOC_MT_CG_SOC` #3, `LAT_MT_CG_VDEC1` #0) |
| 9 | `VDEC_RACING_CTRL` | `0x16004000` | `0x1000` | LAT↔CORE racing control |
| 10 | `VDEC_LAT_AVC_VLD` | `0x16012000` | `0x1000` | LAT H.264 VLD |
| 11 | `VDEC_AVC_VLD` | `0x16022000` | `0x1000` | CORE H.264 VLD |
| 12 | `VDEC_AV1_VLD` | `0x16015800` | `0x1000` | LAT AV1 VLD |

### 7.2 VDEC Interrupts (`mtk_vcodec_dec_irq_setup` & `mtk_vcodec_dec_irq_handler`)
- **IRQ 0 (CORE)**: GIC SPI **`0x2BD` (701)**, level-high (`0x04`), handler `mtk_vcodec_dec_irq_handler`:
  - Checks `VDEC_BASE + 0x00` bit 4 (abort/power check), reads `VDEC_MISC + 0xA4` (`dec_irq_status`), verifies bit 16 (`0x10000`) and `(VDEC_MISC + 0x19C) & 0x10 == 0`, clears IRQ via `writel(val | 0x11, +0xA4)` then `writel(val & ~0x10, +0xA4)`.
- **IRQ 1 (LAT)**: GIC SPI **`0x2C0` (704)**, level-high (`0x04`), handler `mtk_vcodec_lat_dec_irq_handler`.

### 7.3 Power Domains, Clocks, SMI LARBs & M4U/IOMMU Bases
- **SCPSYS Power Controller**: `0x1C001000` (`0x1000`)
  - Domain `7`: `MMINFRA` (parent of IOMMUs, VCP, VDEC)
  - Domain `8`: `MM_PROC_DORMANT` (VCP)
  - Domain `12` (`0x0C`): `VDE0` (VDEC SOC / LAT, `smi-larb5`)
  - Domain `13` (`0x0D`): `VDE1` (VDEC CORE, `smi-larb4`)
- **Clock Controllers**:
  - `topckgen`: `0x10000000` (`mmup-sel`, `mmup-clk`, `mmup-26m`, `vdecpll_ck` nominal `680 MHz` = `0x2887FA00`)
  - `hw-voter`: `0x10320000` (`0x2000`)
  - `mminfra_config`: `0x1E800000` (`0x1000`)
  - `vdecsys_soc`: `0x1600F000` (`SOC_MT_CG_SOC` #3, `LAT_MT_CG_VDEC1` #0)
  - `vdecsys`: `0x1602F000` (`CORE_MT_CG_VDEC0` #3)
- **SMI LARBs**:
  - `smi-larb4@1602E000` (`0x1000`, PD 13, CORE, MDP-IOMMU ports `0x80..0x8A`: `MC, UFO, PP, UFO_ENC, PRED_RD, PRED_WR, PPWRAP, TILE, VLD, VLD2, AVC_MV`)
  - `smi-larb5@1600D000` (`0x1000`, PD 12, LAT, DISP-IOMMU ports `0xA0..0xA8`: `LAT0_VLD, LAT0_VLD2, LAT0_AVC_MV, LAT0_MC, LAT0_PRED_RD, LAT0_TILE, LAT0_WDMA, LAT0_UFO_ENC, LAT0_UFO_ENC_C`)
  - VCP SMI sub-commons: `0x1E80E000` (`mmsram-smi-2x1-sub-comm4`), `0x1E80C000` (`smi-mdp-2x1-subcommon`)
- **M4U / MTK IOMMUs**:
  - `disp_iommu`: `0x1E802000` (`0x1000`, banks `0x1E803000..0x1E806000`, GIC SPI `0x1BA`, PD 7, LARB 5)
  - `mdp_iommu`: `0x1E810000` (`0x1000`, banks `0x1E811000..0x1E814000`, GIC SPI `0x1BF`, PD 7, LARB 4 + VCP ports `0x40560` NOR / `0x50560` SEC)
  - **M1 vs M2 IOMMU Note**: VCP firmware execution (`0x1EA00000` SRAM + `0xBEB00000` DRAM) and TinySys MBOX0..4 (`0x1ECFB000..0x1ECFF000`) do **not** require AP-programmed MDP-IOMMU page tables. However, when VCP writes `QUERY_CAP` output buffers or VSI structs to `VDEC_MEM_ID [0]` (or when VDEC HW DMA accesses bitstream/YUV buffers in M2), VCP accesses DRAM via its `M4U_PORT_VDEC_VIDEO_UP_SEC` (`0x50560`) port on `mdp_iommu@1E810000` (`dma-ranges` at `0x1_0000_0000`). If MDP-IOMMU translation is active (non-bypass) at boot, M2 must program an identity/flat ARMv7s/ARM64 page table in `mdp_iommu@1E810000` & `disp_iommu@1E802000` (and configure `smi-larb4/5` non-sec MMU enable bits). M1 logs `vcp_cfgreg_mmu (0x1E820000)`, `mdp_iommu (0x1E810000)` control registers, and `vcu_data_addr` so M2 has live telemetry on boot #1.
