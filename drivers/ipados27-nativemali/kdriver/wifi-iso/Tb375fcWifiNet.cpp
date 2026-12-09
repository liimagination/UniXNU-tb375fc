/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tb375fcWifiNet.cpp — Native iPadOS 27.0.1 (24A446) en0 BSD Interface,
 *                      Apple80211 ioctl Bridge, and IORegistry Wi-Fi Services
 *                      for TB375FC MT6897 Onboard Wi-Fi 6 (Tb375fcConnSys).
 *
 * Bridges stock 24A446 /usr/sbin/wifid & Settings -> Wi-Fi directly to
 * Tb375fcConnSys / Tb375fcWifiEngine (in-kernel 802.11 + WPA2-PSK CCMP + WFDMA0).
 */
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <string.h>

extern "C" {
#include <net/bpf.h>
extern int tb375fc_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern uint64_t mach_continuous_time(void);
extern void kprintf(const char *fmt, ...);
}

#include "Tb375fcWifiBridge.h"
/* Do NOT include stage4_deferred_metaclass.h here! All 5 classes inherit from built-in
 * XNU classes (IOService/IOUserClient) or IONetworkInterface in this same TU. Using
 * getMetaClassWithName("IONetworkInterface") inside __GLOBAL__sub_I BEFORE postModLoad()
 * returns NULL and leaves IO80211Interface with superClass=NULL (breaking IOServiceMatching("IONetworkInterface")!). */

#define SIOCSA80211 0x802869c8UL /* _IOW('i', 200, struct apple80211req)  */
#define SIOCGA80211 0xc02869c9UL /* _IOWR('i', 201, struct apple80211req) */

namespace {

/* =========================================================================
 * 24A446 Apple80211 Wire Structures & Constants
 * ========================================================================= */

struct apple80211req {
    char        req_if_name[16];
    int32_t     req_type;
    int32_t     req_val;
    uint32_t    req_len;
    uint32_t    req_pad;
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req) == 40 && __builtin_offsetof(apple80211req, req_data) == 32,
              "apple80211req layout");

enum Apple80211Ioc {
    kSsid                = 1,
    kAuthType            = 2,
    kCipherKey           = 3,
    kChannel             = 4,
    kPowerSave           = 5,
    kTxPower             = 7,
    kRate                = 8,
    kBssid               = 9,
    kScanReq             = 10,
    kScanResult          = 11,
    kCardCaps            = 12,
    kState               = 13,
    kPhyMode             = 14,
    kOpMode              = 15,
    kRssi                = 16,
    kNoise               = 17,
    kPower               = 19,
    kAssociate           = 20,
    kAssociateResult     = 21,
    kDisassociate        = 22,
    kSupportedChannels   = 27,
    kLocale              = 28,
    kDeauth              = 29,
    kDriverVersion       = 43,
    kHardwareVersion     = 44,
    kCountryCode         = 51,
    kRadioInfo           = 54,
    kScanReqMultiple     = 86,
    kScanCacheClear      = 90,
    kCurrentNetwork      = 103,
    kRssiBounds          = 106,
    kChannelsInfo        = 207,
    kHwSupportedChannels = 254,
    kAbortScan           = 382,
    kBeaconScanCache     = 390,
};

enum Apple80211Event {
    kEvPowerChanged = 1,
    kEvSsidChanged  = 2,
    kEvBssidChanged = 3,
    kEvLinkChanged  = 4,
    kEvAssocDone    = 9,
    kEvScanDone     = 10,
};

enum Apple80211AssocRes {
    kAssocPending = 0,
    kAssocOk      = 1,
    kAssocFailed  = 2,
    kAssocTimeout = 9,
    kAssocBadKey  = 21,
};

struct a80211_channel {
    uint32_t version;
    uint32_t channel;
    uint32_t flags;
};

struct a80211_channels_list {
    uint32_t       version;
    uint32_t       count;
    a80211_channel list[401];
    uint32_t       unused;
};
static_assert(sizeof(a80211_channels_list) == 4824, "channels_list layout");

/* 24A446 scan result: 0x8e8 bytes, elements[2048] at 0x8c, continuous ns timestamp at 0x8d0 */
struct a80211_scan_result {
    uint32_t       version;
    a80211_channel ch;
    uint16_t       noise_known;
    int16_t        noise;
    int16_t        snr;
    int16_t        rssi;
    uint16_t       beacon_interval;
    uint16_t       capability;
    uint8_t        bssid[6];
    uint8_t        rate_count;
    uint8_t        unused0;
    uint32_t       rates[15];
    uint8_t        ssid_length;
    uint8_t        ssid[32];
    uint8_t        unused1[3];
    uint32_t       age_ms;
    uint8_t        flags;
    uint8_t        unused2;
    uint16_t       elements_length;
    uint8_t        elements[2048];
    uint8_t        unused3[68];
    uint64_t       timestamp;
    uint8_t        unused4[16];
};
static_assert(sizeof(a80211_scan_result) == 0x8e8u &&
              __builtin_offsetof(a80211_scan_result, ssid_length) == 0x60u &&
              __builtin_offsetof(a80211_scan_result, age_ms) == 0x84u &&
              __builtin_offsetof(a80211_scan_result, elements) == 0x8cu &&
              __builtin_offsetof(a80211_scan_result, timestamp) == 0x8d0u,
              "24A446 scan_result layout");

struct a80211_assoc_params {
    uint32_t ssid_length;
    uint8_t  ssid[32];
    uint8_t  bssid[6];
    uint8_t  unused[2];
    uint32_t key_version;
    uint32_t key_length;
    uint32_t key_cipher;
    uint16_t key_flags;
    uint16_t key_index;
    uint8_t  key[64];
};
static_assert(sizeof(a80211_assoc_params) == 0x7cu &&
              __builtin_offsetof(a80211_assoc_params, key_length) == 0x30u &&
              __builtin_offsetof(a80211_assoc_params, key_cipher) == 0x34u &&
              __builtin_offsetof(a80211_assoc_params, key) == 0x3cu,
              "assoc_params layout");

struct a80211_assoc_req592 {
    uint32_t            version;
    uint16_t            mode;
    uint16_t            auth_lower;
    uint16_t            auth_upper;
    uint16_t            unused;
    a80211_assoc_params network;
    uint8_t             rest[0x250u - 0x88u];
};
static_assert(sizeof(a80211_assoc_req592) == 592u &&
              __builtin_offsetof(a80211_assoc_req592, network) == 0x0cu,
              "592B assoc_request layout");

struct a80211_assoc_req656 {
    uint32_t            version;
    uint16_t            mode;
    uint16_t            unused;
    uint32_t            auth_lower;
    uint32_t            auth_upper;
    a80211_assoc_params network;
    uint8_t             rest[0x290u - 0x8cu];
};
static_assert(sizeof(a80211_assoc_req656) == 656u &&
              __builtin_offsetof(a80211_assoc_req656, network) == 0x10u,
              "656B 24A446 assoc_request layout");

