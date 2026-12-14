/* SPDX-License-Identifier: MIT */
/*
 * Novatek NT36532 SPI Touch Protocol, Firmware Downloader, Coordinate Decoder,
 * and Multi-Touch-to-macOS-Pointer Gesture Engine (Pure C, zero heap allocation).
 *
 * Verified directly against TB375FC stock nt36532.ko disassembly.
 */
#ifndef TB375FC_NVT36532_PROTOCOL_H
#define TB375FC_NVT36532_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVT_MAX_SLOTS            10u
#define NVT_MAX_PARTITIONS       16u
#define NVT_COORD_PAYLOAD_LEN    108u  /* CTP_SPI_READ len=0x6D (1 addr + 108 payload) */
#define NVT_CHECKSUM_LEN         64u   /* sum(payload[0..63]) + payload[64] == 0 (mod 256) */
#define NVT_FW_CHUNK_BYTES       1024u /* Safe SRAM write chunk size over FIFO SPI */

/* NT36532 internal register addresses (from NT36532_single_memory_map in nt36532.ko) */
#define NVT36532_EVENT_BUF_ADDR      0x00125800u
#define NVT36532_RESET_STATE_OFF     0x60u
#define NVT36532_FW_INFO_OFF         0x78u
#define NVT36532_SPI_DMA_TX_INFO     0x001FB50Du
#define NVT36532_TX_AUTO_COPY_EN     0x001FB605u
#define NVT36532_BOOT_READY_ADDR     0x001FB538u
#define NVT36532_BLD_CRC_EN_ADDR     0x001FB536u
#define NVT36532_TRIM_ID_ADDR        0x001FB104u
#define NVT36532_SWRST_N8_ADDR       0x001FB43Eu
#define NVT36532_SPI_RD_FAST_ADDR    0x001FB535u

typedef struct nvt_bus {
    void *ctx;
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void (*msleep)(void *ctx, uint32_t ms);
} nvt_bus_t;

typedef struct nvt_chip_id {
    uint8_t  trim[6];
    uint32_t trim_addr;
    uint32_t swrst_addr;
    uint32_t spi_rd_fast_addr;
    uint8_t  matched_nt36532;
} nvt_chip_id_t;

typedef struct nvt_fw_info {
    uint8_t  fw_ver;
    uint8_t  x_num;
    uint8_t  y_num;
    uint16_t abs_x_max;
    uint16_t abs_y_max;
    uint8_t  max_button_num;
    uint16_t pid;
} nvt_fw_info_t;

typedef struct nvt_fw_partition {
    char     name[12];
    uint32_t bin_addr;
    uint32_t sram_addr;
    uint32_t size;  /* bytes to write = size + 1 (matches nt36532.ko L727c) */
    uint32_t crc;
} nvt_fw_partition_t;

typedef struct nvt_fw_plan {
    size_t             fw_need_write_size;
    uint8_t            partition_count;
    uint8_t            ilm_dlm_crc_hw;
    nvt_fw_partition_t parts[NVT_MAX_PARTITIONS];
} nvt_fw_plan_t;

typedef struct nvt_contact {
    uint8_t  slot_id;     /* 0..9 */
    uint8_t  active;      /* 1 = down/move */
    uint8_t  major;       /* touch area >= 1 */
    uint16_t raw_x;       /* 0..18400 (10x portrait X) */
    uint16_t raw_y;       /* 0..29440 (10x portrait Y) */
    uint16_t disp_x;      /* 0..2943 (landscape display X) */
    uint16_t disp_y;      /* 0..1839 (landscape display Y) */
} nvt_contact_t;

typedef struct nvt_stylus {
    uint8_t  present;      /* 1 if payload[65] == 0x01 or 0xFF */
    uint8_t  format_id;    /* payload[65]: 0x01=pen, 0xFF=leave, 0xF0=mac, 0xF1=id */
    uint8_t  in_range;     /* 1 = hovering or touching */
    uint8_t  tip_switch;   /* 1 = pressure > 0 */
    uint8_t  btn1;         /* payload[76] bit 0 (BTN_STYLUS) */
    uint8_t  btn2;         /* payload[76] bit 1 (BTN_STYLUS2 / Eraser) */
    uint8_t  battery;      /* payload[77] */
    uint16_t raw_x;        /* 0..18400 (10x portrait X) */
    uint16_t raw_y;        /* 0..29440 (10x portrait Y) */
    uint16_t disp_x;       /* 0..2943 */
    uint16_t disp_y;       /* 0..1839 */
    uint16_t pressure;     /* 0..4095 */
    uint16_t distance;     /* 0..1 */
    int8_t   tilt_x;       /* -60..+60 deg */
    int8_t   tilt_y;       /* -60..+60 deg */
    uint8_t  raw_pen[14];  /* payload[65..78] */
} nvt_stylus_t;

