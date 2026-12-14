# iPadOS 27 strict prelink: unresolved reference inventory

Generated from the Mac-native strict prelink diagnostic for iPadOS 27.0.1 / 24A446. This is an inspection aid, not a binding file. No `--allow-missing` output is accepted. Addresses below are normalized back to the pinned original kernelcache link address.

- Kernelcache SHA-256: `38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a`
- Mac-native kernel SHA-256: `f1160af6dd3f65dc649e5451b6dc6fb39fbb6dbff8ea35f91eed8b1c96a2f63f`
- RELEASE-LTO reference SHA-256: `d7e423a82a2584a7a4b764de762bddcbb96ebbed631068835019627b6adb276e`
- Unresolved sites: `30`
- Unique original targets: `23`

| Original target | Section | Function size | Referring components (sites) | Original code/data SHA-256 | String evidence |
|---|---|---:|---|---|---|
| `0xfffffe00070446a8` | `__TEXT,__const` | `0x8` | `com.apple.driver.AppleARMWatchdogTimer` (1) | `af5570f5a1810b7af78caf4bc70a660f0df51e42baf91d4de5b2328de0e83dfc` | — |
| `0xfffffe000ad53f60` | `__TEXT_EXEC,__text` | `0x340` | `com.apple.driver.AppleARMWatchdogTimer` (1) | `9e5579a9584f8d1b091ec43f7bb9aa545718071c33b8df4782d4efc7a0a4e092` | `com.apple.private.kernel.cpu-counters-info` |
| `0xfffffe000ad6df18` | `__TEXT_EXEC,__text` | `0x2ec` | `com.apple.driver.ApplePMGR` (1) | `fb1aedc1e1715f9e03a8e5e332402c215e0aecf83d08eb275083433b066c91eb` | `%s: debug exceptions enabled in kernel mode @%s:%d`; `machine_routines_common.c`; `ml_set_interrupts_enabled_with_debug` |
| `0xfffffe000ad6e204` | `__TEXT_EXEC,__text` | `0x35c` | `com.apple.driver.ApplePMGR` (1) | `7bda8e0b4f6cdc0985487571d01f178f6adebbc67f9bb2d24c3d951fa640b660` | `%s() called with THREAD_NULL @%s:%d`; `%s: debug exceptions enabled in kernel mode @%s:%d`; `machine_routines_common.c` |
| `0xfffffe000ad94128` | `__TEXT_EXEC,__text` | `0x10` | `com.apple.driver.AppleM2ScalerCSCDriver` (1), `com.apple.filesystems.apfs` (1), `com.apple.iokit.IOAVFamily` (1), `com.apple.iokit.IOHDCPFamily` (1), `com.apple.security.sandbox` (1) | `486f0d0485670e933a6986389c215972ab15ae46a265bfa627f24f6f43ee3ab1` | — |
| `0xfffffe000ad94e9c` | `__TEXT_EXEC,__text` | `0x54` | `com.apple.iokit.IOGPUFamily` (1) | `15e9c81465efac6623f23e50ec9ccfe028aa75f4b8d009b2ad9962c2639727a8` | — |
| `0xfffffe000ae14d08` | `__TEXT_EXEC,__text` | `0x20` | `com.apple.iokit.IOGPUFamily` (1) | `5fb51dd740f43c93bdf2a80fe754b033423025c869862799b89c4b5b92f72325` | — |
| `0xfffffe000aebcc3c` | `__TEXT_EXEC,__text` | `0x160` | `com.apple.driver.AppleARMPlatform` (1) | `814c52a693f36b4ba9338e02c33484aabf1ebf2db1cfb91192330fc6430f8ce1` | — |
| `0xfffffe000aebdee4` | `__TEXT_EXEC,__text` | `0x10` | `com.apple.driver.AppleARMPlatform` (1), `com.apple.driver.AppleARMWatchdogTimer` (1) | `7a19bae6d03d743d2533c0a4a80daae82d83cc1f203fead056edf43aaab50ae4` | — |
| `0xfffffe000aebdef4` | `__TEXT_EXEC,__text` | `0x10` | `com.apple.driver.AppleARMPlatform` (1) | `560bda14a018312ca80f25649beeb2eefdb1d5017a37a5f8120001e903845c24` | — |
| `0xfffffe000b2a1694` | `__TEXT_EXEC,__text` | `0x78` | `com.apple.security.Image4` (1) | `69c79bbdc700d2f455f9d929843b25f8c0833633985a4f2d6ec2bccea2a5125c` | — |
| `0xfffffe000b2a170c` | `__TEXT_EXEC,__text` | `0x6c` | `com.apple.security.Image4` (1) | `72abaa8d166a02ed91abdb764de5358615cc43a6144af1530a34805e4b37726b` | — |
| `0xfffffe000b2a1778` | `__TEXT_EXEC,__text` | `0x20` | `com.apple.security.Image4` (1) | `13bd742d02bb1495cfee51cb979a14cc8344c577a22a3bc2ab1a70cf7242a03a` | — |
| `0xfffffe000b2a1798` | `__TEXT_EXEC,__text` | `0x18` | `com.apple.security.Image4` (1) | `65e3aad993658c7e93ff1fd83b806f92ee085967b4d56758e274b0332cb05499` | — |
| `0xfffffe000b417540` | `__TEXT_EXEC,__text` | `0x9c` | `com.apple.iokit.IOHIDFamily` (1) | `c8922e3272ccfd4baeb44438a2656fd6302c0a13f10d335aea9a1dfff6f9d860` | — |
| `0xfffffe000b430ab8` | `__TEXT_EXEC,__text` | `0x11c` | `com.apple.iokit.IOHIDFamily` (1), `com.apple.iokit.IOStorageFamily` (1) | `9f6253b1b5e80456121d9b3b8b17a6e1d688fb9168f4534f2385de9ce3ff26eb` | — |
| `0xfffffe000b430bd4` | `__TEXT_EXEC,__text` | `0x11c` | `com.apple.iokit.IOHIDFamily` (1), `com.apple.iokit.IOStorageFamily` (1) | `59c06597b20d5b3fdc135bfcd9ef07ad1d190a3fdecf763d15908a108aab69c3` | — |
| `0xfffffe000b433e68` | `__TEXT_EXEC,__text` | `0x1e0` | `com.apple.driver.AppleARMPlatform` (1) | `91b4b349d67b60fd5ef3dfa03764dbfe66a8e4dd6b4f7e293b39589dca72bf9c` | — |
| `0xfffffe000b4b6724` | `__TEXT_EXEC,__text` | `0x134` | `com.apple.iokit.IOSurface` (1) | `c378259811821b6a5a228380edfe89cab21a3f9a336cd1a4d34a3409a129d92a` | — |
| `0xfffffe000b4ca1d0` | `__TEXT_EXEC,__text` | `0x48` | `com.apple.driver.AppleARMPlatform` (1) | `03a03eca25252f3fcb080642f48a996c379ba573e30af495175395c21d7dcd3f` | — |
| `0xfffffe000b4ca260` | `__TEXT_EXEC,__text` | `0x88` | `com.apple.driver.AppleARMPlatform` (1) | `e7be7e9dcd4d91a03f8b936a712c0714928f89905fd418777134b443f7553c75` | — |
| `0xfffffe000b4ca2e8` | `__TEXT_EXEC,__text` | `0x88` | `com.apple.driver.AppleARMPlatform` (1) | `cf463d473fff64381f185a8f7df7a2cf2953d88c0aa6ab545427407b0cd4a113` | — |
| `0xfffffe000b8b3ce8` | `__DATA,__common` | `0x8` | `com.apple.iokit.IOHIDFamily` (1) | `unbacked` | — |

## Current disposition

The native matcher did not produce an unambiguous pair for these targets. No reviewed anchors were added from address proximity alone. The next review pass must identify the exact original function/data object, its source or runtime role, and a unique native symbol or reviewed data object before adding any binding.

The Mac-side source cross-check has already separated two cases that need different treatment:

- `0xfffffe000ad53f60` in the WatchdogTimer dependency is executable code whose body references `com.apple.private.kernel.cpu-counters-info`. That string is absent from the pinned public XNU source, so this target may depend on an Apple-private kernel path.
- `0xfffffe000ad6df18` and `0xfffffe000ad6e204` reference source strings for `ml_set_interrupts_enabled_with_debug` and `thread_wakeup_thread`, but each original range also contains other operations. The string references alone do not identify either function as the replacement.

These observations narrow the search; neither is a binding justification.
