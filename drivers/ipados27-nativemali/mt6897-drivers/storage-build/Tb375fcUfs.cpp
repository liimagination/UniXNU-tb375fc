/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TB375FC / MT6897 read-only UFS block storage driver (M3).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBSD.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSBoolean.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <libkern/crypto/sha2.h>
#include "Tb375fcUfsTransport.h"
#include "Tb375fcIpadosRoot.h"
extern "C" void tb375fc_storage_ram_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
extern "C" IOService *tb375fc_create_ram_block(void);

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb375fc_storage_disk_init(void) __asm__("__GLOBAL__sub_I_Tb375fcUfs.cpp");
extern "C" const OSMetaClass *tb375fc_storage_parent(void);
extern "C" void native_source_storage_start(void);
extern "C" int tb375fc_ufs_find_apfs_volumes(char (*dev_paths)[64], char (*uuids)[40], unsigned max_vols);

static const OSMetaClass *storageParent;

extern "C" const OSMetaClass *tb375fc_storage_parent(void)
{
    if (!storageParent) panic("TB375FC storage: original IOBlockStorageDevice not ready");
    return storageParent;
}

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++) v |= (uint64_t)p[i] << (i * 8);
    return v;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void format_uuid_be(const uint8_t u[16], char out[37])
{
    static const char hex[] = "0123456789ABCDEF";
    unsigned at = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[at++] = '-';
        out[at++] = hex[u[i] >> 4];
        out[at++] = hex[u[i] & 15];
    }
    out[at] = 0;
}

class Tb375fcUfs : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(Tb375fcUfs)
    IOLock *gate = nullptr;
    uint32_t first = 0, blocks = 0;
    unsigned role = kIpadosRootCount;
    bool online = false;
    uint64_t reads = 0, failures = 0, blocksRead = 0;
    uint8_t *page = nullptr;
    char label[40] = {};

    int readChunk(uint32_t lba, uint32_t n) {
        if (!page || !n || n > TB375FC_UFS_MAX_BLOCKS || lba < first || lba - first >= blocks || n > blocks - (lba - first)) return -1;
        return ipadosRootRead(role, lba - first, n, page);
    }
    int readOne(uint32_t lba) { return readChunk(lba, 1u); }
public:
    void setIpadosWindow(unsigned index)
    {
        role = index;
        first = kIpadosRootSpecs[index].firstLba;
        blocks = kIpadosRootSpecs[index].blocks;
        strlcpy(label, kIpadosRootSpecs[index].label, sizeof(label));
    }
    int authenticates(const char *uuid, uint8_t *digest) const
    {
        if (role >= kIpadosRootCount || !uuid ||
            strcmp(uuid, kIpadosRootSpecs[role].uuidString)) return 0;
        if (digest) memcpy(digest, ipadosRoots[role].envelopeDigest, 48);
        return 1;
    }
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
#if TARGET_OS_OSX
    IOReturn doLockUnlockMedia(bool) override { return kIOReturnUnsupported; }
    IOReturn reportLockability(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn reportPollRequirements(bool *req, bool *exp) override {
        if (req) *req = false;
        if (exp) *exp = false;
        return kIOReturnSuccess;
    }
#endif
    char *getVendorString() override { return const_cast<char *>("TB375FC"); }
    char *getProductString() override { return label[0] ? label : const_cast<char *>("MT6897 UFS LUN2"); }
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
    char *getAdditionalDeviceInfoString() override { return const_cast<char *>("MT6897 ufshc@0x112b0000 RO"); }
    IOReturn reportBlockSize(UInt64 *v) override { *v = 4096; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *v) override { *v = blocks - 1; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *v) override { *v = true; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = online;
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn doSynchronizeCache() override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
    IOReturn getWriteCacheState(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64,
        IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors(Tb375fcUfs, IOBlockStorageDevice)

extern "C" int native_ufs_block_authenticates(IOService *provider, const char *uuid, uint8_t *digest)
{
    const auto disk = OSDynamicCast(Tb375fcUfs, provider);
    return disk ? disk->authenticates(uuid, digest) : -1;
}

bool Tb375fcUfs::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider) || !blocks) return false;
    gate = IOLockAlloc();
    page = static_cast<uint8_t *>(IOMalloc(4096 * TB375FC_UFS_MAX_BLOCKS));
    if (!gate || !page) return false;
    int error = readOne(first);
    if (error) {
        IOLog("Tb375fcUfs[%s]: first READ(10) failed lba=%u error=%d\n", label, first, error);
        return false;
    }
    IOLog("Tb375fcUfs[%s]: block0 magic=%02x%02x%02x%02x (+32=%c%c%c%c) lba=%u blocks=%u readonly=1\n",
        label, page[0], page[1], page[2], page[3],
        (page[32] >= 32 && page[32] < 127) ? page[32] : '.',
        (page[33] >= 32 && page[33] < 127) ? page[33] : '.',
        (page[34] >= 32 && page[34] < 127) ? page[34] : '.',
        (page[35] >= 32 && page[35] < 127) ? page[35] : '.',
        first, blocks);
    if (OSDictionary *proto = OSDictionary::withCapacity(2)) {
        if (OSString *vi = OSString::withCString("Virtual Interface")) {
            proto->setObject("Physical Interconnect", vi);
            vi->release();
        }
        if (OSString *loc = OSString::withCString("Internal")) {
            proto->setObject("Physical Interconnect Location", loc);
            loc->release();
        }
        setProperty("Protocol Characteristics", proto);
        proto->release();
    }
    if (OSDictionary *dc = OSDictionary::withCapacity(1)) {
        if (OSString *mt = OSString::withCString("Solid State")) {
            dc->setObject("Medium Type", mt);
            mt->release();
        }
        setProperty("Device Characteristics", dc);
        dc->release();
    }
    online = true;
    registerService();
    return true;
}