/* 24A446 _dispatchAsyncAssocEvent: 10 x 52B attempt records + result@0x214 + has_result@0x218 */
struct a80211_assoc_event27 {
    uint8_t  attempts[10][52];
    uint32_t reserved[2];
    uint32_t reason;
    uint32_t result;
    uint32_t has_result;
};
static_assert(sizeof(a80211_assoc_event27) == 540u &&
              __builtin_offsetof(a80211_assoc_event27, result) == 0x214u &&
              __builtin_offsetof(a80211_assoc_event27, has_result) == 0x218u,
              "24A446 assoc_event27 layout");

struct a80211_link_event {
    uint8_t  down;
    uint8_t  unused0[3];
    int32_t  rssi;
    uint16_t snr;
    uint16_t noise;
    uint8_t  unused1[4];
    uint8_t  involuntary;
    uint8_t  unused2[3];
    uint32_t reason;
    uint32_t subreason;
    uint8_t  unused3[4];
};
static_assert(sizeof(a80211_link_event) == 32u, "link_event layout");

/* =========================================================================
 * Global State
 * ========================================================================= */

static ifnet_t                      gIf = nullptr;
static uint8_t                      gMac[6] = { 0x02, 0x37, 0x5F, 0xC0, 0x00, 0x01 };
static volatile tb375fc_eth_tx_cb_t gTxCb = nullptr;
static bool                         gPower = true;
static bool                         gLinkSuppressed = false;
static bool                         gKeyed = false;
static bool                         gAssocModern = true;
static volatile bool                gJoinPending = false;
static int                          gAssocResult = kAssocPending;
static unsigned                     gScanCursor = 0;
static unsigned                     gBeaconScanCursor = 0;
static uint64_t                     gBeaconRefreshAfter = 0ULL;
static volatile unsigned            gScanning = 0;
static volatile uint32_t            gScanReadSinceReq = 0;
static uint32_t                     gScanDoneLogCount = 0;
static uint32_t                     gScanReqLogCount = 0;
static uint32_t                     gScanResLogCount = 0;
static uint32_t                     gScanEioLogCount = 0;
static thread_call_t                gCachedScanCall = nullptr;
static thread_call_t                gFastScanEventCall = nullptr;
static uint32_t                     gLoggedMask[32] = {};
static uint32_t                     gRxOk = 0, gRxErr = 0, gRxNoBuf = 0, gTxOk = 0, gTxDrop = 0;

static uint64_t continuous_ns(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

static uint32_t channel_to_mhz(uint8_t ch, uint8_t band) {
    if (band == 2U || ch > 14U) return 5000U + static_cast<uint32_t>(ch) * 5U;
    if (ch == 14U) return 2484U;
    if (ch >= 1U && ch <= 13U) return 2407U + static_cast<uint32_t>(ch) * 5U;
    return 2412U;
}

static void fill_channel(a80211_channel &c, uint32_t mhz) {
    c.version = 1U;
    if (mhz >= 4900U) {
        c.channel = (mhz - 5000U) / 5U;
        c.flags = 0x2U | 0x10U; /* 20MHz | 5GHz */
    } else {
        c.channel = (mhz == 2484U) ? 14U : ((mhz - 2407U) / 5U);
        c.flags = 0x2U | 0x8U;  /* 20MHz | 2.4GHz */
    }
}

/* =========================================================================
 * Kernel Events (IEEE 802.11 + BSD Data-Link)
 * ========================================================================= */

static void post_80211_event(uint32_t code, const void *payload, size_t len) {
    char ifname[16] = "en0";
    struct kev_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;    /* KEV_IEEE80211_CLASS */
    msg.kev_subclass = 1; /* KEV_APPLE80211_SUBCLASS */
    msg.event_code = code;
    msg.dv[0].data_length = sizeof(ifname);
    msg.dv[0].data_ptr = ifname;
    if (payload && len > 0) {
        msg.dv[1].data_length = static_cast<uint32_t>(len);
        msg.dv[1].data_ptr = const_cast<void *>(payload);
    }
    int err = tb375fc_kev_post(&msg);
    if (code != kEvScanDone || err != 0 || gScanDoneLogCount++ < 24U) {
        kprintf("[tb375fc-wifinet] post_80211_event code=%u len=%zu -> %d\n", code, len, err);
    }
}

static void post_bsd_link(bool up) {
    if (!gIf) return;
    ifnet_set_flags(gIf, up ? IFF_RUNNING : 0, IFF_RUNNING);
    struct net_event_data ned;
    memset(&ned, 0, sizeof(ned));
    ned.if_family = IFNET_FAMILY_ETHERNET;
    ned.if_unit = 0;
    strlcpy(ned.if_name, "en", sizeof(ned.if_name));

    struct kev_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = KEV_NETWORK_CLASS;
    msg.kev_subclass = KEV_DL_SUBCLASS;
    msg.event_code = up ? KEV_DL_LINK_ON : KEV_DL_LINK_OFF;
    msg.dv[0].data_length = sizeof(ned);
    msg.dv[0].data_ptr = &ned;
    (void)tb375fc_kev_post(&msg);
}

static void post_link_down(bool involuntary, uint32_t reason) {
    post_bsd_link(false);
    a80211_link_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.down = 1;
    ev.involuntary = involuntary ? 1 : 0;
    ev.reason = reason;
    post_80211_event(kEvLinkChanged, &ev, sizeof(ev));
    post_80211_event(kEvSsidChanged, nullptr, 0);
    post_80211_event(kEvBssidChanged, nullptr, 0);
}

static void post_assoc_done_event(void) {
    if (gAssocModern) {
        a80211_assoc_event27 *ev = static_cast<a80211_assoc_event27 *>(IOMallocData(sizeof(*ev)));
        if (ev) {
            memset(ev, 0, sizeof(*ev));
            ev->result = static_cast<uint32_t>(gAssocResult);
            ev->has_result = 1U;
            Tb375fcWifiStatusOut st;
            tb375fc_wifi_get_status(&st);
            memcpy(ev->attempts[0], st.bssid, 6U);
            post_80211_event(kEvAssocDone, ev, sizeof(*ev));
            IOFreeData(ev, sizeof(*ev));
            return;
        }
    }
    post_80211_event(kEvAssocDone, nullptr, 0);
}

static void cached_scan_done_cb(thread_call_param_t, thread_call_param_t) {
    tb375fc_wifinet_on_scan_done();
}

static void fast_scan_event_cb(thread_call_param_t, thread_call_param_t) {
    /* If wifid already started reading GET type=11 directly, do not disturb gScanCursor.
     * Otherwise wifid is waiting for kEvScanDone (because kCardCaps bit 46 is set): wake it! */
    if (__atomic_load_n(&gScanReadSinceReq, __ATOMIC_ACQUIRE) == 0U) {
        tb375fc_wifinet_on_scan_done();
    }
}

static uint32_t newest_cached_age_ms(void) {
    int cnt = tb375fc_wifi_bss_count();
    if (cnt <= 0) return 0xFFFFFFFFU;
    uint64_t now_ms = continuous_ns() / 1000000ULL;
    uint32_t best = 0xFFFFFFFFU;
    for (int i = 0; i < cnt; ++i) {
        Tb375fcWifiScanEntry e;
        uint64_t seen_ms = 0;
        if (tb375fc_wifi_bss_get(i, &e, nullptr, 0, nullptr, &seen_ms) == 0 && seen_ms > 0) {
            uint32_t age = (now_ms >= seen_ms) ? static_cast<uint32_t>(now_ms - seen_ms) : 0U;
            if (age < best) best = age;
        }
    }
    return best;
}

/* =========================================================================
 * Traffic Sniffer (ARP/DHCP diagnostics) + ifnet TX/RX
 * ========================================================================= */

static void note_eth_frame(const uint8_t *e, size_t n, bool out) {
    if (n < 14) return;
    uint16_t ethertype = static_cast<uint16_t>((e[12] << 8) | e[13]);
    static uint32_t arp_shown[2] = {};
    static uint32_t dhcp_shown[2] = {};
    if (ethertype == 0x0806U && n >= 42U) {
        if (arp_shown[out ? 1 : 0]++ < 8U) {
            kprintf("[tb375fc-wifinet] ARP %s op=%u %u.%u.%u.%u -> %u.%u.%u.%u\n",
                    out ? "TX" : "RX", e[21], e[28], e[29], e[30], e[31], e[38], e[39], e[40], e[41]);
        }
    } else if (ethertype == 0x0800U && n >= 34U) {
        const uint8_t *ip = e + 14;
        unsigned ihl = (ip[0] & 0x0FU) * 4U;
        if (ip[9] == 17U && n >= 14U + ihl + 8U) {
            const uint8_t *udp = ip + ihl;
            uint16_t sp = static_cast<uint16_t>((udp[0] << 8) | udp[1]);
            uint16_t dp = static_cast<uint16_t>((udp[2] << 8) | udp[3]);
            if ((sp == 67U || sp == 68U) && (dp == 67U || dp == 68U) && n >= 14U + ihl + 8U + 240U) {
                const uint8_t *b = udp + 8;
                size_t bl = n - static_cast<size_t>(b - e);
                unsigned msg = 0;
                for (size_t o = 240; o + 2 <= bl && b[o] != 255; o += b[o] ? (2U + b[o + 1]) : 1U) {
                    if (b[o] == 53 && o + 2 < bl) { msg = b[o + 2]; break; }
                }
                if (dhcp_shown[out ? 1 : 0]++ < 16U) {
                    kprintf("[tb375fc-wifinet] DHCP %s msg=%u yiaddr=%u.%u.%u.%u\n",
                            out ? "TX" : "RX", msg, b[16], b[17], b[18], b[19]);
                }
            }
        }
    }
}

static errno_t if_output(ifnet_t ifp, mbuf_t m) {
    if (!m) return 0;
    size_t length = mbuf_pkthdr_len(m);
    tb375fc_eth_tx_cb_t cb = gTxCb;
    if (cb && length >= 14 && length <= 1600) {
        uint8_t frame[1600];
        if (mbuf_copydata(m, 0, length, frame) == 0) {
            note_eth_frame(frame, length, true);
            if (cb(frame, static_cast<uint32_t>(length)) == 0) {
                gTxOk++;
                ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(length), 0);
            } else {
                gTxDrop++;
            }
        }
    }
    mbuf_freem(m);
    return 0;
}

