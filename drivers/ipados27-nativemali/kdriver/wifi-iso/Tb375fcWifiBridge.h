/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tb375fcWifiBridge.h — Shared C ABI between Tb375fcConnSys (MT6897 soc7_0
 *                       Wi-Fi 6 engine) and Tb375fcWifiNet (iPadOS 27 en0 /
 *                       Apple80211 / IO80211Interface / IONetworkStack).
 */
#ifndef TB375FC_WIFI_BRIDGE_H
#define TB375FC_WIFI_BRIDGE_H

#include <stdbool.h>
#include <stdint.h>
#include "Tb375fcConnSysABI.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Ethernet data plane hooks (called by Tb375fcWifiEngine.h, implemented by Tb375fcWifiNet.cpp) */
typedef int (*tb375fc_eth_tx_cb_t)(const uint8_t *frame, uint32_t len);
void tb375fc_eth_register_tx(tb375fc_eth_tx_cb_t cb);
int  tb375fc_eth_rx_deliver(const uint8_t *frame, uint32_t len);
void tb375fc_eth_set_link(bool up, uint64_t speed_bps);

/* WifiNet lifecycle & async event callbacks (called by Tb375fcConnSys.cpp, implemented by Tb375fcWifiNet.cpp) */
void tb375fc_wifinet_start(const uint8_t mac[6]);
void tb375fc_wifinet_on_scan_done(void);
void tb375fc_wifinet_on_join_done(int rc, int bad_key);
void tb375fc_wifinet_on_link_lost(int reason);

/* ConnSys Wi-Fi 6 control hooks (called by Tb375fcWifiNet.cpp, implemented by Tb375fcConnSys.cpp) */
bool tb375fc_wifi_is_ready(void);
void tb375fc_wifi_get_mac(uint8_t out[6]);
void tb375fc_wifi_get_status(Tb375fcWifiStatusOut *out);
int  tb375fc_wifi_bss_count(void);
void tb375fc_wifi_clear_scan_cache(void);
int  tb375fc_wifi_bss_get(int idx, Tb375fcWifiScanEntry *entry,
                          uint8_t *ies, uint16_t max_ies,
                          uint16_t *out_ie_len, uint64_t *out_seen_ms);
int  tb375fc_wifi_async_scan(const uint8_t *ssid, uint32_t ssid_len);
int  tb375fc_wifi_async_join(const uint8_t *ssid, uint32_t ssid_len,
                             const uint8_t *bssid,
                             const char *pass, uint32_t pass_len);
void tb375fc_wifi_async_disconnect(void);
void tb375fc_connsys_start_worker(void);

/* Entry point called from bsd_init.c after IOKitBSDInit / Mali probe */
void tb375fc_wifi_probe(void);

#ifdef __cplusplus
}
#endif

#endif /* TB375FC_WIFI_BRIDGE_H */