IOReturn Tb375fcUfs::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
    if (!buffer || !completion || !completion->action || !count || block >= blocks ||
        count > blocks - block || buffer->getLength() < count * 4096) return kIOReturnBadArgument;
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    if (!gate) return kIOReturnNotReady;
    IOLockLock(gate);
    if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
    uint64_t done = 0;
    int error = 0;
    for (uint64_t i = 0; i < count; ) {
        uint32_t chunk = (count - i > TB375FC_UFS_MAX_BLOCKS) ? TB375FC_UFS_MAX_BLOCKS : (uint32_t)(count - i);
        error = readChunk(first + (uint32_t)(block + i), chunk);
        if (error) break;
        uint64_t cbytes = (uint64_t)chunk * 4096ULL;
        if (buffer->writeBytes(done, page, cbytes) != cbytes) { error = -1; break; }
        done += cbytes;
        i += chunk;
    }
    reads++;
    blocksRead += done / 4096;
    if (error) failures++;
    if (reads <= 8 || !(reads & 2047) || (error && failures <= 16))
        IOLog("Tb375fcUfs[%s]: read=%llu block=%llu count=%llu done=%llu error=%d\n",
            label, reads, block, count, done, error);
    IOLockUnlock(gate);
    completion->action(completion->target, completion->parameter,
        error ? kIOReturnIOError : kIOReturnSuccess, done);
    return kIOReturnSuccess;
}

void Tb375fcUfs::stop(IOService *provider)
{
    if (gate) { IOLockLock(gate); online = false; IOLockUnlock(gate); }
    IOBlockStorageDevice::stop(provider);
}

void Tb375fcUfs::free()
{
    if (page) { IOFree(page, 4096 * TB375FC_UFS_MAX_BLOCKS); page = nullptr; }
    if (gate) { IOLockFree(gate); gate = nullptr; }
    IOBlockStorageDevice::free();
}