static void if_event_stub(ifnet_t, const struct kev_msg *) {}

/* =========================================================================
 * Apple80211 Request Handling
 * ========================================================================= */

static int copy_out(const apple80211req &rq, const void *src, size_t size) {
    if (rq.req_len == 0 || !rq.req_data) return EINVAL;
    return copyout(src, rq.req_data, rq.req_len < size ? rq.req_len : size);
}

static int answer_value(apple80211req &rq, uint32_t value) {
    if (rq.req_len == 0 || !rq.req_data) {
        rq.req_val = static_cast<int32_t>(value);
        return 0;
    }
    const uint32_t w[2] = { 1U, value };
    return copy_out(rq, w, sizeof(w));
}

static int answer_bytes(apple80211req &rq, const void *src, uint32_t size) {
    if (!rq.req_data) return EINVAL;
    const uint32_t n = rq.req_len < size ? rq.req_len : size;
    rq.req_len = size;
    return copyout(src, rq.req_data, n);
}

static int copy_in(const apple80211req &rq, void *dst, size_t size) {
    if (!rq.req_data) return EINVAL;
    memset(dst, 0, size);
    return copyin(rq.req_data, dst, rq.req_len < size ? rq.req_len : size);
}

static void fill_scan_result(a80211_scan_result &r, const Tb375fcWifiScanEntry &e,
                             const uint8_t *ies, uint16_t ie_len, uint64_t seen_ms,
                             uint32_t req_len) {
    memset(&r, 0, sizeof(r));
    r.version = 1U;
    fill_channel(r.ch, channel_to_mhz(e.channel, e.band));
    r.noise_known = 1U;
    r.noise = -95;
    int16_t rssi = (e.rssi < 0) ? static_cast<int16_t>(e.rssi) : static_cast<int16_t>(-65);
    r.rssi = rssi;
    r.snr = (rssi > -95) ? static_cast<int16_t>(rssi + 95) : 0;
    r.beacon_interval = e.beacon_interval ? e.beacon_interval : 100U;
    r.capability = e.cap_info ? e.cap_info : ((e.security != WIFI_SEC_OPEN) ? 0x0411U : 0x0401U);
    memcpy(r.bssid, e.bssid, 6U);
    r.ssid_length = (e.ssid_len <= 32U) ? e.ssid_len : 32U;
    if (r.ssid_length > 0) memcpy(r.ssid, e.ssid, r.ssid_length);

    uint64_t now_ns = continuous_ns();
    uint64_t now_ms = now_ns / 1000000ULL;
    uint32_t age_ms = (seen_ms > 0 && now_ms >= seen_ms)
                          ? static_cast<uint32_t>(now_ms - seen_ms)
                          : 500U;
    r.age_ms = age_ms;
    uint64_t age_ns = static_cast<uint64_t>(age_ms) * 1000000ULL;
    r.timestamp = (now_ns > age_ns) ? (now_ns - age_ns) : 0ULL;

    uint16_t room = 0;
    if (req_len > 0x8cu) {
        uint32_t avail = req_len - 0x8cu;
        room = static_cast<uint16_t>(avail < sizeof(r.elements) ? avail : sizeof(r.elements));
    }
    if (ies && ie_len > 0 && room > 0) {
        uint16_t n = (ie_len < room) ? ie_len : room;
        memcpy(r.elements, ies, n);
        r.elements_length = n;
    }
}

static void detect_country_code(char cc[3]) {
    cc[0] = 'C'; cc[1] = 'N'; cc[2] = '\0';
    int best_rssi = -200;
    int cnt = tb375fc_wifi_bss_count();
    uint8_t ies[512];
    for (int i = 0; i < cnt; ++i) {
        Tb375fcWifiScanEntry e;
        uint16_t ilen = 0;
        if (tb375fc_wifi_bss_get(i, &e, ies, sizeof(ies), &ilen, nullptr) != 0) continue;
        if (static_cast<int>(e.rssi) <= best_rssi) continue;
        for (uint16_t o = 0; o + 2U <= ilen && o + 2U + ies[o + 1] <= ilen; o += 2U + ies[o + 1]) {
            if (ies[o] == 7U && ies[o + 1] >= 2U &&
                ies[o + 2] >= 'A' && ies[o + 2] <= 'Z' &&
                ies[o + 3] >= 'A' && ies[o + 3] <= 'Z') {
                cc[0] = static_cast<char>(ies[o + 2]);
                cc[1] = static_cast<char>(ies[o + 3]);
                best_rssi = e.rssi;
                break;
            }
        }
    }
}

