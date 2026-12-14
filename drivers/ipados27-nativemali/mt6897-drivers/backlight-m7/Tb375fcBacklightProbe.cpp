// SPDX-License-Identifier: MIT
// Non-late bootstrap glue for Tb375fcBacklight (keeps __mod_init_func size invariant).
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void tb375fc_backlight_mod_init(void) __asm("__GLOBAL__sub_I_Tb375fcBacklight.cpp");
void tb375fc_backlight_start_impl(void);
}

extern "C" void tb375fc_backlight_probe(void) {
    static bool started = false;
    if (started) return;
    started = true;
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("backlight", &enabled, sizeof(enabled)) || enabled == 0u) {
        IOLog("Tb375fcBacklight: disabled by boot-args (backlight=%u)\n", enabled);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcBacklight: preModLoad failed\n");
        return;
    }
    tb375fc_backlight_mod_init();
    OSReturn rc = OSMetaClass::postModLoad(handle);
    if (rc != kOSReturnSuccess) {
        IOLog("Tb375fcBacklight: postModLoad failed rc=0x%x\n", rc);
        return;
    }
    tb375fc_backlight_start_impl();
}