extern "C" void native_source_storage_start(void)
{
    static bool attempted = false;
    if (attempted) return;
    attempted = true;

    struct tb375fc_ufs_diag d = {};
    int init_rc = tb375fc_ufs_init(&d);
    IOLog("Tb375fcUfs: init rc=%d CAP=0x%08x VER=0x%08x HCS0=0x%08x HCE0=0x%08x BA0=0x%08x/%08x DBR0=0x%08x RSR0=0x%08x ao=%08x/%08x pdn=%08x/%08x xo=%08x/%08x/%08x ext=%08x/%08x/%08x\n",
        init_rc, d.cap, d.ver, d.hcs_before, d.hce_before, d.ba_before, d.bau_before,
        d.dbr_before, d.rsr_before, d.ao_cg, d.ao_rst, d.pdn_cg, d.pdn_rst,
        d.xoufs_140_0, d.refclk_144_0, d.opt_160_0,
        d.extreg_2100, d.mphyctrl_2200, d.ipver_2240);
    IOLog("Tb375fcUfs: phy0=%08x/%08x/%08x/%08x lane1=%08x/%08x phy1=%08x/%08x/%08x/%08x pmif=0x%08x rails=(vemc=%d->%d,12=%d,18=%d) ref1=0x%08x\n",
        d.phy_8c_0, d.phy_9c_0, d.phy_ac_0, d.phy_b044_0, d.phy_a19c_0, d.phy_b144_0,
        d.phy_8c_1, d.phy_9c_1, d.phy_ac_1, d.phy_b044_1, d.pmif_init,
        d.vemc_0, d.vemc_1, d.vufs12_0, d.vufs18_0, d.refclk_144_1);
    IOLog("Tb375fcUfs: bringup stg=%u A=(uarg=%u,HCS=0x%08x) smc=(sram=%d,dp=%d,va09=%d,mt=%d/%d,ref=%d/%d,rst=%d/%d) HCE1=0x%08x HCS1=0x%08x dme=(%d,%d,%d) link=(uarg=%u,tries=%u,HCS=0x%08x) RSR1=0x%08x nop=(%d,%u) fdev=(%d,%u) tur=(%d,%u)\n",
        d.stage_used, d.stage_a_uarg2, d.stage_a_hcs,
        d.smc_sram, d.smc_devpwr, d.smc_va09, d.smc_mtcmos0, d.smc_mtcmos1,
        d.smc_refpre, d.smc_refpost, d.smc_rst0, d.smc_rst1,
        d.hce_after, d.hcs_after_hce, d.dme_lpm, d.dme_lcc, d.dme_spc,
        d.link_uarg2, d.link_tries, d.hcs_after_link, d.rsr_after,
        d.nop_rc, d.nop_tries, d.fdevinit_rc, d.fdevinit_polls, d.tur_rc, d.tur_tries);
    if (init_rc != 0) {
        uint32_t cd[6] = {};
        tb375fc_ufs_get_last_cmd_diag(cd);
        IOLog("Tb375fcUfs: init failed rc=%d last_cmd ocs=0x%x resp0=0x%08x scsi=0x%x sk=0x%x asc=0x%x ascq=0x%x\n",
            init_rc, cd[0], cd[1], cd[2], cd[3], cd[4], cd[5]);
        return;
    }

    static uint8_t pre_hs_lba1[4096];
    int pre_hs_rc = tb375fc_ufs_read_block(1u, pre_hs_lba1);
    if (pre_hs_rc == 0) {
        IOLog("Tb375fcUfs: pre-HS LUN2 LBA1 OK sig=%c%c%c%c%c%c%c%c\n",
            (pre_hs_lba1[0] >= 32 && pre_hs_lba1[0] < 127) ? pre_hs_lba1[0] : '.',
            (pre_hs_lba1[1] >= 32 && pre_hs_lba1[1] < 127) ? pre_hs_lba1[1] : '.',
            (pre_hs_lba1[2] >= 32 && pre_hs_lba1[2] < 127) ? pre_hs_lba1[2] : '.',
            (pre_hs_lba1[3] >= 32 && pre_hs_lba1[3] < 127) ? pre_hs_lba1[3] : '.',
            (pre_hs_lba1[4] >= 32 && pre_hs_lba1[4] < 127) ? pre_hs_lba1[4] : '.',
            (pre_hs_lba1[5] >= 32 && pre_hs_lba1[5] < 127) ? pre_hs_lba1[5] : '.',
            (pre_hs_lba1[6] >= 32 && pre_hs_lba1[6] < 127) ? pre_hs_lba1[6] : '.',
            (pre_hs_lba1[7] >= 32 && pre_hs_lba1[7] < 127) ? pre_hs_lba1[7] : '.');
    } else {
        uint32_t cd[6] = {};
        tb375fc_ufs_get_last_cmd_diag(cd);
        IOLog("Tb375fcUfs: pre-HS LUN2 LBA1 failed rc=%d ocs=0x%x resp0=0x%08x scsi=0x%x sk=0x%x asc=0x%x ascq=0x%x\n",
            pre_hs_rc, cd[0], cd[1], cd[2], cd[3], cd[4], cd[5]);
    }

    int32_t link[6] = {};
    int link_rc = tb375fc_ufs_link_hs(link);
    IOLog("Tb375fcUfs: link switch status=%d result=0x%x pwrmode=0x%x gear=%d/%d lanes=%d/%d\n",
        link_rc, link[0], link[1], link[2], link[3], link[4], link[5]);

    if (!ipadosRootInitialize()) return;

    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    IOLog("Tb375fcUfs: load IOStorageFamily status=0x%x\n", status);
    if (status != kOSReturnSuccess) return;

    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    storageParent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!storageParent || storageParent->getClassSize() != 0x90) {
        IOLog("Tb375fcUfs: class size mismatch parent=%u want=0x90\n",
            storageParent ? storageParent->getClassSize() : 0);
        return;
    }

    status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    IOLog("Tb375fcUfs: load APFS status=0x%x\n", status);
    OSReturn tmpfs_status = OSKextLoadKextWithIdentifier("com.apple.filesystems.tmpfs");
    IOLog("Tb375fcUfs: load tmpfs status=0x%x\n", tmpfs_status);

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("Tb375fcUfs: preModLoad failed\n");
        return;
    }
    tb375fc_storage_disk_init();
    tb375fc_storage_ram_init();
    status = OSMetaClass::postModLoad(handle);
    IOLog("Tb375fcUfs: postModLoad status=0x%x\n", status);
    if (status != kOSReturnSuccess) return;

    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    if (matching) matching->release();
    if (!provider) {
        IOLog("Tb375fcUfs: IOPlatformExpertDevice unavailable\n");
        return;
    }

    if (IOService *ramDisk = tb375fc_create_ram_block()) {
        if (!ramDisk->init(nullptr) || !ramDisk->attach(provider) || !ramDisk->start(provider)) {
            IOLog("Tb375fcUfs: NativeRamBlock failed to start\n");
            ramDisk->release();
        } else {
            IOLog("Tb375fcUfs: NativeRamBlock started (PackedRAMDisk Data seed)\n");
        }
    }

    for (unsigned i = 0; i < kIpadosRootCount; ++i) {
        const auto &spec = kIpadosRootSpecs[i];
        Tb375fcUfs *disk = new Tb375fcUfs;
        if (!disk) continue;
        disk->setIpadosWindow(i);
        const bool attached = disk->init(nullptr) && disk->attach(provider);
        if (!attached || !disk->start(provider)) {
            IOLog("IpadosRoot: failed to publish %s\n", spec.label);
            if (attached) disk->detach(provider);
            disk->release();
            continue;
        }
        IOLog("IpadosRoot: published %s LBA %u blocks %u read-only\n",
              spec.label, spec.firstLba, spec.blocks);
    }
    provider->release();
}