static uint32_t map_wifi_state(const Tb375fcWifiStatusOut &st) {
    if (!gPower || gLinkSuppressed || !st.fw_ready) return 0U;
    switch (st.state) {
    case WIFI_STATE_SCANNING:    return 1U;
    case WIFI_STATE_AUTH:        return 2U;
    case WIFI_STATE_ASSOC:
    case WIFI_STATE_EAPOL:       return 3U;
    case WIFI_STATE_CONNECTED:   return 4U;
    default:                     return 0U;
    }
}

static int handle_apple80211(bool is_set, apple80211req &rq) {
    Tb375fcWifiStatusOut st;
    tb375fc_wifi_get_status(&st);
    const bool visible_up = gPower && !gLinkSuppressed && (st.state == WIFI_STATE_CONNECTED);

    union Scratch {
        uint8_t              raw[5120];
        a80211_channels_list chans;
        a80211_scan_result   res;
    };
    Scratch *sp = static_cast<Scratch *>(IOMallocData(sizeof(Scratch)));
    if (!sp) return ENOMEM;
    memset(sp, 0, sizeof(Scratch));
    struct AutoFree { Scratch *p; ~AutoFree() { IOFreeData(p, sizeof(Scratch)); } } guard{sp};
    uint32_t *w = reinterpret_cast<uint32_t *>(sp->raw);

    const int type = rq.req_type;
    if (is_set) {
        switch (type) {
        case kPower: {
            uint32_t in[6];
            if (copy_in(rq, in, sizeof(in))) return EFAULT;
            gPower = (in[2] != 0U);
            kprintf("[tb375fc-wifinet] SET power=%u\n", in[2]);
            if (!gPower) {
                gLinkSuppressed = true;
                bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
                tb375fc_wifi_async_disconnect();
                post_link_down(false, 0);
                if (pending) { gAssocResult = kAssocFailed; post_assoc_done_event(); }
            } else {
                gLinkSuppressed = false;
            }
            post_80211_event(kEvPowerChanged, nullptr, 0);
            return 0;
        }
        case kScanReq:
        case kScanReqMultiple: {
            if (!gPower) return ENETDOWN;
            uint32_t scan_type = 0;
            uint32_t ssid_len = 0;
            const uint8_t *ssid = nullptr;
            if (type == kScanReq) {
                if (copy_in(rq, sp->raw, 0x80u)) return EFAULT;
                memcpy(&ssid_len, sp->raw + 16, 4);
                ssid = sp->raw + 20;
                memcpy(&scan_type, sp->raw + 0x34, 4);
                if (gScanReqLogCount < 4U) {
                    uint32_t hdr[16] = {};
                    memcpy(hdr, sp->raw, sizeof(hdr));
                    kprintf("[tb375fc-wifinet] scan10 hdr: w0..3=%x/%x/%x/%x w4..7=%x/%x/%x/%x w12..15=%x/%x/%x/%x\n",
                            hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7],
                            hdr[12], hdr[13], hdr[14], hdr[15]);
                }
            } else {
                if (copy_in(rq, sp->raw, 0x220u)) return EFAULT;
                memcpy(&scan_type, sp->raw + 0x200, 4);
                uint32_t n_ssids = 0;
                memcpy(&n_ssids, sp->raw + 8, 4);
                if (n_ssids == 1U) {
                    uint32_t elen = 0;
                    memcpy(&elen, sp->raw + 0x0cu + 4u, 4);
                    if (elen > 0 && elen <= 32U) {
                        ssid_len = elen;
                        ssid = sp->raw + 0x0cu + 8u;
                    }
                }
            }
            int held = tb375fc_wifi_bss_count();
            uint32_t newest_age = newest_cached_age_ms();
            if (gScanReqLogCount++ < 32U) {
                kprintf("[tb375fc-wifinet] scan req #%u type=%d len=%u scan_type=%u ssid_len=%u held=%d age=%ums state=%u\n",
                        gScanReqLogCount, type, rq.req_len, scan_type, ssid_len, held, newest_age, st.state);
            }
            __atomic_store_n(&gScanReadSinceReq, 0U, __ATOMIC_RELEASE);
            /* scan_type==3 (fast/cached): serve from cache ONLY if fresh (<20s) AND still schedule
             * a fallback kEvScanDone (40ms) in case wifid waits for ScanDoneEvent (kCardCaps bit 46)!
             * If cache is stale (>=20s), run a real 1.3s RF scan to refresh timestamps & post kEvScanDone. */
            if (scan_type == 3U && held > 0 && newest_age < 20000U) {
                gScanCursor = 0;
                if (!gFastScanEventCall) gFastScanEventCall = thread_call_allocate(fast_scan_event_cb, nullptr);
                if (gFastScanEventCall) {
                    uint64_t dl = 0;
                    clock_interval_to_deadline(40, kMillisecondScale, &dl);
                    thread_call_enter_delayed(gFastScanEventCall, dl);
                }
                return 0;
            }
            /* While joined/joining, answer from cache so active link/DHCP is never interrupted */
            if ((st.state >= WIFI_STATE_AUTH) && held > 0) {
                if (!gCachedScanCall) gCachedScanCall = thread_call_allocate(cached_scan_done_cb, nullptr);
                __atomic_store_n(&gScanning, 1U, __ATOMIC_RELEASE);
                gScanCursor = 0;
                uint64_t dl = 0;
                clock_interval_to_deadline(600, kMillisecondScale, &dl);
                thread_call_enter_delayed(gCachedScanCall, dl);
                return 0;
            }
            __atomic_store_n(&gScanning, 1U, __ATOMIC_RELEASE);
            gScanCursor = 0;
            if (tb375fc_wifi_async_scan((ssid && ssid_len > 0 && ssid_len <= 32U) ? ssid : nullptr,
                                        (ssid_len <= 32U) ? ssid_len : 0U) != 0) {
                __atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);
                return ENETDOWN;
            }
            return 0;
        }
        case kAssociate: {
            if (!gPower) return ENETDOWN;
            if (rq.req_len != sizeof(a80211_assoc_req592) && rq.req_len != sizeof(a80211_assoc_req656)) {
                kprintf("[tb375fc-wifinet] SET assoc unsupported len=%u\n", rq.req_len);
                return EINVAL;
            }
            union { a80211_assoc_req592 r592; a80211_assoc_req656 r656; } wire;
            if (copy_in(rq, &wire, sizeof(wire))) return EFAULT;
            a80211_assoc_params net{};
            if (rq.req_len == sizeof(a80211_assoc_req656)) {
                if (wire.r656.version != 1U) return EINVAL;
                net = wire.r656.network;
                gAssocModern = true;
                kprintf("[tb375fc-wifinet] SET assoc(656) auth=(%x/%x) ssid=\"%.*s\" bssid=%02x:%02x:%02x:%02x:%02x:%02x keylen=%u cipher=%u\n",
                        wire.r656.auth_lower, wire.r656.auth_upper,
                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,
                        net.bssid[0], net.bssid[1], net.bssid[2], net.bssid[3], net.bssid[4], net.bssid[5],
                        net.key_length, net.key_cipher);
            } else {
                if (wire.r592.version != 1U) return EINVAL;
                net = wire.r592.network;
                gAssocModern = false;
                kprintf("[tb375fc-wifinet] SET assoc(592) auth=(%x/%x) ssid=\"%.*s\" bssid=%02x:%02x:%02x:%02x:%02x:%02x keylen=%u cipher=%u\n",
                        wire.r592.auth_lower, wire.r592.auth_upper,
                        (int)(net.ssid_length <= 32U ? net.ssid_length : 32U), net.ssid,
                        net.bssid[0], net.bssid[1], net.bssid[2], net.bssid[3], net.bssid[4], net.bssid[5],
                        net.key_length, net.key_cipher);
            }
            memset(&wire, 0, sizeof(wire));

            if (net.ssid_length == 0U || net.ssid_length > 32U || net.key_length > 64U) return EINVAL;
            bool has_bssid = (net.bssid[0] | net.bssid[1] | net.bssid[2] |
                              net.bssid[3] | net.bssid[4] | net.bssid[5]) != 0;
            bool has_key = (net.key_length > 0U);
            char pass[65];
            memset(pass, 0, sizeof(pass));
            uint32_t pass_len = net.key_length;
            if (has_key) {
                if (net.key_cipher == 6U && net.key_length == 32U) {
                    /* Derived 32-byte PMK -> 64 hex chars accepted natively by Tb375fcWifiEngine */
                    static const char hex[] = "0123456789abcdef";
                    for (int i = 0; i < 32; ++i) {
                        pass[2 * i]     = hex[net.key[i] >> 4];
                        pass[2 * i + 1] = hex[net.key[i] & 0x0F];
                    }
                    pass_len = 64U;
                } else {
                    memcpy(pass, net.key, net.key_length);
                }
            }
            gLinkSuppressed = false;
            gKeyed = has_key;
            gAssocResult = kAssocPending;
            __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
            int r = tb375fc_wifi_async_join(net.ssid, net.ssid_length,
                                            has_bssid ? net.bssid : nullptr,
                                            has_key ? pass : nullptr,
                                            has_key ? pass_len : 0U);
            memset(pass, 0, sizeof(pass));
            memset(&net, 0, sizeof(net));
            if (r != 0) {
                gAssocResult = kAssocFailed;
                __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
                return EINVAL;
            }
            return 0;
        }
        case kDisassociate:
        case kDeauth: {
            kprintf("[tb375fc-wifinet] SET disconnect\n");
            gLinkSuppressed = true;
            bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
            tb375fc_wifi_async_disconnect();
            post_link_down(false, 0);
            if (pending) { gAssocResult = kAssocFailed; post_assoc_done_event(); }
            return 0;
        }
        case kScanCacheClear:
            tb375fc_wifi_clear_scan_cache();
            gScanCursor = 0;
            gBeaconScanCursor = 0;
            return 0;
        case kLocale:
        case kCountryCode:
        case kPowerSave:
        case kAuthType:
        case kCipherKey:
        case kAbortScan:
            return 0;
        default:
            return EOPNOTSUPP;
        }
    }

    /* GET requests */
    switch (type) {
    case kPower:
        w[0] = 1U; w[1] = 1U; w[2] = (gPower && st.fw_ready) ? 1U : 0U;
        return copy_out(rq, w, 24);
    case kState:
        return answer_value(rq, map_wifi_state(st));
    case kOpMode:
        return answer_value(rq, 1U); /* STA */
    case kAuthType:
        w[0] = 1U; w[1] = 1U; w[2] = gKeyed ? 0x10U : 0U; w[3] = 0U;
        return copy_out(rq, w, 16);
    case kPowerSave:
        return answer_value(rq, 0U);
    case kCardCaps: {
        /* AES, AES-CCM, PM, short slot/preamble, WPA2, WME, SGI20, NamedScan(22), ScanDoneEvent(46) */
        static const uint8_t bits[] = { 2, 3, 6, 9, 10, 14, 17, 19, 22, 46 };
        for (uint8_t b : bits) sp->raw[b / 8] |= static_cast<uint8_t>(1U << (b % 8));
        return answer_bytes(rq, sp->raw, 12);
    }
    case kPhyMode:
        w[0] = 1U;
        w[1] = 0x1U | 0x2U | 0x4U | 0x8U | 0x10U | 0x20U | 0x40U;
        w[2] = visible_up ? 0x8U : 0U;
        return copy_out(rq, w, 12);
    case kSsid: {
        if (!visible_up) return ENOENT;
        uint32_t slen = 0;
        while (slen < 32U && st.ssid[slen] != '\0') slen++;
        return answer_bytes(rq, st.ssid, slen);
    }
    case kBssid:
        if (!visible_up) return ENOENT;
        return answer_bytes(rq, st.bssid, 6);
    case kChannel:
        if (!visible_up) return ENOENT;
        w[0] = 1U;
        fill_channel(*reinterpret_cast<a80211_channel *>(sp->raw + 4),
                     channel_to_mhz(st.channel, st.band));
        return copy_out(rq, w, 16);
    /* 24A446 wifid initializes auto-join RSSI threshold to +7 dBm unless GET type=106
     * (16B: {version, min_dbm, max_dbm, threshold_dbm}) succeeds! Without this, every
     * saved AP (-65 dBm < +7) is rejected with 'Below minimum RSSI threshold'. */
    case kRssiBounds: {
        if (rq.req_len < 16U) return EINVAL;
        const int32_t bounds[4] = { 1, -127, 0, -80 };
        return copy_out(rq, bounds, sizeof(bounds));
    }
    case kRssi:
    case kNoise: {
        if (type == kRssi && !visible_up) return ENOENT;
        int32_t val = (type == kRssi) ? static_cast<int32_t>(st.rssi ? st.rssi : -55) : -95;
        w[0] = 1U; w[1] = 1U; w[2] = 0U;
        for (int i = 3; i < 13; ++i) w[i] = static_cast<uint32_t>(val);
        return copy_out(rq, w, 13 * 4);
    }
    case kRate:
        return answer_value(rq, visible_up ? 150U : 0U);
    case kTxPower:
        return answer_value(rq, 18U);
    case kDriverVersion:
    case kHardwareVersion: {
        const char *s = (type == kDriverVersion) ? "tb375fc-connsys 1" : "MT6897-soc7_0";
        strlcpy(reinterpret_cast<char *>(sp->raw), s, 256);
        return copy_out(rq, sp->raw, 256);
    }
    case kCountryCode: {
        char cc[3];
        detect_country_code(cc);
        return answer_bytes(rq, cc, 3);
    }
    case kAssociateResult:
        return answer_value(rq, static_cast<uint32_t>(gAssocResult));
    case kSupportedChannels:
    case kHwSupportedChannels: {
        static const uint16_t freqs[] = {
            2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
            5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825
        };
        sp->chans.version = 1U;
        uint32_t n = 0;
        for (uint16_t f : freqs) {
            fill_channel(sp->chans.list[n], f);
            sp->chans.list[n].flags |= 0x80U;
            n++;
        }
        sp->chans.count = n;
        return copy_out(rq, &sp->chans, sizeof(sp->chans));
    }
    case kScanResult:
    case kBeaconScanCache: {
        const bool is_beacon = (type == kBeaconScanCache);
        if (is_beacon && (rq.req_len != sizeof(a80211_scan_result) || !rq.req_data)) return EINVAL;
        if (!gPower) return ENETDOWN;
        if (!is_beacon) __atomic_fetch_add(&gScanReadSinceReq, 1U, __ATOMIC_RELAXED);
        unsigned &cursor = is_beacon ? gBeaconScanCursor : gScanCursor;
        if (is_beacon && cursor == 0U && st.state < WIFI_STATE_AUTH &&
            !__atomic_load_n(&gJoinPending, __ATOMIC_ACQUIRE) &&
            mach_absolute_time() >= __atomic_load_n(&gBeaconRefreshAfter, __ATOMIC_ACQUIRE)) {
            if (!__atomic_exchange_n(&gScanning, 1U, __ATOMIC_ACQ_REL)) {
                if (tb375fc_wifi_async_scan(nullptr, 0U) == 0) {
                    uint64_t nextDl = 0;
                    clock_interval_to_deadline(15000, kMillisecondScale, &nextDl);
                    __atomic_store_n(&gBeaconRefreshAfter, nextDl, __ATOMIC_RELEASE);
                } else {
                    __atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);
                }
            }
        }
        int count = tb375fc_wifi_bss_count();
        Tb375fcWifiScanEntry e;
        uint8_t ies[512];
        uint16_t ilen = 0;
        uint64_t seen_ms = 0;
        while (cursor < static_cast<unsigned>(count)) {
            if (tb375fc_wifi_bss_get(static_cast<int>(cursor++), &e, ies, sizeof(ies), &ilen, &seen_ms) != 0) {
                break;
            }
            fill_scan_result(sp->res, e, ies, ilen, seen_ms, rq.req_len);
            if (sp->res.age_ms > 30000U) continue;
            if (!is_beacon && gScanResLogCount++ < 24U) {
                kprintf("[tb375fc-wifinet] scan_result[%u/%d] ch=%u rssi=%d age=%ums ie=%u ssid=\"%.*s\"\n",
                        cursor, count, sp->res.ch.channel, (int)sp->res.rssi, sp->res.age_ms,
                        (unsigned)sp->res.elements_length, (int)sp->res.ssid_length, sp->res.ssid);
            }
            return copy_out(rq, &sp->res, sizeof(sp->res));
        }
        if (!is_beacon && gScanEioLogCount++ < 12U) {
            kprintf("[tb375fc-wifinet] kScanResult end-of-list (returned %u/%d)\n", cursor, count);
        }
        cursor = 0;
        return EIO; /* end-of-list sentinel expected by Apple80211 */
    }
    case kCurrentNetwork: {
        if (!visible_up) return ENOENT;
        int count = tb375fc_wifi_bss_count();
        uint8_t ies[512];
        for (int i = 0; i < count; ++i) {
            Tb375fcWifiScanEntry e;
            uint16_t ilen = 0;
            uint64_t seen_ms = 0;
            if (tb375fc_wifi_bss_get(i, &e, ies, sizeof(ies), &ilen, &seen_ms) == 0 &&
                memcmp(e.bssid, st.bssid, 6U) == 0) {
                fill_scan_result(sp->res, e, ies, ilen, seen_ms, rq.req_len);
                if (st.rssi < 0) {
                    sp->res.rssi = st.rssi;
                    sp->res.snr = (st.rssi > -95) ? static_cast<int16_t>(st.rssi + 95) : 0;
                }
                return copy_out(rq, &sp->res, sizeof(sp->res));
            }
        }
        return ENOENT;
    }
    default:
        return EOPNOTSUPP;
    }
}

