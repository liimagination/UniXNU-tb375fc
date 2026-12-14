/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <IOKit/IOLocks.h>
#include <mach/mach_vm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map.h>
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#include "VerifiedTableCache.h"

struct IpadosRootSpec {
    const char *label;
    const char *uuidString;
    uint32_t firstLba;
    uint32_t blocks;
    uint32_t tableLba;
    uint64_t tableBytes;
    uint8_t volumeUuid[16];
    uint8_t imageDigest[32];
};

// Generated from the parser-validated layout and the signed policy bundle.
#include "ipados-root-layout.generated.h"

extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
bool native_source_root_policies_load(void);
volatile uint32_t native_ufs_integrity_failures = 0;
}

struct IpadosRootWindow {
    struct vr_view view;
    VrootTable table;
    vm_offset_t pageHashes;
    vm_offset_t pageIndex;
    uint8_t envelopeDigest[48];
};

static IpadosRootWindow ipadosRoots[kIpadosRootCount];
static VrootTableCache ipadosRootCache;
static IOLock *ipadosCacheLock;
static constexpr uint32_t kIpadosCachePages = 2048;
static constexpr size_t kIpadosReadBytes = TB375FC_UFS_MAX_BLOCKS * VR_BLOCK_BYTES;

static int ipadosTransportRead(uint32_t lba, uint32_t count, void *data)
{
    for (unsigned retry = 0; ; ++retry) {
        const int result = tb375fc_ufs_read_blocks(lba, count, data);
        if (result != -(int)TB375FC_UFS_BUSY || retry >= 1000) return result;
        IOSleep(1);
    }
}

struct IpadosRootCacheOps {
    void lock() { IOLockLock(ipadosCacheLock); }
    void unlock() { IOLockUnlock(ipadosCacheLock); }
    void sleep(void *event) { IOLockSleep(ipadosCacheLock, event, THREAD_UNINT); }
    void wakeup(void *event) { IOLockWakeup(ipadosCacheLock, event, false); }
    bool readPage(const VrootTable &table, uint64_t page, void *target)
    {
        return ipadosTransportRead(static_cast<uint32_t>(table.firstLba + page), 1, target) == 0;
    }
    bool sha256(const void *data, size_t length, uint8_t digest[32])
    {
        return vr_xnu_crypto.sha256(data, length, digest) != 0;
    }
};

static bool ipadosRootAllocate(vm_offset_t *address, size_t bytes)
{
    return kmem_alloc(kernel_map, address, round_page(bytes),
        static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA | KMA_ZERO),
        VM_KERN_MEMORY_SECURITY) == KERN_SUCCESS;
}

static void ipadosRootFree(vm_offset_t address, size_t bytes)
{
    if (address) kmem_free(kernel_map, address, round_page(bytes));
}

static bool ipadosRootInitializeWindow(unsigned i, uint8_t *scratch)
{
    const auto &spec = kIpadosRootSpecs[i];
    auto &root = ipadosRoots[i];
    constexpr size_t signedBytes = VR_HEADER_BYTES + VR_SIGNATURE_BYTES;
    const uint8_t *header = nullptr;
    for (uint64_t policy = 0; policy < verified_root_policy_count; ++policy) {
        const auto &candidate = verified_root_policies[policy];
        struct vr_view view = {};
        if (candidate.manifestBytes != signedBytes ||
            vr_open_header(candidate.manifest, candidate.manifestBytes, verified_root_key, 1, &vr_xnu_crypto, &view) != VR_OK ||
            !vrootSame(view.volume_uuid, spec.volumeUuid, sizeof(spec.volumeUuid))) continue;
        if (header || view.image_bytes != uint64_t(spec.blocks) * VR_BLOCK_BYTES ||
            view.block_count * 32 != spec.tableBytes ||
            !vrootSame(view.image_sha256, spec.imageDigest, sizeof(spec.imageDigest))) return false;
        header = candidate.manifest;
        root.view = view;
    }
    if (!header) return false;

    const uint64_t pages = (spec.tableBytes + VR_BLOCK_BYTES - 1) / VR_BLOCK_BYTES;
    root.table.pages = pages;
    if (!ipadosRootAllocate(&root.pageHashes, pages * 32) ||
        !ipadosRootAllocate(&root.pageIndex, pages * sizeof(uint32_t))) return false;

    auto *pageHashes = reinterpret_cast<uint8_t *>(root.pageHashes);
    SHA256_CTX tableHash;
    SHA384_CTX envelopeHash;
    SHA256_Init(&tableHash);
    SHA384_Init(&envelopeHash);
    SHA384_Update(&envelopeHash, header, signedBytes);
    for (uint64_t page = 0, done = 0; done < spec.tableBytes;) {
        const size_t left = spec.tableBytes - done;
        const uint32_t count = left >= kIpadosReadBytes ? TB375FC_UFS_MAX_BLOCKS :
            static_cast<uint32_t>((left + VR_BLOCK_BYTES - 1) / VR_BLOCK_BYTES);
        if (ipadosTransportRead(spec.tableLba + static_cast<uint32_t>(page), count, scratch)) return false;
        const size_t size = left < count * VR_BLOCK_BYTES ? left : count * VR_BLOCK_BYTES;
        SHA256_Update(&tableHash, scratch, size);
        SHA384_Update(&envelopeHash, scratch, size);
        for (size_t offset = 0; offset < size; offset += VR_BLOCK_BYTES, ++page) {
            const size_t chunk = size - offset < VR_BLOCK_BYTES ? size - offset : VR_BLOCK_BYTES;
            if (!vr_xnu_crypto.sha256(scratch + offset, chunk, pageHashes + page * 32)) return false;
        }
        done += size;
    }
    uint8_t digest[32];
    SHA256_Final(digest, &tableHash);
    if (!vrootSame(digest, header + 88, sizeof(digest)) ||
        mach_vm_protect(kernel_map, root.pageHashes, round_page(pages * 32),
            TRUE, VM_PROT_READ) != KERN_SUCCESS) return false;
    SHA384_Final(root.envelopeDigest, &envelopeHash);
    root.table = { pageHashes, reinterpret_cast<uint32_t *>(root.pageIndex), spec.tableBytes, pages, spec.tableLba };
    return true;
}