extern "C" int tb375fc_ufs_find_apfs_volumes(char (*dev_paths)[64], char (*uuids)[40], unsigned max_vols)
{
    unsigned found = 0;
    unsigned total_media = 0;
    for (unsigned wait = 0; wait < 25; wait++) {
        OSDictionary *matching = IOService::serviceMatching("IOMedia");
        OSIterator *iter = matching ? IOService::getMatchingServices(matching) : nullptr;
        OSSafeReleaseNULL(matching);
        if (!iter) break;
        found = 0;
        total_media = 0;
        while (OSObject *obj = iter->getNextObject()) {
            IOService *media = OSDynamicCast(IOService, obj);
            if (!media) continue;
            total_media++;
            OSString *bsdName = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
            OSString *content = OSDynamicCast(OSString, media->getProperty("Content"));
            OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
            if (bsdName && content && !strcmp(content->getCStringNoCopy(), "41504653-0000-11AA-AA11-00306543ECAC")) {
                if (found < max_vols) {
                    snprintf(dev_paths[found], 64, "/dev/%s", bsdName->getCStringNoCopy());
                    strlcpy(uuids[found], uuid ? uuid->getCStringNoCopy() : "", 40);
                    found++;
                }
            }
        }
        iter->release();
        if (found > 0) {
            break;
        }
        IOSleep(100);
    }

    OSDictionary *matching = IOService::serviceMatching("IOMedia");
    OSIterator *iter = matching ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (iter) {
        unsigned idx = 0;
        while (OSObject *obj = iter->getNextObject()) {
            IOService *media = OSDynamicCast(IOService, obj);
            if (!media) continue;
            OSString *bsdName = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
            OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
            OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
            OSNumber *sz = OSDynamicCast(OSNumber, media->getProperty("Size"));
            OSString *content = OSDynamicCast(OSString, media->getProperty("Content"));
            OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
            OSBoolean *whole = OSDynamicCast(OSBoolean, media->getProperty("Whole"));
            const char *cstr = content ? content->getCStringNoCopy() : "-";
            bool is_whole = (whole && whole->isTrue());
            bool is_apfs = (cstr[0] && (!strncmp(cstr, "41504653", 8) || !strncmp(cstr, "EF57347C", 8) || !strncmp(cstr, "7C3457EF", 8)));
            if (is_whole || is_apfs || idx < 10 || (total_media > 6 && idx >= total_media - 6)) {
                IOLog("Tb375fcUfs: IOMedia[%u] class=%s bsd=%s (%u:%u) size=%llu whole=%d content=%s uuid=%s\n",
                    idx,
                    media->getMetaClass()->getClassName(),
                    bsdName ? bsdName->getCStringNoCopy() : "-",
                    mjr ? mjr->unsigned32BitValue() : 0,
                    mnr ? mnr->unsigned32BitValue() : 0,
                    sz ? sz->unsigned64BitValue() : 0ULL,
                    is_whole ? 1 : 0,
                    cstr,
                    uuid ? uuid->getCStringNoCopy() : "-");
            }
            idx++;
        }
        IOLog("Tb375fcUfs: total IOMedia=%u apfs_vols=%u\n", idx, found);
        iter->release();
    }
    return (int)found;
}