static errno_t if_ioctl(ifnet_t, unsigned long cmd, void *data) {
    switch (cmd) {
    case SIOCGA80211:
    case SIOCSA80211: {
        apple80211req *rq = static_cast<apple80211req *>(data);
        uint32_t in_len = rq->req_len;
        int32_t in_val = rq->req_val;
        int err = handle_apple80211(cmd == SIOCSA80211, *rq);

        static uint32_t shown = 0;
        int t = rq->req_type;
        bool first = (t >= 0 && t < 1024 && !(gLoggedMask[t / 32] & (1U << (t % 32))));
        if (t >= 0 && t < 1024) gLoggedMask[t / 32] |= (1U << (t % 32));
        bool important = (t == kAssociate || t == kAssociateResult || t == kDisassociate || t == kPower || t == kScanReq || t == kScanReqMultiple);
        if (shown < 80 || first || important) {
            shown++;
            kprintf("[tb375fc-wifinet] ioctl #%u %s type=%d len=%u val=%d -> rc=%d (len=%u val=%d)\n",
                    shown, (cmd == SIOCSA80211) ? "SET" : "GET", t, in_len, in_val, err, rq->req_len, rq->req_val);
        }
        return err;
    }
    case SIOCGIFMEDIA: {
        static uint32_t mcnt = 0;
        if (mcnt++ < 6) kprintf("[tb375fc-wifinet] if_ioctl SIOCGIFMEDIA #%u\n", mcnt);
        struct ifmediareq *m = static_cast<struct ifmediareq *>(data);
        Tb375fcWifiStatusOut st;
        tb375fc_wifi_get_status(&st);
        bool up = gPower && !gLinkSuppressed && (st.state == WIFI_STATE_CONNECTED);
        m->ifm_current = IFM_IEEE80211 | IFM_AUTO;
        m->ifm_mask = 0;
        m->ifm_status = IFM_AVALID | (up ? IFM_ACTIVE : 0);
        m->ifm_active = IFM_IEEE80211 | IFM_AUTO;
        m->ifm_count = 1;
        return 0;
    }
    case SIOCSIFFLAGS:
    case SIOCSIFMTU:
    case SIOCADDMULTI:
    case SIOCDELMULTI:
    case SIOCSIFADDR:
    case SIOCSIFMEDIA: {
        static uint32_t ocnt = 0;
        if (ocnt++ < 12) kprintf("[tb375fc-wifinet] if_ioctl cmd=0x%lx #%u -> 0\n", cmd, ocnt);
        return 0;
    }
    default: {
        static uint32_t ucnt = 0;
        if (ucnt++ < 16) kprintf("[tb375fc-wifinet] if_ioctl UNHANDLED cmd=0x%lx #%u\n", cmd, ucnt);
        return EOPNOTSUPP;
    }
    }
}

} // namespace

