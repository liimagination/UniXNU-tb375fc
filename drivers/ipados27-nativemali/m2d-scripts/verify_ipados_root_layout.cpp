// Test the unmodified upstream SHNGROOT parser with iPadOS 27's reserved high region projected as a disk.
#include <CommonCrypto/CommonDigest.h>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

using SHA256_CTX = CC_SHA256_CTX;
#define SHA256_Init CC_SHA256_Init
#define SHA256_Update CC_SHA256_Update
#define SHA256_Final CC_SHA256_Final
static constexpr size_t kDataMax = 16 * 1024;
static constexpr size_t kBlock = 4096;
static constexpr int kIOReturnSuccess = 0;
static std::array<uint8_t, kBlock> gpt, partitions, manifest;
static uint64_t first;
struct {
    const char *stage;
    uint64_t first, last;
    uint32_t magic0, magic1, manifest, windows;
} gRootDiagnostic;

static int hostRead4k(uint32_t lun, uint64_t lba, uint32_t count, void *dest)
{
    if (lun || count != 1) return 1;
    const auto *source = lba == 1 ? &gpt : lba == 2 ? &partitions : lba == first ? &manifest : nullptr;
    if (!source) return 1;
    memcpy(dest, source->data(), source->size());
    return kIOReturnSuccess;
}

#include "RootLayout.h"

static void writeLe(std::array<uint8_t, kBlock> &bytes, size_t offset, uint64_t value, size_t count)
{
    for (size_t i = 0; i < count; ++i) bytes[offset + i] = uint8_t(value >> (8 * i));
}

static void projectPartition(uint64_t last)
{
    static const char name[] = "userdata";
    memcpy(gpt.data(), "EFI PART", 8);
    writeLe(gpt, 8, 0x10000, 4);
    writeLe(gpt, 12, 92, 4);
    writeLe(gpt, 24, 1, 8);
    writeLe(gpt, 32, last + 2, 8);
    writeLe(gpt, 40, 3, 8);
    writeLe(gpt, 48, last, 8);
    writeLe(gpt, 72, 2, 8);
    writeLe(gpt, 80, 1, 4);
    writeLe(gpt, 84, 128, 4);
    partitions[0] = 1;
    writeLe(partitions, 32, first, 8);
    writeLe(partitions, 40, last, 8);
    for (size_t i = 0; i < sizeof(name); ++i) partitions[56 + 2 * i] = name[i];
    writeLe(gpt, 88, rootCrc32(partitions.data(), 128), 4);
    writeLe(gpt, 16, rootCrc32(gpt.data(), 92, true), 4);
}

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    first = strtoull(argv[2], nullptr, 10);
    const uint64_t last = strtoull(argv[3], nullptr, 10);
    if (first < 3 || last < first || last > UINT32_MAX - 2) return 2;
    std::ifstream source(argv[1], std::ios::binary);
    if (!source.read(reinterpret_cast<char *>(manifest.data()), manifest.size()) || source.peek() != EOF) return 2;
    projectPartition(last);
    RootLayout parsed{};
    const char *reason = nullptr;
    if (!findRootLayout(&parsed, &reason) || parsed.manifestStatus || parsed.windows != 2 || parsed.objects != 2) {
        fprintf(stderr, "Rejected: %s, manifest status %u windows=%u objects=%u\n",
                reason ? reason : "", parsed.manifestStatus, parsed.windows, parsed.objects);
        return 1;
    }
    const char *roles[] = {"OS", "SystemOS"};
    for (unsigned i = 0; i < 2; ++i) {
        char table[32];
        snprintf(table, sizeof(table), "%s.vroot", roles[i]);
        if (strcmp(parsed.window[i].name, roles[i]) || strcmp(parsed.object[i].name, table) ||
            parsed.object[i].size != parsed.window[i].size / 4096 * 32) return 1;
        printf("%s range LBA %llu, %llu bytes, detached hash table LBA %llu\n", roles[i],
               static_cast<unsigned long long>(first + parsed.window[i].offset / 4096),
               static_cast<unsigned long long>(parsed.window[i].size),
               static_cast<unsigned long long>(first + parsed.object[i].offset / 4096));
    }
    manifest[4064] ^= 1;
    if (!findRootLayout(&parsed, &reason) || parsed.manifestStatus != 3) return 1;
    manifest[4064] ^= 1;
    const auto overlap = le64(manifest.data() + 24 + 32);
    writeLe(manifest, 24 + 128 + 32, overlap, 8);
    CC_SHA256(manifest.data(), 4064, manifest.data() + 4064);
    if (!findRootLayout(&parsed, &reason) || parsed.manifestStatus != 6) return 1;
    puts("PASS: upstream SHNGROOT parser accepted all 4 iPadOS27 entries and refused bad checksum + overlap");
    return 0;
}
