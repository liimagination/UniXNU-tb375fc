/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Tb375fcWifiProbeGlue.cpp — Non-late bootstrap glue for TB375FC M6 Wi-Fi 6.
 * Runs OSMetaClass::preModLoad/postModLoad for both late-registered
 * Tb375fcConnSys and Tb375fcWifiNet IOService/IOUserClient classes, then
 * launches the MT6897 ConnSys Wi-Fi 6 bring-up worker.
 */
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include "Tb375fcWifiBridge.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void tb375fc_connsys_mod_init(void) __asm("__GLOBAL__sub_I_Tb375fcConnSys.cpp");
void tb375fc_wifinet_mod_init(void) __asm("__GLOBAL__sub_I_Tb375fcWifiNet.cpp");
}

extern "C" void tb375fc_wifi_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;

    uint32_t mode = 0;
    if (!PE_parse_boot_argn("connsys", &mode, sizeof(mode)) || mode == 0U) {
        IOLog("Tb375fcWifi: skipped (connsys=%u)\n", mode);
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcWifi: preModLoad failed\n");
        return;
    }
    tb375fc_connsys_mod_init();
    tb375fc_wifinet_mod_init();
    OSReturn postKr = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcWifi: postModLoad status=0x%x (connsys=%u)\n", postKr, mode);
    if (postKr != kOSReturnSuccess) {
        return;
    }

    tb375fc_connsys_start_worker();
}