/* =========================================================================
 * IORegistry Classes (Deferred OSMetaClass Registration via preModLoad/postModLoad)
 * ========================================================================= */

class IO80211Controller : public IOService {
    OSDeclareDefaultStructors(IO80211Controller)
};
OSDefineMetaClassAndStructors(IO80211Controller, IOService)

class IONetworkInterface : public IOService {
    OSDeclareDefaultStructors(IONetworkInterface)
};
OSDefineMetaClassAndStructors(IONetworkInterface, IOService)

class IO80211Interface : public IONetworkInterface {
    OSDeclareDefaultStructors(IO80211Interface)
public:
    IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE {
        static uint32_t cnt = 0;
        if (cnt++ < 4) {
            kprintf("[tb375fc-wifinet] IO80211Interface newUserClient type=%u -> unsupported (using BSD ioctl)\n",
                    static_cast<unsigned>(type));
        }
        return kIOReturnUnsupported;
    }
};
OSDefineMetaClassAndStructors(IO80211Interface, IONetworkInterface)

class IONetworkStackUserClient : public IOUserClient {
    OSDeclareDefaultStructors(IONetworkStackUserClient)
public:
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
        static uint32_t cnt = 0;
        if (cnt++ < 8) {
            char text[160] = "?";
            if (OSSerialize *s = OSSerialize::withCapacity(384)) {
                if (properties && properties->serialize(s)) strlcpy(text, s->text(), sizeof(text));
                s->release();
            }
            kprintf("[tb375fc-wifinet] IONetworkStack setProperties: %s\n", text);
        }
        return kIOReturnSuccess;
    }
    IOReturn clientClose(void) APPLE_KEXT_OVERRIDE {
        kprintf("[tb375fc-wifinet] IONetworkStack clientClose\n");
        terminate();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient)