static void ipadosRootDiscard(vm_offset_t scratch, vm_offset_t cache, vm_offset_t entries)
{
    ipadosRootFree(scratch, kIpadosReadBytes);
    ipadosRootFree(cache, kIpadosCachePages * VR_BLOCK_BYTES);
    ipadosRootFree(entries, kIpadosCachePages * sizeof(VrootCacheEntry));
    if (ipadosCacheLock) IOLockFree(ipadosCacheLock);
    ipadosCacheLock = nullptr;
    for (auto &root : ipadosRoots) {
        ipadosRootFree(root.pageHashes, root.table.pages * 32);
        ipadosRootFree(root.pageIndex, root.table.pages * sizeof(uint32_t));
        root = {};
    }
}

static bool ipadosRootInitialize()
{
    if (ipadosRootCache.count) return true;
    if (!native_source_root_policies_load() || verified_root_policy_count != kIpadosRootCount) {
        IOLog("IpadosRoot: cannot authenticate the root-policy bundle (count=%llu want=%u)\n",
              verified_root_policy_count, kIpadosRootCount);
        return false;
    }
    uint8_t digest[32];
    vm_offset_t scratchAddress = 0, cache = 0, entries = 0;
    if (!ipadosRootAllocate(&scratchAddress, kIpadosReadBytes)) return false;
    auto *scratch = reinterpret_cast<uint8_t *>(scratchAddress);
    bool ready = ipadosTransportRead(kIpadosManifestLba, 1, scratch) == 0 &&
        vr_xnu_crypto.sha256(scratch, VR_BLOCK_BYTES, digest) &&
        vrootSame(digest, kIpadosManifestDigest, sizeof(digest));
    if (!ready) IOLog("IpadosRoot: SHNGROOT v2 manifest mismatch at LBA %u\n", kIpadosManifestLba);
    for (unsigned i = 0; ready && i < kIpadosRootCount; ++i) {
        ready = ipadosRootInitializeWindow(i, scratch);
        IOLog("IpadosRoot: %s policy and table %s\n", kIpadosRootSpecs[i].label,
            ready ? "verified" : "rejected");
    }
    if (ready) {
        ipadosCacheLock = IOLockAlloc();
        ready = ipadosCacheLock &&
            ipadosRootAllocate(&cache, kIpadosCachePages * VR_BLOCK_BYTES) &&
            ipadosRootAllocate(&entries, kIpadosCachePages * sizeof(VrootCacheEntry));
    }
    if (!ready) {
        ipadosRootDiscard(scratchAddress, cache, entries);
        return false;
    }
    ipadosRootFree(scratchAddress, kIpadosReadBytes);
    ipadosRootCache.pages = reinterpret_cast<uint8_t *>(cache);
    ipadosRootCache.entries = reinterpret_cast<VrootCacheEntry *>(entries);
    ipadosRootCache.count = kIpadosCachePages;
    return true;
}

static int ipadosRootRead(unsigned role, uint32_t block, uint32_t count, uint8_t *bytes)
{
    const auto &spec = kIpadosRootSpecs[role];
    const auto &root = ipadosRoots[role];
    const int readError = ipadosTransportRead(spec.firstLba + block, count, bytes);
    if (readError) return readError;
    IpadosRootCacheOps ops;
    for (uint32_t i = 0; i < count; ++i) {
        const int status = vrootVerifyBlock(ipadosRootCache, ops, root.table, root.view,
            uint64_t(block) + i, bytes + i * VR_BLOCK_BYTES, VR_BLOCK_BYTES, &vr_xnu_crypto);
        if (status != VR_OK) {
            const uint32_t failures = __atomic_add_fetch(&native_ufs_integrity_failures, 1u, __ATOMIC_RELEASE);
            if (failures <= 16)
                IOLog("IpadosRoot: %s block %u rejected status=%d\n", spec.label, block + i, status);
            return -1;
        }
    }
    return 0;
}
