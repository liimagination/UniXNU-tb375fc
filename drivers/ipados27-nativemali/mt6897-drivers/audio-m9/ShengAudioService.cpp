// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB375FC (MT6897) CoreAudio HAL IOService ("ShengAudio" / "ShengAudioUserClient")
// Bridges iPadOS 27 audiomxd (Tb375fcAudio.driver) to Tb375fcAudio.cpp (MT6897 AFE + 4x AW883xx).
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include "ref/ShengAudioAbi.h"

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type);
extern "C" int sheng_audio_request(uint32_t selector);
extern "C" {
volatile int32_t native_audio_service[8];
volatile uint64_t native_audio_clock[4];
}
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t pmap_find_pa(void *pmap, uint64_t va);
extern "C" void kprintf(const char *fmt, ...);

static IOReturn setHostClock(task_t task, uint64_t address) {
    constexpr uint64_t kApple = 0x4176e36000000000ULL;   // 24000000.0
    native_audio_clock[1] = address;
    native_audio_clock[2] = 0;
    native_audio_clock[3] = 0;
    native_audio_clock[0] = 1;
    if ((address & 7ULL) || address < 0x180000000ULL || address >= 0x400000000ULL) {
        return kIOReturnBadArgument;
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, 8, kIODirectionOut, task);
    if (!memory) return kIOReturnNoMemory;
    native_audio_clock[0] = 2;
    IOReturn r = memory->prepare();
    if (r != kIOReturnSuccess) {
        memory->release();
        return r;
    }
    uint64_t seen = 0;
    native_audio_clock[0] = 3;
    r = copyin(address, &seen, 8) ? kIOReturnNotReadable : kIOReturnNoResources;
    native_audio_clock[3] = seen;
    const uint64_t pa = (r == kIOReturnNoResources) ? pmap_find_pa(get_task_pmap(task), address) : 0;
    native_audio_clock[2] = pa;
    if (pa) {
        native_audio_clock[0] = 4;
        volatile uint64_t *value = reinterpret_cast<volatile uint64_t *>(phystokv(pa));
        mach_timebase_info_data_t tb = {};
        clock_timebase_info(&tb);
        const uint64_t hz = (tb.numer > 0) ? (1000000000ULL * tb.denom / tb.numer) : 24000000ULL;
        const unsigned top = 63U - static_cast<unsigned>(__builtin_clzll(hz));
        const uint64_t bits = (static_cast<uint64_t>(1023U + top) << 52) |
                              ((hz << (52U - top)) & ((1ULL << 52) - 1ULL));
        r = kIOReturnUnsupported;
        if (*value == seen && (seen == kApple || seen == bits)) {
            native_audio_clock[0] = 5;
            if (*value != bits) {
                *value = bits;
                __asm__ volatile("dsb sy" ::: "memory");
            }
            native_audio_clock[0] = 0;
            r = kIOReturnSuccess;
            kprintf("[tb375fc-audio] setHostClock: hz=%llu bits=0x%016llx (seen=0x%016llx) OK\n",
                    hz, bits, seen);
        }
    }
    memory->complete();
    memory->release();
    return r;
}

class ShengAudio : public IOService {
    OSDeclareDefaultStructors(ShengAudio)
public:
    bool startAudio() {
        setProperty("NativeSandboxGrantAll", kOSBooleanTrue);
        setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
        setProperty("IOUserClientClass", "ShengAudioUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(ShengAudio, IOService)

class ShengAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(ShengAudioUserClient)
    task_t owner = nullptr;
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
        owner = task;
        return true;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(ShengAudio, provider) || !IOUserClient::start(provider)) return false;
        native_audio_service[1] = native_audio_service[1] + 1;
        kprintf("[tb375fc-audio] ShengAudioUserClient opened (#%d)\n", native_audio_service[1]);
        return true;
    }
    IOReturn clientClose() override {
        sheng_audio_request(ShengAudioStopOutput);
        sheng_audio_request(ShengAudioStopInput);
        native_audio_service[2] = native_audio_service[2] + 1;
        kprintf("[tb375fc-audio] ShengAudioUserClient closed (#%d)\n", native_audio_service[2]);
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = sheng_audio_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;   // caller consumes reference
        native_audio_service[5] = native_audio_service[5] + 1;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override {
        if (selector == ShengAudioSetHostClock && args->scalarInputCount == 1 && !args->structureInputSize) {
            return setHostClock(owner, args->scalarInput[0]);
        }
        if (selector > ShengAudioStopInput || args->scalarInputCount || args->structureInputSize) {
            return kIOReturnBadArgument;
        }
        native_audio_service[3] = native_audio_service[3] + 1;
        if (sheng_audio_request(selector)) {
            native_audio_service[4] = native_audio_service[4] + 1;
            return kIOReturnNotReady;
        }
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(ShengAudioUserClient, IOUserClient)

extern "C" void sheng_audio_service_start(void) {
    ShengAudio *audio = OSTypeAlloc(ShengAudio);
    if (!audio || !audio->init() || !audio->attach(IOService::getPlatform())) {
        if (audio) audio->release();
        native_audio_service[0] = -1;
        kprintf("[tb375fc-audio] ERROR: ShengAudio attach failed\n");
        return;
    }
    if (!audio->start(IOService::getPlatform()) || !audio->startAudio()) {
        native_audio_service[0] = -2;
        audio->detach(IOService::getPlatform());
        audio->release();
        kprintf("[tb375fc-audio] ERROR: ShengAudio start failed\n");
        return;
    }
    native_audio_service[0] = 1;
    audio->release();
    kprintf("[tb375fc-audio] IOService \"ShengAudio\" PUBLISHED!\n");
}