class IONetworkStack : public IOService {
    OSDeclareDefaultStructors(IONetworkStack)
public:
    IOReturn newUserClient(task_t task, void *security, UInt32 type,
                           OSDictionary *, IOUserClient **handler) APPLE_KEXT_OVERRIDE {
        IONetworkStackUserClient *client = OSTypeAlloc(IONetworkStackUserClient);
        if (!client || !client->initWithTask(task, security, type)) {
            OSSafeReleaseNULL(client);
            return kIOReturnNoMemory;
        }
        if (!client->attach(this) || !client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        client->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
        kprintf("[tb375fc-wifinet] IONetworkStack opened (type=%u)\n", static_cast<unsigned>(type));
        *handler = client;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(IONetworkStack, IOService)

namespace {

static IOService *publishService(IOService *svc, IOService *provider, const char *name) {
    if (!svc || !svc->attach(provider)) {
        OSSafeReleaseNULL(svc);
        return nullptr;
    }
    svc->setName(name);
    if (!svc->start(provider)) {
        svc->detach(provider);
        svc->release();
        return nullptr;
    }
    svc->registerService();
    return svc;
}

static void publishWifiRegistry(const char *ifname) {
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        if (!chosen->getProperty("mac-address-wifi0")) {
            chosen->setProperty("mac-address-wifi0", gMac, 6);
        }
        chosen->release();
    }
    if (IORegistryEntry *dtWlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
        if (!dtWlan->getProperty("local-mac-address")) {
            dtWlan->setProperty("local-mac-address", gMac, 6);
        }
        dtWlan->release();
    }
    IOService *platform = IOService::getPlatform();
    if (!platform) return;

    if (IONetworkStack *stack = OSTypeAlloc(IONetworkStack)) {
        if (stack->init()) {
            stack->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
            if (publishService(stack, platform, "IONetworkStack")) {
                stack->release();
            }
        } else {
            stack->release();
        }
    }

    IO80211Controller *ctrl = OSTypeAlloc(IO80211Controller);
    IO80211Interface *wlan = OSTypeAlloc(IO80211Interface);
    if (!ctrl || !wlan || !ctrl->init() || !wlan->init()) {
        OSSafeReleaseNULL(ctrl);
        OSSafeReleaseNULL(wlan);
        kprintf("[tb375fc-wifinet] ERROR: failed to allocate IO80211 registry objects\n");
        return;
    }
    if (OSData *mac = OSData::withBytes(gMac, 6)) {
        ctrl->setProperty("IOMACAddress", mac);
        mac->release();
    }
    ctrl->setProperty("IOBuiltin", kOSBooleanTrue);
    ctrl->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
    ctrl = static_cast<IO80211Controller *>(publishService(ctrl, platform, "Tb375fcWLANController"));
    if (!ctrl) {
        wlan->release();
        return;
    }

    wlan->setProperty("IOInterfaceName", ifname);
    wlan->setProperty("BSD Name", ifname);
    wlan->setProperty("IOInterfaceNamePrefix", "en");
    if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(IFT_ETHER), 32)) {
        wlan->setProperty("IOInterfaceType", n);
        n->release();
    }
    if (OSNumber *n = OSNumber::withNumber(0ULL, 32)) {
        wlan->setProperty("IOInterfaceUnit", n);
        n->release();
    }
    wlan->setProperty("IOBuiltin", kOSBooleanTrue);
    wlan->setProperty("IOPrimaryInterface", kOSBooleanTrue);
    wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
    wlan->setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
    if (publishService(wlan, ctrl, "Tb375fcWLAN")) {
        wlan->release();
        kprintf("[tb375fc-wifinet] Published IONetworkStack + IO80211Controller + IO80211Interface (BSD Name=%s)\n", ifname);
    }
    ctrl->release();
}

static void logIOKitBusy(bool &quietSeen) {
    if (quietSeen) return;
    IOService *root = IOService::getServiceRoot();
    if (!root) return;
    const UInt32 busy = root->getBusyState();
    if (busy == 0) {
        quietSeen = true;
        kprintf("[tb375fc-wifinet] IOKit is quiet\n");
        return;
    }
    char line[180];
    int at = snprintf(line, sizeof(line), "[tb375fc-wifinet] IOKit busy=%u:", static_cast<unsigned>(busy));
    unsigned shown = 0;
    if (IORegistryIterator *it = IORegistryIterator::iterateOver(root, gIOServicePlane, kIORegistryIterateRecursively)) {
        while (IORegistryEntry *e = it->getNextObject()) {
            IOService *svc = OSDynamicCast(IOService, e);
            if (!svc || !svc->getBusyState()) continue;
            bool busyChild = false;
            if (OSIterator *ch = svc->getChildIterator(gIOServicePlane)) {
                while (OSObject *c = ch->getNextObject()) {
                    IOService *cs = OSDynamicCast(IOService, c);
                    if (cs && cs->getBusyState()) {
                        busyChild = true;
                        break;
                    }
                }
                ch->release();
            }
            if (busyChild) continue;
            if (shown < 8 && at > 0 && static_cast<size_t>(at) + 2 < sizeof(line)) {
                at += snprintf(line + at, sizeof(line) - static_cast<size_t>(at), " %s(%u)",
                               svc->getName() ? svc->getName() : "?",
                               static_cast<unsigned>(svc->getBusyState()));
                shown++;
            }
        }
        it->release();
    }
    kprintf("%s\n", line);
}

static void wifiTrafficWatch(void *, wait_result_t) {
    bool quietSeen = false;
    for (unsigned tick = 1;; ++tick) {
        IOSleep(5000);
        if (tick <= 24) logIOKitBusy(quietSeen);
        if (!gIf) continue;
        Tb375fcWifiStatusOut st;
        tb375fc_wifi_get_status(&st);
        if (st.state != WIFI_STATE_CONNECTED && (tick > 6 || (tick & 1))) continue;
        char ipstr[32] = "none";
        ifaddr_t *list = nullptr;
        if (ifnet_get_address_list_family(gIf, &list, AF_INET) == 0 && list) {
            if (list[0]) {
                struct sockaddr_in sin;
                memset(&sin, 0, sizeof(sin));
                if (ifaddr_address(list[0], reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) == 0) {
                    const uint8_t *b = reinterpret_cast<const uint8_t *>(&sin.sin_addr);
                    snprintf(ipstr, sizeof(ipstr), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
                }
            }
            ifnet_free_address_list(list);
        }
        kprintf("[tb375fc-wifinet] en0 state=%u ip=%s ssid=\"%s\" rssi=%d rx=%u(err=%u) tx=%u(drop=%u)\n",
                st.state, ipstr, st.ssid, (int)st.rssi, gRxOk, gRxErr, gTxOk, gTxDrop);
    }
}

} // namespace

/* =========================================================================
 * C Bridge Exports
 * ========================================================================= */

extern "C" void tb375fc_eth_register_tx(tb375fc_eth_tx_cb_t cb) {
    gTxCb = cb;
}

extern "C" int tb375fc_eth_rx_deliver(const uint8_t *frame, uint32_t len) {
    if (!gIf || !frame || len < 14U || len > 1600U) return -1;
    note_eth_frame(frame, len, false);
    constexpr size_t kAlign = 2;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, nullptr, &m) != 0 || !m) {
        gRxNoBuf++;
        return -2;
    }
    size_t done = 0;
    bool first = true;
    for (mbuf_t n = m; n && done < len; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < kAlign + 14) break;
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kAlign, 0);
            room -= kAlign;
        }
        size_t take = (len - done < room) ? (len - done) : room;
        memcpy(mbuf_data(n), frame + done, take);
        mbuf_setlen(n, take);
        done += take;
        first = false;
    }
    if (done != len) {
        gRxNoBuf++;
        mbuf_freem(m);
        return -3;
    }
    mbuf_pkthdr_setlen(m, len);
    mbuf_pkthdr_setrcvif(m, gIf);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    struct ifnet_stat_increment_param inc;
    memset(&inc, 0, sizeof(inc));
    inc.packets_in = 1;
    inc.bytes_in = len;
    errno_t err = ifnet_input(gIf, m, &inc);
    if (err != 0) {
        gRxErr++;
        return -4;
    }
    gRxOk++;
    return 0;
}

