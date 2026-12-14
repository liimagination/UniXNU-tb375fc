#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "verified_root.h"

static int host_sha256(const void *data, size_t len, uint8_t out[32]) {
    CC_SHA256(data, (CC_LONG)len, out);
    return 1;
}

static int host_rsa3072_sha256(const uint8_t key[VR_KEY_BYTES],
                               const uint8_t digest[32],
                               const uint8_t sig[VR_SIGNATURE_BYTES]) {
    /* Encode VROOTKEY (384-byte MSB-set modulus + 3-byte 0x010001 exponent) as DER PKCS#1 RSAPublicKey. */
    uint8_t der[4 + 5 + 384 + 5];
    size_t pos = 0;
    der[pos++] = 0x30; der[pos++] = 0x82; der[pos++] = 0x01; der[pos++] = 0x8a;
    der[pos++] = 0x02; der[pos++] = 0x82; der[pos++] = 0x01; der[pos++] = 0x81; der[pos++] = 0x00;
    memcpy(der + pos, key + 8, 384); pos += 384;
    der[pos++] = 0x02; der[pos++] = 0x03;
    memcpy(der + pos, key + 392, 3); pos += 3;

    CFDataRef keyData = CFDataCreate(kCFAllocatorDefault, der, (CFIndex)pos);
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kSecAttrKeyType, kSecAttrKeyTypeRSA);
    CFDictionarySetValue(attrs, kSecAttrKeyClass, kSecAttrKeyClassPublic);
    int bits = 3072;
    CFNumberRef bitsNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
    CFDictionarySetValue(attrs, kSecAttrKeySizeInBits, bitsNum);
    CFErrorRef err = NULL;
    SecKeyRef pubKey = SecKeyCreateWithData(keyData, attrs, &err);
    CFRelease(bitsNum);
    CFRelease(attrs);
    CFRelease(keyData);
    if (!pubKey) {
        if (err) CFRelease(err);
        return 0;
    }
    CFDataRef digData = CFDataCreate(kCFAllocatorDefault, digest, 32);
    CFDataRef sigData = CFDataCreate(kCFAllocatorDefault, sig, VR_SIGNATURE_BYTES);
    Boolean ok = SecKeyVerifySignature(pubKey, kSecKeyAlgorithmRSASignatureDigestPKCS1v15SHA256,
                                       digData, sigData, &err);
    if (err) CFRelease(err);
    CFRelease(sigData);
    CFRelease(digData);
    CFRelease(pubKey);
    return ok ? 1 : 0;
}

static uint8_t *read_all(const char *path, size_t *sz) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *sz = (size_t)n;
    return buf;
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    size_t hdr_sz = 0, key_sz = 0, tab_sz = 0;
    uint8_t *hdr = read_all(argv[1], &hdr_sz);
    uint8_t *key = read_all(argv[2], &key_sz);
    uint8_t *tab = read_all(argv[3], &tab_sz);
    if (!hdr || !key || !tab || hdr_sz != VR_HEADER_BYTES + VR_SIGNATURE_BYTES || key_sz != 395) return 3;

    struct vr_crypto crypto = { host_sha256, host_rsa3072_sha256 };
    struct vr_view view;
    int rc = vr_open_header(hdr, hdr_sz, key, 1, &crypto, &view);
    if (rc != VR_OK) { fprintf(stderr, "vr_open_header failed rc=%d\n", rc); return 4; }
    if (view.block_count * 32ULL != tab_sz) { fprintf(stderr, "table size mismatch\n"); return 5; }
    uint8_t tdig[32];
    host_sha256(tab, tab_sz, tdig);
    if (memcmp(tdig, hdr + 88, 32) != 0) { fprintf(stderr, "table digest mismatch\n"); return 6; }

    view.hashes = tab;
    FILE *img = fopen(argv[4], "rb");
    if (!img) return 7;
    uint8_t blk[VR_BLOCK_BYTES];
    for (uint64_t b = 0; b < view.block_count; ++b) {
        size_t need = (view.image_bytes - b * VR_BLOCK_BYTES < VR_BLOCK_BYTES)
                      ? (size_t)(view.image_bytes - b * VR_BLOCK_BYTES) : VR_BLOCK_BYTES;
        if (fread(blk, 1, need, img) != need) { fprintf(stderr, "short img read at %llu\n", b); return 8; }
        int vrc = vr_verify_block(&view, b, blk, need, &crypto);
        if (vrc != VR_OK) { fprintf(stderr, "block %llu failed vrc=%d\n", b, vrc); return 9; }
    }
    fclose(img);
    printf("PASS C vr_open_header + verified %llu blocks\n", (unsigned long long)view.block_count);
    return 0;
}
