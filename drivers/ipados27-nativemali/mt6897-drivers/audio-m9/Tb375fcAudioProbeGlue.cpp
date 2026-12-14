/* SPDX-License-Identifier: MIT */
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void _GLOBAL__sub_I_ShengAudioService_cpp(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void tb375fc_audio_register_classes(void);
void kprintf(const char *fmt, ...);
}

extern "C" void tb375fc_audio_register_classes(void) {
    static bool registered = false;
    if (registered) return;
    registered = true;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        kprintf("[tb375fc-audio] ERROR: OSMetaClass::preModLoad failed!\n");
        return;
    }
    _GLOBAL__sub_I_ShengAudioService_cpp();
    OSReturn rc = OSMetaClass::postModLoad(handle);
    kprintf("[tb375fc-audio] postModLoad rc=0x%x\n", rc);
}