extern "C" void tb375fc_eth_set_link(bool up, uint64_t speed_bps) {
    if (gIf && speed_bps > 0) {
        ifnet_set_baudrate(gIf, speed_bps);
    }
    post_bsd_link(up);
}

extern "C" void tb375fc_wifinet_on_scan_done(void) {
    __atomic_store_n(&gScanning, 0U, __ATOMIC_RELEASE);
    gScanCursor = 0;
    post_80211_event(kEvScanDone, nullptr, 0);
}

extern "C" void tb375fc_wifinet_on_join_done(int rc, int bad_key) {
    __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
    if (!gPower || gLinkSuppressed) return;
    if (rc == 0) {
        gAssocResult = kAssocOk;
    } else if (bad_key) {
        gAssocResult = kAssocBadKey;
    } else if (rc == -3) {
        gAssocResult = kAssocTimeout;
    } else {
        gAssocResult = kAssocFailed;
    }
    kprintf("[tb375fc-wifinet] on_join_done rc=%d bad_key=%d -> assocRes=%d\n", rc, bad_key, gAssocResult);
    post_assoc_done_event();
    if (rc == 0) {
        post_80211_event(kEvSsidChanged, nullptr, 0);
        post_80211_event(kEvBssidChanged, nullptr, 0);
        Tb375fcWifiStatusOut st;
        tb375fc_wifi_get_status(&st);
        int32_t rssi = st.rssi < 0 ? static_cast<int32_t>(st.rssi) : -55;
        a80211_link_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.rssi = rssi;
        ev.noise = static_cast<uint16_t>(-95);
        ev.snr = static_cast<uint16_t>(rssi > -95 ? (rssi + 95) : 0);
        post_80211_event(kEvLinkChanged, &ev, sizeof(ev));
    }
}

extern "C" void tb375fc_wifinet_on_link_lost(int reason) {
    kprintf("[tb375fc-wifinet] on_link_lost reason=%d\n", reason);
    post_link_down(true, static_cast<uint32_t>(reason));
}

extern "C" void tb375fc_wifinet_start(const uint8_t mac[6]) {
    if (gIf) return;
    if (mac) memcpy(gMac, mac, 6U);

    struct ifnet_init_eparams p;
    memset(&p, 0, sizeof(p));
    p.ver = IFNET_INIT_CURRENT_VERSION;
    p.len = sizeof(p);
    p.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO;
    p.name = "en";
    p.unit = 0;
    p.family = IFNET_FAMILY_ETHERNET;
    p.subfamily = IFNET_SUBFAMILY_WIFI;
    p.type = IFT_ETHER;
    p.output = if_output;
    p.demux = ether_demux;
    p.add_proto = ether_add_proto;
    p.del_proto = ether_del_proto;
    p.check_multi = ether_check_multi;
    p.framer = ether_frameout;
    p.ioctl = if_ioctl;
    p.event = if_event_stub;
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    p.broadcast_addr = bcast;
    p.broadcast_len = 6;

    ifnet_t ifp = nullptr;
    errno_t err = ifnet_allocate_extended(&p, &ifp);
    if (err != 0 || !ifp) {
        kprintf("[tb375fc-wifinet] ERROR: ifnet_allocate_extended failed: %d\n", err);
        return;
    }
    ifnet_set_mtu(ifp, 1500);
    ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
    ifnet_set_baudrate(ifp, 150000000ULL);
    ifnet_set_hdrlen(ifp, 14);
    ifnet_set_addrlen(ifp, 6);
    ifnet_set_eflags(ifp, IFEF_ENQUEUE_MULTI, IFEF_ENQUEUE_MULTI);

    err = ifnet_attach(ifp, nullptr);
    if (err != 0) {
        kprintf("[tb375fc-wifinet] ERROR: ifnet_attach failed: %d\n", err);
        ifnet_release(ifp);
        return;
    }
    ifnet_set_lladdr(ifp, gMac, 6);
    err = bpf_attach(ifp, DLT_EN10MB, 14, nullptr, nullptr);
    if (err != 0) {
        kprintf("[tb375fc-wifinet] WARN: bpf_attach failed: %d\n", err);
    }
    gIf = ifp;
    ifnet_set_flags(ifp, IFF_UP, IFF_UP);

    publishWifiRegistry("en0");

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(wifiTrafficWatch, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
        thread_deallocate(th);
    }

    kprintf("[tb375fc-wifinet] en0 UP (IFNET_SUBFAMILY_WIFI) MAC=%02x:%02x:%02x:%02x:%02x:%02x caps=0x%x\n",
            gMac[0], gMac[1], gMac[2], gMac[3], gMac[4], gMac[5],
            ifnet_capabilities_enabled(ifp));
}