typedef struct nvt_frame {
    uint8_t       esd_reset_req;
    uint8_t       checksum_ok;
    uint8_t       contact_count;
    uint8_t       raw_hdr[6];
    nvt_contact_t contacts[NVT_MAX_SLOTS];
    nvt_stylus_t  stylus;
} nvt_frame_t;

/* Rotation modes mapping portrait (0..18400, 0..29440) -> landscape (0..2943, 0..1839). */
typedef enum nvt_rotation {
    NVT_ROT_LANDSCAPE_CW  = 0, /* disp_x = y/10,          disp_y = (18400-x)/10 */
    NVT_ROT_LANDSCAPE_CCW = 1, /* disp_x = (29440-y)/10,  disp_y = x/10         */
    NVT_ROT_LANDSCAPE_XY  = 2, /* disp_x = y/10,          disp_y = x/10         */
    NVT_ROT_LANDSCAPE_INV = 3  /* disp_x = (29440-y)/10,  disp_y = (18400-x)/10 */
} nvt_rotation_t;

/* 6-byte HID Absolute Pointer + Mouse report for macOS IOHIDEventDriver */
typedef struct __attribute__((packed)) nvt_hid_pointer_report {
    uint8_t  buttons; /* bit0=Left, bit1=Right, bit2=Middle */
    uint16_t x;       /* 0..2943 (little-endian) */
    uint16_t y;       /* 0..1839 (little-endian) */
    int8_t   wheel;   /* -127..127 vertical scroll delta */
} nvt_hid_pointer_report_t;

typedef struct nvt_pointer_state {
    uint8_t  mode;             /* 0=idle, 1=single_finger, 2=two_finger */
    uint16_t last_x;
    uint16_t last_y;
    int32_t  two_start_y;
    int32_t  two_last_y;
    int32_t  two_scroll_accum;
    uint64_t two_start_ms;
    uint8_t  two_moved;
    uint8_t  last_buttons;
    /* Single-tap stabilization: hold down coords within jitter deadzone until drag begins. */
    uint16_t down_x;
    uint16_t down_y;
    uint64_t down_ms;
    uint8_t  drag_started;
} nvt_pointer_state_t;

/* Low-level Novatek SPI register access (7-bit offset, 128B page via 0xFF). */
int nvt_set_page(const nvt_bus_t *bus, uint32_t addr);
int nvt_read_bytes(const nvt_bus_t *bus, uint32_t addr, uint8_t *out, size_t len);
int nvt_write_bytes(const nvt_bus_t *bus, uint32_t addr, const uint8_t *data, size_t len);
int nvt_write_u8(const nvt_bus_t *bus, uint32_t addr, uint8_t val);

/* Chip reset & identification (3-tuple probe matching nt36532.ko). */
int nvt_bootloader_reset(const nvt_bus_t *bus, uint32_t swrst_addr, uint32_t spi_rd_fast_addr);
int nvt_identify(const nvt_bus_t *bus, nvt_chip_id_t *out);

/* Firmware parsing & SRAM download (NT36532 flashless TDDI). */
int nvt_fw_parse(const uint8_t *fw, size_t fw_len, nvt_fw_plan_t *out);
int nvt_download_firmware(const nvt_bus_t *bus, const nvt_chip_id_t *id,
                          const uint8_t *fw, size_t fw_len, nvt_fw_info_t *info_out);
int nvt_boot_ready(const nvt_bus_t *bus, uint8_t hw_crc);
int nvt_check_fw_reset_state(const nvt_bus_t *bus, uint8_t min_state);
int nvt_get_fw_info(const nvt_bus_t *bus, nvt_fw_info_t *out);

/* Coordinate decoding & live SPI frame read. */
void nvt_transform_coords(uint16_t raw_x, uint16_t raw_y, nvt_rotation_t rot,
                          uint16_t *disp_x, uint16_t *disp_y);
int nvt_decode_packet(const uint8_t payload[NVT_COORD_PAYLOAD_LEN], nvt_rotation_t rot, nvt_frame_t *out);
int nvt_read_frame(const nvt_bus_t *bus, nvt_rotation_t rot, nvt_frame_t *out);

/* Multi-touch -> macOS 6-byte HID pointer report state machine.
 * Writes 0, 1, or 2 reports into reports_out (capacity >= 2) and returns count. */
void nvt_pointer_init(nvt_pointer_state_t *st);
int  nvt_pointer_update(nvt_pointer_state_t *st, const nvt_frame_t *frame, uint64_t now_ms,
                        nvt_hid_pointer_report_t reports_out[2]);

#ifdef __cplusplus
}
#endif

#endif /* TB375FC_NVT36532_PROTOCOL_H */
