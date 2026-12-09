//! XNU / iPadOS 27 Mali-G615 (`Tb375fcMali`) backend implementing Contract 1 (`GpuBackendPrimitives`).
//!
//! Coherency Contract (explicit, zero guessing):
//! - Owned BOs: mapped coherent on Mali-G615 ACE-Lite (`selected_coherency != 0`) -> `OwnedCoherent`,
//!   or explicit ARM64 cache maintenance if non-coherent.
//! - Imported `IOSurface` / host-pinned BOs (`MALI_SEL_BO_IMPORT_HOST`): explicit ARM64 `dc cvac`
//!   (clean) before GPU reads and `dc civac` (clean+invalidate) after GPU writes, plus hardware L2
//!   flush in `Tb375fcMali` `MALI_SEL_GROUP_SUBMIT` and CSF end-of-batch `FLUSH_CACHE2`.

pub mod abi;
pub mod transport;

use core::sync::atomic::{fence, Ordering};
use std::collections::{BTreeMap, VecDeque};

use metal_plan::{FxHashMap, GpuBackendPrimitives, ResourceAllocRequest};
use native_metal_schema::{
    is_supported_mali_chip, visibility_flags, BackendKind, CoherencyMode, NmFenceToken,
    NmGpuAddress, NmResourceDescriptor, NmResourceToken, NmVisibilityContract,
    MALI_G615_PAGE_BYTES,
};

use crate::abi::{
    as_bytes, as_bytes_mut, group_state, selector, vm_bind_op, vm_map_flags, Tb375fcMaliBoCreateIn,
    Tb375fcMaliBoCreateOut, Tb375fcMaliBoImportHostIn, Tb375fcMaliDebugLogIn, Tb375fcMaliDevInfo,
    Tb375fcMaliFenceWaitIn, Tb375fcMaliFenceWaitOut, Tb375fcMaliGroupCreateIn,
    Tb375fcMaliGroupCreateOut, Tb375fcMaliGroupStateOut, Tb375fcMaliGroupSubmitIn,
    Tb375fcMaliGroupSubmitOut, Tb375fcMaliHandleIn, Tb375fcMaliQueueCreateDesc,
    Tb375fcMaliQueueSubmitDesc, Tb375fcMaliTilerHeapCreateIn, Tb375fcMaliTilerHeapCreateOut,
    Tb375fcMaliVmBindIn, Tb375fcMaliVmCreateIn, Tb375fcMaliVmCreateOut, MALI_MAX_QUEUES_PER_GROUP,
    TB375FC_MALI_ABI_VERSION,
};
use crate::transport::XnuMaliTransport;

/// Default persistent CSF + descriptor ring slab size (8 MiB per device -> zero per-submit syscalls).
const CSF_SLAB_RING_BYTES: usize = 8 * 1024 * 1024;
/// Default persistent Valhall static BO size (2 MiB EXEC+RW: tiler heap desc, geom buf, sample pos,
/// dummy sampler, built-in blit shaders, on-demand blend shaders, on-demand pre-frame load shaders).
const STATIC_BO_BYTES: u64 = 2 * 1024 * 1024;
/// Dedicated single-4GiB EXEC VA zone size (256 MiB) shared by `static_bo` and all user
/// `ShaderBinary` BOs so Valhall `(blend_shader_va >> 32) == (fs_va >> 32)` holds forever!
const EXEC_VA_ZONE_BYTES: u64 = 256 * 1024 * 1024;
/// Default persistent Valhall TLS spill scratch BO size (1 MiB per device).
const TLS_SCRATCH_BO_BYTES: u64 = 1024 * 1024;
/// Default Valhall tiler heap parameters (4 × 2 MiB initial, up to 32 chunks = 64 MiB).
const TILER_INITIAL_CHUNKS: u32 = 4;
const TILER_CHUNK_SIZE: u32 = 2 * 1024 * 1024;
const TILER_MAX_CHUNKS: u32 = 32;
const TILER_TARGET_IN_FLIGHT: u32 = 1;
/// Unified CSF queue ringbuffer size (256 KiB, matches WindowServer burst headroom).
const QUEUE_RINGBUF_BYTES: u32 = 256 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum XnuMaliError {
    InvalidArgument(&'static str),
    AbiMismatch(&'static str),
    UnsupportedChip(u32),
    UnsupportedSelector(u32),
    ServiceNotFound,
    InvalidBoHandle,
    VaSpaceExhausted,
    SlabExhausted,
    IoKitError { selector: u32, status: i32 },
    GpuFault { state: u32, fatal_queues: u32 },
    EmptySubmission,
}

#[derive(Debug)]
struct MaliBo {
    token: NmResourceToken,
    handle: u32,
    iova: u64,
    size_bytes: u64,
    cpu_ptr: Option<*mut u8>,
    is_imported: bool,
    owned_anon_mmap: bool,
    is_exec_zone: bool,
    descriptor: NmResourceDescriptor,
}

// SAFETY: Exclusively owned behind `&mut self` (and device `Mutex`).
unsafe impl Send for MaliBo {}

/// Coalescing free-list IOVA allocator for the device's Mali VM address space.
#[derive(Debug, Clone)]
struct IovaAllocator {
    free_ranges: BTreeMap<u64, u64>,
}

impl IovaAllocator {
    fn new(va_start: u64, va_size: u64) -> Result<Self, XnuMaliError> {
        if va_size == 0 || va_start.checked_add(va_size).is_none() {
            return Err(XnuMaliError::VaSpaceExhausted);
        }
        let mut free_ranges = BTreeMap::new();
        free_ranges.insert(va_start, va_size);
        Ok(Self { free_ranges })
    }

    fn alloc(&mut self, size: u64, align: u64) -> Result<u64, XnuMaliError> {
        let page = u64::from(MALI_G615_PAGE_BYTES);
        let a = align.max(page);
        if size == 0 || !a.is_power_of_two() {
            return Err(XnuMaliError::InvalidArgument("invalid IOVA alloc size/align"));
        }
        let aligned_size = size
            .checked_add(page - 1)
            .map(|v| (v / page) * page)
            .ok_or(XnuMaliError::VaSpaceExhausted)?;

        let mut chosen: Option<(u64, u64, u64)> = None;
        for (&start, &len) in &self.free_ranges {
            let end = start.saturating_add(len);
            let Some(aligned_start) = start.checked_add(a - 1).map(|v| v & !(a - 1)) else {
                continue;
            };
            let Some(alloc_end) = aligned_start.checked_add(aligned_size) else {
                continue;
            };
            if alloc_end <= end {
                chosen = Some((start, len, aligned_start));
                break;
            }
        }
        let (orig_start, orig_len, aligned_start) =
            chosen.ok_or(XnuMaliError::VaSpaceExhausted)?;
        self.free_ranges.remove(&orig_start);
        if aligned_start > orig_start {
            self.free_ranges
                .insert(orig_start, aligned_start - orig_start);
        }
        let alloc_end = aligned_start + aligned_size;
        let orig_end = orig_start + orig_len;
        if alloc_end < orig_end {
            self.free_ranges.insert(alloc_end, orig_end - alloc_end);
        }
        Ok(aligned_start)
    }

    fn free(&mut self, addr: u64, size: u64) {
        if size == 0 {
            return;
        }
        let mut new_start = addr;
        let mut new_end = addr.saturating_add(size);

        if let Some((&prev_start, &prev_len)) = self.free_ranges.range(..=new_start).next_back() {
            let prev_end = prev_start.saturating_add(prev_len);
            if prev_end >= new_start {
                self.free_ranges.remove(&prev_start);
                new_start = prev_start.min(new_start);
                new_end = prev_end.max(new_end);
            }
        }

        loop {
            let next = self
                .free_ranges
                .range(new_start..=new_end)
                .next()
                .map(|(&s, &l)| (s, l));
            let Some((next_start, next_len)) = next else {
                break;
            };
            self.free_ranges.remove(&next_start);
            new_end = new_end.max(next_start.saturating_add(next_len));
        }

        self.free_ranges.insert(new_start, new_end - new_start);
    }

    pub fn free_bytes(&self) -> u64 {
        self.free_ranges.values().copied().sum()
    }
}

/// BO detached from `XnuMaliBackend::bos` so `VM_BIND(UNMAP)` + `BO_DESTROY` can run outside
/// `DeviceInner` mutex on live XNU IOKit connections.
pub struct DetachedMaliBo {
    pub handle: u32,
    pub iova: u64,
    pub size_bytes: u64,
    pub cpu_ptr: Option<*mut u8>,
    pub is_imported: bool,
    pub owned_anon_mmap: bool,
    pub is_exec_zone: bool,
}

#[cfg(unix)]
unsafe extern "C" {
    fn mmap(
        addr: *mut core::ffi::c_void,
        len: usize,
        prot: i32,
        flags: i32,
        fd: i32,
        offset: i64,
    ) -> *mut core::ffi::c_void;
    fn munmap(addr: *mut core::ffi::c_void, len: usize) -> i32;
}

/// Allocate page-aligned zeroed anonymous Normal-WB memory for BO_CREATE `kIOReturnNoMemory` fallback.
pub(crate) fn alloc_anon_mmap(len: usize) -> Option<*mut u8> {
    if len == 0 {
        return None;
    }
    #[cfg(unix)]
    {
        const PROT_READ: i32 = 0x1;
        const PROT_WRITE: i32 = 0x2;
        const MAP_PRIVATE: i32 = 0x0002;
        #[cfg(any(target_os = "macos", target_os = "ios"))]
        const MAP_ANON: i32 = 0x1000;
        #[cfg(not(any(target_os = "macos", target_os = "ios")))]
        const MAP_ANON: i32 = 0x0020;
        let ptr = unsafe {
            mmap(
                core::ptr::null_mut(),
                len,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANON,
                -1,
                0,
            )
        };
        if ptr.is_null() || (ptr as usize) == usize::MAX {
            None
        } else {
            Some(ptr as *mut u8)
        }
    }
    #[cfg(not(unix))]
    {
        let _ = len;
        None
    }
}

/// Release anonymous Normal-WB memory strictly AFTER kernel `BO_DESTROY` unwired the pages.
pub(crate) fn free_anon_mmap(ptr: *mut u8, len: usize) {
    if ptr.is_null() || len == 0 {
        return;
    }
    #[cfg(unix)]
    unsafe {
        let _ = munmap(ptr as *mut core::ffi::c_void, len);
    }
    #[cfg(not(unix))]
    let _ = (ptr, len);
}

unsafe impl Send for DetachedMaliBo {}

/// Single-thread ARM64 data cache clean (`dc cvac`), 4x unrolled.
#[cfg(target_arch = "aarch64")]
#[inline]
unsafe fn arm64_clean_dcache_chunk(start: usize, end: usize) {
    const LINE: usize = 64;
    const STRIDE4: usize = LINE * 4;
    let mut cur = start;
    while cur.saturating_add(STRIDE4) <= end {
        unsafe {
            core::arch::asm!(
                "dc cvac, {0}",
                "dc cvac, {1}",
                "dc cvac, {2}",
                "dc cvac, {3}",
                in(reg) cur,
                in(reg) cur + LINE,
                in(reg) cur + LINE * 2,
                in(reg) cur + LINE * 3,
                options(nostack, preserves_flags),
            );
        }
        cur += STRIDE4;
    }
    while cur < end {
        unsafe {
            core::arch::asm!("dc cvac, {0}", in(reg) cur, options(nostack, preserves_flags));
        }
        cur = cur.saturating_add(LINE);
    }
    unsafe {
        core::arch::asm!("dsb sy", options(nostack, preserves_flags));
    }
}

/// Single-thread ARM64 data cache clean+invalidate (`dc civac`), 4x unrolled.
#[cfg(target_arch = "aarch64")]
#[inline]
unsafe fn arm64_clean_invalidate_dcache_chunk(start: usize, end: usize) {
    const LINE: usize = 64;
    const STRIDE4: usize = LINE * 4;
    let mut cur = start;
    while cur.saturating_add(STRIDE4) <= end {
        unsafe {
            core::arch::asm!(
                "dc civac, {0}",
                "dc civac, {1}",
                "dc civac, {2}",
                "dc civac, {3}",
                in(reg) cur,
                in(reg) cur + LINE,
                in(reg) cur + LINE * 2,
                in(reg) cur + LINE * 3,
                options(nostack, preserves_flags),
            );
        }
        cur += STRIDE4;
    }
    while cur < end {
        unsafe {
            core::arch::asm!("dc civac, {0}", in(reg) cur, options(nostack, preserves_flags));
        }
        cur = cur.saturating_add(LINE);
    }
    unsafe {
        core::arch::asm!("dsb sy", options(nostack, preserves_flags));
    }
}

#[cfg(all(target_arch = "aarch64", target_os = "ios", not(test)))]
unsafe extern "C" {
    fn nm_parallel_dcache_range(start: usize, end: usize, invalidate: u32);
}

/// ARM64 data cache clean (CPU writes -> GPU visible), 4-core parallel via arm64e PAC-signed GCD helper for >= 1 MiB.
#[inline]
pub fn arm64_clean_dcache_range(ptr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        if ptr.is_null() || len == 0 {
            return;
        }
        const LINE: usize = 64;
        let start = (ptr as usize) & !(LINE - 1);
        let end = (ptr as usize).saturating_add(len);
        #[cfg(all(target_os = "ios", not(test)))]
        {
            const PARALLEL_THRESHOLD: usize = 1024 * 1024;
            if end.saturating_sub(start) >= PARALLEL_THRESHOLD {
                nm_parallel_dcache_range(start, end, 0);
                return;
            }
        }
        arm64_clean_dcache_chunk(start, end);
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let _ = (ptr, len);
    }
}

/// ARM64 data cache clean+invalidate (GPU writes -> CPU visible), 4-core parallel via arm64e PAC-signed GCD helper for >= 1 MiB.
#[inline]
pub fn arm64_clean_invalidate_dcache_range(ptr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        if ptr.is_null() || len == 0 {
            return;
        }
        const LINE: usize = 64;
        let start = (ptr as usize) & !(LINE - 1);
        let end = (ptr as usize).saturating_add(len);
        #[cfg(all(target_os = "ios", not(test)))]
        {
            const PARALLEL_THRESHOLD: usize = 1024 * 1024;
            if end.saturating_sub(start) >= PARALLEL_THRESHOLD {
                nm_parallel_dcache_range(start, end, 1);
                return;
            }
        }
        arm64_clean_invalidate_dcache_chunk(start, end);
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let _ = (ptr, len);
    }
}

#[inline]
fn arm64_release_store_barrier() {
    fence(Ordering::Release);
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!("dsb ishst", options(nostack, preserves_flags));
    }
}

/// Slice reserved from `CsfSlabRing` for one command buffer's descriptors + CSF stream.
#[derive(Debug, Clone, Copy)]
pub struct CsfSlabSlice {
    pub cpu_ptr: *mut u8,
    pub gpu_va: u64,
    pub capacity_bytes: usize,
    pub ring_offset: usize,
}

unsafe impl Send for CsfSlabSlice {}

#[derive(Debug, Clone, Copy)]
struct SlabFlightSpan {
    fence_seq: u64,
    start: usize,
    end: usize,
}

/// Fence-gated ring-buffer BO holding CSF command streams & per-batch Valhall descriptors.
struct CsfSlabRing {
    bo_handle: u32,
    iova: u64,
    size_bytes: usize,
    cpu_ptr: *mut u8,
    in_flight: VecDeque<SlabFlightSpan>,
}

unsafe impl Send for CsfSlabRing {}

impl CsfSlabRing {
    fn retire_up_to(&mut self, completed_seq: u64) {
        while let Some(front) = self.in_flight.front() {
            if front.fence_seq <= completed_seq {
                self.in_flight.pop_front();
            } else {
                break;
            }
        }
    }

    /// Reserve a contiguous `min_bytes`..`max_bytes` window aligned to 64 bytes without overlapping
    /// any still-in-flight GPU spans.
    fn reserve_window(&mut self, min_bytes: usize, max_bytes: usize) -> Option<CsfSlabSlice> {
        let min_aligned = (min_bytes + 63) & !63;
        let max_aligned = (max_bytes + 63) & !63;
        if min_aligned == 0 || min_aligned > self.size_bytes {
            return None;
        }

        let (start, avail) = match (self.in_flight.front(), self.in_flight.back()) {
            (None, _) | (_, None) => (0, self.size_bytes),
            (Some(front), Some(back)) => {
                let h = front.start;
                let t = (back.end + 63) & !63;
                if t > h {
                    // Occupied is contiguous [h .. t]. Prefer tail space [t .. size_bytes], else wrap to [0 .. h].
                    let to_end = self.size_bytes.saturating_sub(t);
                    if to_end >= min_aligned {
                        (t, to_end)
                    } else if h >= min_aligned {
                        (0, h)
                    } else {
                        return None;
                    }
                } else {
                    // Wrapped: occupied is [h .. size_bytes] U [0 .. t]; free is strictly [t .. h].
                    let gap = h.saturating_sub(t);
                    if gap >= min_aligned {
                        (t, gap)
                    } else {
                        return None;
                    }
                }
            }
        };

        let cap = avail.min(max_aligned);
        Some(CsfSlabSlice {
            cpu_ptr: unsafe { self.cpu_ptr.add(start) },
            gpu_va: self.iova + (start as u64),
            capacity_bytes: cap,
            ring_offset: start,
        })
    }

    fn commit_window(&mut self, slice: CsfSlabSlice, used_bytes: usize, fence_seq: u64) {
        let used_aligned = ((used_bytes.max(64) + 63) & !63).min(slice.capacity_bytes);
        let end = slice.ring_offset + used_aligned;
        self.in_flight.push_back(SlabFlightSpan {
            fence_seq,
            start: slice.ring_offset,
            end,
        });
    }
}

pub struct XnuMaliBackend<T: XnuMaliTransport> {
    transport: T,
    dev_info: Tb375fcMaliDevInfo,
    vm_id: u32,
    as_slot: u32,
    va_start: u64,
    va_size: u64,
    tiler_heap_handle: u32,
    tiler_heap_ctx_va: u64,
    tiler_first_chunk_va: u64,
    group_handle: u32,
    csg_slot: u32,
    address_space_generation: u64,
    next_token_id: u64,
    exec_iova_alloc: IovaAllocator,
    iova_alloc: IovaAllocator,
    bos: FxHashMap<u64, MaliBo>,
    csf_slab: CsfSlabRing,
    static_bo_handle: u32,
    static_bo_iova: u64,
    static_bo_cpu: *mut u8,
    static_bo_size: u64,
    tls_scratch_bo_handle: u32,
    tls_scratch_iova: u64,
    tls_scratch_size: u64,
    retired_tls_bos: Vec<(u64, u32, u64, u64)>,
    retired_bos: Vec<(u64, MaliBo)>,
    last_submitted_seq: u64,
    last_completed_seq: u64,
    pub cpu_clean_count: u64,
    pub cpu_invalidate_count: u64,
    pub submit_count: u64,
}

impl<T: XnuMaliTransport> XnuMaliBackend<T> {
    pub fn new(mut transport: T, address_space_generation: u64) -> Result<Self, XnuMaliError> {
        let mut dev_info = Tb375fcMaliDevInfo::default();
        transport.call_struct(selector::DEV_QUERY, &[], as_bytes_mut(&mut dev_info))?;
        if dev_info.abi_version != TB375FC_MALI_ABI_VERSION {
            return Err(XnuMaliError::AbiMismatch("expected Tb375fcMali ABI v1"));
        }
        if !is_supported_mali_chip(dev_info.gpu_id) {
            return Err(XnuMaliError::UnsupportedChip(dev_info.gpu_id));
        }

        // 1. Create Mali MMU VM
        let vm_in = Tb375fcMaliVmCreateIn {
            flags: 0,
            pad: 0,
            user_va_range: 0,
        };
        let mut vm_out = Tb375fcMaliVmCreateOut::default();
        transport.call_struct(
            selector::VM_CREATE,
            as_bytes(&vm_in),
            as_bytes_mut(&mut vm_out),
        )?;
        let mut iova_alloc = IovaAllocator::new(vm_out.va_start, vm_out.va_size)?;
        // Carve a dedicated EXEC VA zone wholly inside a single 4 GiB window so Valhall
        // `(blend_shader_va >> 32) == (fs_va >> 32)` always holds for `static_bo` + all shaders.
        let mut exec_zone_size = EXEC_VA_ZONE_BYTES.min(vm_out.va_size / 4);
        exec_zone_size = (exec_zone_size / 65536).max(64) * 65536;
        let next_4g = (vm_out.va_start.saturating_add(0x1_0000_0000u64)) & !0xFFFF_FFFFu64;
        let rem_in_4g = next_4g.saturating_sub(vm_out.va_start);
        if rem_in_4g < exec_zone_size {
            exec_zone_size = rem_in_4g & !0xFFFFu64;
        }
        let exec_zone_base = iova_alloc.alloc(exec_zone_size, 65536)?;
        let mut exec_iova_alloc = IovaAllocator::new(exec_zone_base, exec_zone_size)?;

        // 2. Create Valhall tiler heap for TBDR geometry binning
        let th_in = Tb375fcMaliTilerHeapCreateIn {
            vm_id: vm_out.vm_id,
            initial_chunk_count: TILER_INITIAL_CHUNKS,
            chunk_size: TILER_CHUNK_SIZE,
            max_chunks: TILER_MAX_CHUNKS,
            target_in_flight: TILER_TARGET_IN_FLIGHT,
            pad: 0,
        };
        let mut th_out = Tb375fcMaliTilerHeapCreateOut::default();
        if let Err(e) = transport.call_struct(
            selector::TILER_HEAP_CREATE,
            as_bytes(&th_in),
            as_bytes_mut(&mut th_out),
        ) {
            let _ = transport.call_struct(
                selector::VM_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: vm_out.vm_id,
                    pad: 0,
                }),
                &mut [],
            );
            return Err(e);
        }

        // 3. Create 1 unified CSF queue group (runs Compute + IDVS/Tiler + Fragment sequentially)
        let mut queues = [Tb375fcMaliQueueCreateDesc::default(); MALI_MAX_QUEUES_PER_GROUP];
        queues[0] = Tb375fcMaliQueueCreateDesc {
            priority: 1,
            pad: [0; 3],
            ringbuf_size: QUEUE_RINGBUF_BYTES,
        };
        let core_cnt = dev_info.shader_present.count_ones().max(1);
        let grp_in = Tb375fcMaliGroupCreateIn {
            vm_id: vm_out.vm_id,
            max_compute_cores: core_cnt,
            max_fragment_cores: core_cnt,
            max_tiler_cores: 1,
            priority: 1,
            queue_count: 1,
            compute_core_mask: dev_info.shader_present,
            fragment_core_mask: dev_info.shader_present,
            tiler_core_mask: dev_info.tiler_present.max(1),
            queues,
        };
        let mut grp_out = Tb375fcMaliGroupCreateOut::default();
        if let Err(e) = transport.call_struct(
            selector::GROUP_CREATE,
            as_bytes(&grp_in),
            as_bytes_mut(&mut grp_out),
        ) {
            let _ = transport.call_struct(
                selector::TILER_HEAP_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: th_out.handle,
                    pad: 0,
                }),
                &mut [],
            );
            let _ = transport.call_struct(
                selector::VM_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: vm_out.vm_id,
                    pad: 0,
                }),
                &mut [],
            );
            return Err(e);
        }

        // 4. Allocate persistent 8 MiB CSF + descriptor slab ring BO
        let (slab_handle, slab_iova, slab_cpu, slab_size) = Self::alloc_internal_bo(
            &mut transport,
            &mut iova_alloc,
            vm_out.vm_id,
            CSF_SLAB_RING_BYTES as u64,
            0, // exec + rw
            true,
        )?;

        // 5. Allocate persistent 2 MiB static BO from `exec_iova_alloc` (tiler heap desc, geom buf,
        //    sample positions, dummy sampler, built-in blit shaders, blend & pre-frame shaders)
        let (static_handle, static_iova, static_cpu, static_size) = Self::alloc_internal_bo(
            &mut transport,
            &mut exec_iova_alloc,
            vm_out.vm_id,
            STATIC_BO_BYTES,
            0, // exec + rw
            true,
        )?;
        if !static_cpu.is_null() && static_size > 0 {
            unsafe {
                core::ptr::write_bytes(static_cpu, 0, static_size as usize);
            }
        }

        // 6. Allocate persistent 1 MiB TLS scratch BO (GPU-only RW, no CPU map needed)
        let (tls_handle, tls_iova, _, tls_size) = Self::alloc_internal_bo(
            &mut transport,
            &mut iova_alloc,
            vm_out.vm_id,
            TLS_SCRATCH_BO_BYTES,
            vm_map_flags::NOEXEC,
            false,
        )?;

        Ok(Self {
            transport,
            dev_info,
            vm_id: vm_out.vm_id,
            as_slot: vm_out.as_slot,
            va_start: vm_out.va_start,
            va_size: vm_out.va_size,
            tiler_heap_handle: th_out.handle,
            tiler_heap_ctx_va: th_out.tiler_heap_ctx_gpu_va,
            tiler_first_chunk_va: th_out.first_heap_chunk_gpu_va,
            group_handle: grp_out.group_handle,
            csg_slot: grp_out.csg_slot,
            address_space_generation,
            next_token_id: 1,
            exec_iova_alloc,
            iova_alloc,
            bos: FxHashMap::default(),
            csf_slab: CsfSlabRing {
                bo_handle: slab_handle,
                iova: slab_iova,
                size_bytes: slab_size as usize,
                cpu_ptr: slab_cpu,
                in_flight: VecDeque::new(),
            },
            static_bo_handle: static_handle,
            static_bo_iova: static_iova,
            static_bo_cpu: static_cpu,
            static_bo_size: static_size,
            tls_scratch_bo_handle: tls_handle,
            tls_scratch_iova: tls_iova,
            tls_scratch_size: tls_size,
            retired_tls_bos: Vec::new(),
            retired_bos: Vec::new(),
            last_submitted_seq: 0,
            last_completed_seq: 0,
            cpu_clean_count: 0,
            cpu_invalidate_count: 0,
            submit_count: 0,
        })
    }

    fn alloc_internal_bo(
        transport: &mut T,
        iova_alloc: &mut IovaAllocator,
        vm_id: u32,
        size_bytes: u64,
        map_flags: u32,
        map_cpu: bool,
    ) -> Result<(u32, u64, *mut u8, u64), XnuMaliError> {
        let bo_in = Tb375fcMaliBoCreateIn {
            size: size_bytes,
            flags: if map_cpu { 0 } else { crate::abi::bo_flags::NO_MMAP },
            exclusive_vm_id: vm_id,
        };
        let mut bo_out = Tb375fcMaliBoCreateOut::default();
        transport.call_struct(
            selector::BO_CREATE,
            as_bytes(&bo_in),
            as_bytes_mut(&mut bo_out),
        )?;
        let iova = iova_alloc.alloc(bo_out.size, 65536)?;
        let bind_in = Tb375fcMaliVmBindIn {
            vm_id,
            op: vm_bind_op::MAP,
            bo_handle: bo_out.bo_handle,
            flags: map_flags,
            bo_offset: 0,
            va: iova,
            size: bo_out.size,
        };
        if let Err(e) = transport.call_struct(selector::VM_BIND, as_bytes(&bind_in), &mut []) {
            iova_alloc.free(iova, bo_out.size);
            let _ = transport.call_struct(
                selector::BO_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: bo_out.bo_handle,
                    pad: 0,
                }),
                &mut [],
            );
            return Err(e);
        }
        let cpu_ptr = if map_cpu {
            match transport.map_bo_memory(bo_out.bo_handle) {
                Ok((p, _)) => p,
                Err(e) => {
                    let unmap = Tb375fcMaliVmBindIn {
                        op: vm_bind_op::UNMAP,
                        ..bind_in
                    };
                    let _ = transport.call_struct(selector::VM_BIND, as_bytes(&unmap), &mut []);
                    iova_alloc.free(iova, bo_out.size);
                    let _ = transport.call_struct(
                        selector::BO_DESTROY,
                        as_bytes(&Tb375fcMaliHandleIn {
                            handle: bo_out.bo_handle,
                            pad: 0,
                        }),
                        &mut [],
                    );
                    return Err(e);
                }
            }
        } else {
            core::ptr::null_mut()
        };
        Ok((bo_out.bo_handle, iova, cpu_ptr, bo_out.size))
    }

    pub fn dev_info(&self) -> &Tb375fcMaliDevInfo {
        &self.dev_info
    }

    pub fn transport(&self) -> &T {
        &self.transport
    }

    pub fn transport_mut(&mut self) -> &mut T {
        &mut self.transport
    }

    pub fn vm_id(&self) -> u32 {
        self.vm_id
    }

    pub fn as_slot(&self) -> u32 {
        self.as_slot
    }

    pub fn va_start(&self) -> u64 {
        self.va_start
    }

    pub fn va_size(&self) -> u64 {
        self.va_size
    }

    pub fn group_handle(&self) -> u32 {
        self.group_handle
    }

    pub fn csg_slot(&self) -> u32 {
        self.csg_slot
    }

    pub fn raw_connect(&self) -> u32 {
        self.transport.raw_connect()
    }

    pub fn last_completed_seq(&self) -> u64 {
        self.last_completed_seq
    }

    pub fn tiler_heap_ctx_va(&self) -> u64 {
        self.tiler_heap_ctx_va
    }

    pub fn tiler_first_chunk_va(&self) -> u64 {
        self.tiler_first_chunk_va
    }

    pub fn tls_scratch_iova(&self) -> u64 {
        self.tls_scratch_iova
    }

    pub fn tls_scratch_size(&self) -> u64 {
        self.tls_scratch_size
    }

    pub fn max_threads_per_core(&self) -> u32 {
        if self.dev_info.max_threads > 0 {
            self.dev_info.max_threads
        } else {
            2048
        }
    }

    fn reap_retired_tls_bos(&mut self, force_all: bool) {
        let done = self.last_completed_seq;
        let mut i = 0;
        while i < self.retired_tls_bos.len() {
            if force_all || self.retired_tls_bos[i].0 <= done {
                let (_, handle, iova, sz) = self.retired_tls_bos.swap_remove(i);
                let unmap = Tb375fcMaliVmBindIn {
                    vm_id: self.vm_id,
                    op: vm_bind_op::UNMAP,
                    bo_handle: 0,
                    flags: 0,
                    bo_offset: 0,
                    va: iova,
                    size: sz,
                };
                let _ = self
                    .transport
                    .call_struct(selector::VM_BIND, as_bytes(&unmap), &mut []);
                let _ = self.transport.call_struct(
                    selector::BO_DESTROY,
                    as_bytes(&Tb375fcMaliHandleIn { handle, pad: 0 }),
                    &mut [],
                );
                self.iova_alloc.free(iova, sz);
            } else {
                i += 1;
            }
        }
    }

    /// Dynamically grow the GPU-only (`MALI_BO_NO_MMAP`) TLS/WLS scratch BO when a shader's
    /// stack size × max_threads_per_core × core_id_range exceeds current capacity.
    pub fn ensure_tls_scratch_bytes(&mut self, min_bytes: u64) -> Result<(u64, u64), XnuMaliError> {
        self.reap_retired_tls_bos(false);
        if self.tls_scratch_size >= min_bytes && self.tls_scratch_iova != 0 {
            return Ok((self.tls_scratch_iova, self.tls_scratch_size));
        }
        let align_2m = 2 * 1024 * 1024u64;
        let target = ((min_bytes.saturating_add(align_2m - 1)) & !(align_2m - 1)).max(4 * 1024 * 1024);
        let (new_handle, new_iova, _, new_size) = Self::alloc_internal_bo(
            &mut self.transport,
            &mut self.iova_alloc,
            self.vm_id,
            target,
            vm_map_flags::NOEXEC,
            false,
        )?;
        let old_handle = self.tls_scratch_bo_handle;
        let old_iova = self.tls_scratch_iova;
        let old_size = self.tls_scratch_size;
        self.tls_scratch_bo_handle = new_handle;
        self.tls_scratch_iova = new_iova;
        self.tls_scratch_size = new_size;
        if old_handle != 0 && old_size != 0 {
            self.retired_tls_bos
                .push((self.last_submitted_seq, old_handle, old_iova, old_size));
            self.reap_retired_tls_bos(false);
        }
        Ok((self.tls_scratch_iova, self.tls_scratch_size))
    }

    pub fn tiler_chunk_size(&self) -> u32 {
        TILER_CHUNK_SIZE
    }

    pub fn static_bo_cpu_ptr(&self) -> *mut u8 {
        self.static_bo_cpu
    }

    pub fn static_bo_iova(&self) -> u64 {
        self.static_bo_iova
    }

    pub fn static_bo_size(&self) -> u64 {
        self.static_bo_size
    }

    pub fn flush_static_bo(&mut self, offset: usize, len: usize) {
        if self.static_bo_cpu.is_null() || len == 0 {
            return;
        }
        let max_len = (self.static_bo_size as usize).saturating_sub(offset);
        let n = len.min(max_len);
        if n == 0 {
            return;
        }
        // `static_bo` is allocated via MALI_SEL_BO_CREATE + IOConnectMapMemory (kIOMapWriteCombineCache,
        // ARM64 Normal-NC Write-Combining): writes bypass CPU L1/L2/L3 caches directly to DRAM PoC,
        // so draining the ARM64 store/WC buffer via `dsb sy` guarantees visibility to Mali icache/L2.
        arm64_release_store_barrier();
    }

    /// Owned BOs created via `MALI_SEL_BO_CREATE` + `IOConnectMapMemory` are mapped
    /// `kIOMapWriteCombineCache` (ARM64 Normal-NC Write-Combining) by `Tb375fcMaliDriver`,
    /// bypassing CPU D-cache completely (only `dsb sy` before doorbell is required, zero `dc cvac`!).
    /// Host-imported `IOSurface` / `bytesNoCopy` BOs remain `HostImportExplicitMaint` (Normal-WB)
    /// and perform explicit `dc cvac` / `dc civac` only when CPU-dirty or CPU-read.
    pub fn is_ace_lite_coherent(&self) -> bool {
        self.dev_info.selected_coherency != 0
    }

    pub fn is_owned_coherent(&self) -> bool {
        true
    }

    pub fn free_iova_bytes(&self) -> u64 {
        self.iova_alloc.free_bytes()
    }

    pub fn bo_cpu_ptr(&self, token: NmResourceToken) -> Option<*mut u8> {
        self.bos.get(&token.id).and_then(|b| b.cpu_ptr)
    }

    pub fn bo_descriptor(&self, token: NmResourceToken) -> Option<NmResourceDescriptor> {
        self.bos.get(&token.id).map(|b| b.descriptor)
    }

    /// Locate CPU mapping + remaining byte extent for any live GPU VA (diagnostics only).
    pub fn find_bo_cpu_slice_for_va(&self, gpu_va: u64) -> Option<(*mut u8, usize, bool)> {
        if gpu_va == 0 {
            return None;
        }
        for bo in self.bos.values() {
            if gpu_va >= bo.iova && gpu_va < bo.iova.saturating_add(bo.size_bytes) {
                if let Some(p) = bo.cpu_ptr {
                    let off = (gpu_va - bo.iova) as usize;
                    let rem = (bo.size_bytes as usize).saturating_sub(off);
                    return Some((unsafe { p.add(off) }, rem, bo.is_imported));
                }
            }
        }
        None
    }

    /// Log a diagnostic message safely over TB375FC CDC (`MALI_SEL_DEBUG_LOG`, sandbox-safe).
    pub fn debug_log(&mut self, msg: &str) {
        let mut req = Tb375fcMaliDebugLogIn::default();
        let bytes = msg.as_bytes();
        let n = bytes.len().min(req.msg.len() - 1);
        req.msg[..n].copy_from_slice(&bytes[..n]);
        req.msg[n] = 0;
        let _ = self
            .transport
            .call_struct(selector::DEBUG_LOG, as_bytes(&req), &mut []);
    }

    /// Reserve a contiguous slab window in the 8 MiB CSF + descriptor ring BO.
    /// Automatically drains completed GPU fences (and waits on the oldest span if full).
    pub fn reserve_csf_slab(
        &mut self,
        min_bytes: usize,
        max_bytes: usize,
    ) -> Result<CsfSlabSlice, XnuMaliError> {
        let _ = self.poll_completed_seq();
        self.csf_slab.retire_up_to(self.last_completed_seq);
        if let Some(w) = self.csf_slab.reserve_window(min_bytes, max_bytes) {
            return Ok(w);
        }
        // Ring is full of in-flight work: drain in-flight batches until a contiguous window opens.
        while let Some(oldest) = self.csf_slab.in_flight.front().copied() {
            let before_len = self.csf_slab.in_flight.len();
            let f = NmFenceToken::new(
                BackendKind::XnuMali as u32,
                self.group_handle,
                self.address_space_generation,
                oldest.fence_seq,
            );
            let signaled = self.wait(f, 5_000_000_000)?;
            self.csf_slab.retire_up_to(self.last_completed_seq);
            if let Some(w) = self.csf_slab.reserve_window(min_bytes, max_bytes) {
                return Ok(w);
            }
            if !signaled || self.csf_slab.in_flight.len() >= before_len {
                break;
            }
        }
        Err(XnuMaliError::SlabExhausted)
    }

    /// Submit an encoded Valhall CSF command stream living inside a reserved `CsfSlabSlice`.
    pub fn submit_csf_slab(
        &mut self,
        slice: CsfSlabSlice,
        slab_used_bytes: usize,
        stream_gpu_va: u64,
        stream_size_bytes: u32,
    ) -> Result<NmFenceToken, XnuMaliError> {
        if stream_size_bytes == 0 || (stream_size_bytes & 7) != 0 || stream_gpu_va == 0 {
            return Err(XnuMaliError::EmptySubmission);
        }
        // Make CPU writes to the slab visible to Mali CSF MCU & shader cores before doorbell.
        if !self.is_owned_coherent() {
            arm64_clean_dcache_range(slice.cpu_ptr, slab_used_bytes);
            self.cpu_clean_count = self.cpu_clean_count.saturating_add(1);
        }
        arm64_release_store_barrier();

        let mut req = Tb375fcMaliGroupSubmitIn::default();
        req.group_handle = self.group_handle;
        req.submit_count = 1;
        req.submits[0] = Tb375fcMaliQueueSubmitDesc {
            queue_index: 0,
            stream_size: stream_size_bytes,
            stream_addr: stream_gpu_va,
            latest_flush: 0,
            pad: 0,
        };
        let mut rep = Tb375fcMaliGroupSubmitOut::default();
        self.transport.call_struct(
            selector::GROUP_SUBMIT,
            as_bytes(&req),
            as_bytes_mut(&mut rep),
        )?;

        self.last_submitted_seq = self.last_submitted_seq.max(rep.fence_seq);
        self.submit_count = self.submit_count.saturating_add(1);
        self.csf_slab
            .commit_window(slice, slab_used_bytes, rep.fence_seq);

        Ok(NmFenceToken::new(
            BackendKind::XnuMali as u32,
            self.group_handle,
            self.address_space_generation,
            rep.fence_seq,
        ))
    }

    /// Non-blocking query of completed fence sequence (`timeout_ns = 0`).
    pub fn poll_completed_seq(&mut self) -> Result<u64, XnuMaliError> {
        if self.last_completed_seq >= self.last_submitted_seq {
            return Ok(self.last_completed_seq);
        }
        let req = Tb375fcMaliFenceWaitIn {
            group_handle: self.group_handle,
            pad: 0,
            fence_seq: self.last_submitted_seq,
            timeout_ns: 0,
        };
        let mut rep = Tb375fcMaliFenceWaitOut::default();
        self.transport.call_struct(
            selector::FENCE_WAIT,
            as_bytes(&req),
            as_bytes_mut(&mut rep),
        )?;
        self.last_completed_seq = self.last_completed_seq.max(rep.current_seq);
        self.csf_slab.retire_up_to(self.last_completed_seq);
        self.reap_retired_tls_bos(false);
        self.reap_retired_bos(false);
        Ok(self.last_completed_seq)
    }

    fn destroy_bo_now(&mut self, bo: MaliBo) {
        if !bo.is_imported {
            if let Some(p) = bo.cpu_ptr {
                let _ = self.transport.unmap_bo_memory(bo.handle, p);
            }
        }
        let unbind = Tb375fcMaliVmBindIn {
            vm_id: self.vm_id,
            op: vm_bind_op::UNMAP,
            bo_handle: bo.handle,
            flags: 0,
            bo_offset: 0,
            va: bo.iova,
            size: bo.size_bytes,
        };
        let _ = self
            .transport
            .call_struct(selector::VM_BIND, as_bytes(&unbind), &mut []);
        let _ = self.transport.call_struct(
            selector::BO_DESTROY,
            as_bytes(&Tb375fcMaliHandleIn {
                handle: bo.handle,
                pad: 0,
            }),
            &mut [],
        );
        if bo.owned_anon_mmap {
            if let Some(p) = bo.cpu_ptr {
                free_anon_mmap(p, bo.size_bytes as usize);
            }
        }
        if bo.is_exec_zone {
            self.exec_iova_alloc.free(bo.iova, bo.size_bytes);
        } else {
            self.iova_alloc.free(bo.iova, bo.size_bytes);
        }
    }

    fn reap_retired_bos(&mut self, force_all: bool) {
        let done = self.last_completed_seq;
        let mut i = 0;
        while i < self.retired_bos.len() {
            if force_all || self.retired_bos[i].0 <= done {
                let (_, bo) = self.retired_bos.swap_remove(i);
                self.destroy_bo_now(bo);
            } else {
                i += 1;
            }
        }
    }

    /// Query live Mali CSF group health (`MALI_SEL_GROUP_GET_STATE`).
    pub fn check_group_health(&mut self) -> Result<(), XnuMaliError> {
        let req = Tb375fcMaliHandleIn {
            handle: self.group_handle,
            pad: 0,
        };
        let mut rep = Tb375fcMaliGroupStateOut::default();
        self.transport.call_struct(
            selector::GROUP_GET_STATE,
            as_bytes(&req),
            as_bytes_mut(&mut rep),
        )?;
        if rep.state != group_state::HEALTHY {
            return Err(XnuMaliError::GpuFault {
                state: rep.state,
                fatal_queues: rep.fatal_queues,
            });
        }
        Ok(())
    }

    /// Detach a BO from `self.bos` for unlocked kernel unmap/destroy when `raw_connect() != 0`.
    /// Falls back to synchronous `destroy_bo_now` on mock transports (`raw_connect() == 0`).
    pub fn detach_bo_for_free(
        &mut self,
        token: NmResourceToken,
    ) -> Result<Option<DetachedMaliBo>, XnuMaliError> {
        let Some(bo) = self.bos.remove(&token.id) else {
            return Err(XnuMaliError::InvalidBoHandle);
        };
        let needs_fence_retire = !bo.is_imported || bo.owned_anon_mmap;
        if needs_fence_retire && self.last_completed_seq < self.last_submitted_seq {
            let _ = self.poll_completed_seq();
        }
        if needs_fence_retire && self.last_completed_seq < self.last_submitted_seq {
            self.retired_bos.push((self.last_submitted_seq, bo));
            return Ok(None);
        }
        if self.transport.raw_connect() == 0 {
            self.destroy_bo_now(bo);
            return Ok(None);
        }
        Ok(Some(DetachedMaliBo {
            handle: bo.handle,
            iova: bo.iova,
            size_bytes: bo.size_bytes,
            cpu_ptr: bo.cpu_ptr,
            is_imported: bo.is_imported,
            owned_anon_mmap: bo.owned_anon_mmap,
            is_exec_zone: bo.is_exec_zone,
        }))
    }

    /// Return IOVA range of a BO whose kernel `VM_BIND(UNMAP)` + `BO_DESTROY` already completed unlocked.
    pub fn release_detached_bo_iova(&mut self, bo: DetachedMaliBo) {
        if bo.is_exec_zone {
            self.exec_iova_alloc.free(bo.iova, bo.size_bytes);
        } else {
            self.iova_alloc.free(bo.iova, bo.size_bytes);
        }
    }

    /// Finish mapping & registering a host BO that was already imported via `import_host_bo_raw`
    /// outside the `DeviceInner` lock.
    pub fn finish_preimported_host_bo(
        &mut self,
        request: &ResourceAllocRequest,
        host_ptr: u64,
        imp_out: Tb375fcMaliBoCreateOut,
    ) -> Result<NmResourceDescriptor, XnuMaliError> {
        if !self.retired_bos.is_empty() || !self.retired_tls_bos.is_empty() {
            let _ = self.poll_completed_seq();
            self.reap_retired_tls_bos(false);
            self.reap_retired_bos(false);
        }
        let page = u64::from(MALI_G615_PAGE_BYTES);
        let align = u64::from(request.align_bytes).max(page);
        let bo_handle = imp_out.bo_handle;
        let actual_size = imp_out.size;
        let is_ro = (imp_out.pad & 1) != 0;
        let gpu_clean = (imp_out.pad & 2) != 0;
        let is_iosurface = request.kind == native_metal_schema::ResourceKind::ExternalIoSurface as u16;
        let cpu_ptr = Some(host_ptr as *mut u8);
        let is_shader = request.kind == native_metal_schema::ResourceKind::ShaderBinary as u16;
        let iova = match if is_shader {
            self.exec_iova_alloc.alloc(actual_size, align)
        } else {
            self.iova_alloc.alloc(actual_size, align)
        } {
            Ok(va) => va,
            Err(e) => {
                let _ = self.transport.call_struct(
                    selector::BO_DESTROY,
                    as_bytes(&Tb375fcMaliHandleIn {
                        handle: bo_handle,
                        pad: 0,
                    }),
                    &mut [],
                );
                return Err(e);
            }
        };
        let map_flags = if is_shader { 0 } else { vm_map_flags::NOEXEC };
        let bind_in = Tb375fcMaliVmBindIn {
            vm_id: self.vm_id,
            op: vm_bind_op::MAP,
            bo_handle,
            flags: map_flags,
            bo_offset: 0,
            va: iova,
            size: actual_size,
        };
        if let Err(e) = self
            .transport
            .call_struct(selector::VM_BIND, as_bytes(&bind_in), &mut [])
        {
            if is_shader {
                self.exec_iova_alloc.free(iova, actual_size);
            } else {
                self.iova_alloc.free(iova, actual_size);
            }
            let _ = self.transport.call_struct(
                selector::BO_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: bo_handle,
                    pad: 0,
                }),
                &mut [],
            );
            return Err(e);
        }
        let id = self.next_token_id;
        self.next_token_id = self.next_token_id.saturating_add(1);
        let token = NmResourceToken {
            id,
            generation: 1,
            kind: request.kind,
            flags: 1,
        };
        let ace_lite = self.dev_info.selected_coherency != 0;
        let mut vis_flags = if ace_lite {
            // v20am: Hardware ACE-Lite (GPU_COHERENCY_PROT=0 + Outer-Shareable SH=2 PTEs + ATF DSU SMC)
            // snoops CPU caches directly on GPU reads -> elide CPU->GPU dc cvac!
            // Keep REQUIRES_CPU_INVALIDATE_AFTER_GPU for safe one-way ACE-Lite GPU->CPU readback.
            visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU
        } else {
            visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU
                | visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU
        };
        if is_iosurface || is_ro {
            vis_flags |= visibility_flags::HOST_IMPORT_NO_BLIND_CLEAN;
        }
        if gpu_clean {
            vis_flags |= 0x8000_0000;
        }
        let descriptor = NmResourceDescriptor {
            token,
            gpu_addr: NmGpuAddress {
                va: iova,
                address_space_generation: self.address_space_generation,
                size_bytes: actual_size,
                align_bytes: align as u32,
                flags: 0,
            },
            visibility: NmVisibilityContract {
                coherency_mode: CoherencyMode::HostImportExplicitMaint as u32,
                cpu_access_mask: request.visibility.cpu_access_mask,
                gpu_access_mask: request.visibility.gpu_access_mask,
                capability_flags: vis_flags,
            },
            layout: request.layout,
            pixel_format: request.pixel_format,
            width: request.width,
            height: request.height,
            stride_bytes: request.stride_bytes,
        };
        self.bos.insert(
            id,
            MaliBo {
                token,
                handle: bo_handle,
                iova,
                size_bytes: actual_size,
                cpu_ptr,
                is_imported: true,
                owned_anon_mmap: false,
                is_exec_zone: is_shader,
                descriptor,
            },
        );
        Ok(descriptor)
    }

    /// Free an owned or imported BO cleanly. Non-imported BOs are deferred until all
    /// previously submitted GPU batches complete so indirect/argbuf/plane-slab descriptors
    /// can never trigger a Mali MMU translation fault.
    pub fn free_bo(&mut self, token: NmResourceToken) -> Result<(), XnuMaliError> {
        let Some(bo) = self.bos.remove(&token.id) else {
            return Err(XnuMaliError::InvalidBoHandle);
        };
        let needs_fence_retire = !bo.is_imported || bo.owned_anon_mmap;
        if needs_fence_retire && self.last_completed_seq < self.last_submitted_seq {
            let _ = self.poll_completed_seq();
        }
        if needs_fence_retire && self.last_completed_seq < self.last_submitted_seq {
            self.retired_bos.push((self.last_submitted_seq, bo));
            return Ok(());
        }
        self.destroy_bo_now(bo);
        Ok(())
    }
}

// SAFETY: `XnuMaliBackend` is exclusively owned behind `&mut self` (or device `Mutex`).
unsafe impl<T: XnuMaliTransport> Send for XnuMaliBackend<T> {}

impl<T: XnuMaliTransport> Drop for XnuMaliBackend<T> {
    fn drop(&mut self) {
        self.reap_retired_tls_bos(true);
        self.reap_retired_bos(true);
        let tokens: Vec<NmResourceToken> = self.bos.values().map(|b| b.token).collect();
        for tok in tokens {
            let _ = self.free_bo(tok);
        }
        self.reap_retired_bos(true);
        // Destroy internal CSF slab + static EXEC BO + TLS scratch BOs
        let _ = self
            .transport
            .unmap_bo_memory(self.csf_slab.bo_handle, self.csf_slab.cpu_ptr);
        if !self.static_bo_cpu.is_null() {
            let _ = self
                .transport
                .unmap_bo_memory(self.static_bo_handle, self.static_bo_cpu);
        }
        for (h, va, sz) in [
            (
                self.csf_slab.bo_handle,
                self.csf_slab.iova,
                self.csf_slab.size_bytes as u64,
            ),
            (
                self.static_bo_handle,
                self.static_bo_iova,
                self.static_bo_size,
            ),
            (
                self.tls_scratch_bo_handle,
                self.tls_scratch_iova,
                self.tls_scratch_size,
            ),
        ] {
            let unbind = Tb375fcMaliVmBindIn {
                vm_id: self.vm_id,
                op: vm_bind_op::UNMAP,
                bo_handle: h,
                flags: 0,
                bo_offset: 0,
                va,
                size: sz,
            };
            let _ = self
                .transport
                .call_struct(selector::VM_BIND, as_bytes(&unbind), &mut []);
            let _ = self.transport.call_struct(
                selector::BO_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn { handle: h, pad: 0 }),
                &mut [],
            );
        }
        let _ = self.transport.call_struct(
            selector::GROUP_DESTROY,
            as_bytes(&Tb375fcMaliHandleIn {
                handle: self.group_handle,
                pad: 0,
            }),
            &mut [],
        );
        let _ = self.transport.call_struct(
            selector::TILER_HEAP_DESTROY,
            as_bytes(&Tb375fcMaliHandleIn {
                handle: self.tiler_heap_handle,
                pad: 0,
            }),
            &mut [],
        );
        let _ = self.transport.call_struct(
            selector::VM_DESTROY,
            as_bytes(&Tb375fcMaliHandleIn {
                handle: self.vm_id,
                pad: 0,
            }),
            &mut [],
        );
    }
}

impl<T: XnuMaliTransport> GpuBackendPrimitives for XnuMaliBackend<T> {
    type Error = XnuMaliError;

    fn backend_kind(&self) -> BackendKind {
        BackendKind::XnuMali
    }

    fn address_space_generation(&self) -> u64 {
        self.address_space_generation
    }

    fn allocate_or_import(
        &mut self,
        request: &ResourceAllocRequest,
    ) -> Result<NmResourceDescriptor, Self::Error> {
        if !self.retired_bos.is_empty() || !self.retired_tls_bos.is_empty() {
            let _ = self.poll_completed_seq();
            self.reap_retired_tls_bos(false);
            self.reap_retired_bos(false);
        }
        if request.size_bytes == 0 {
            return Err(XnuMaliError::InvalidArgument("zero-size allocation"));
        }
        let page = u64::from(MALI_G615_PAGE_BYTES);
        let aligned_size = request
            .size_bytes
            .checked_add(page - 1)
            .map(|v| (v / page) * page)
            .ok_or(XnuMaliError::VaSpaceExhausted)?;
        let align = u64::from(request.align_bytes).max(page);

        let (bo_handle, actual_size, cpu_ptr, import_is_ro, import_gpu_clean, owned_anon_mmap) = if let Some(host_ptr) = request.external_handle {
            let imp_in = Tb375fcMaliBoImportHostIn {
                host_ptr,
                size: aligned_size,
                flags: request.visibility.capability_flags,
                exclusive_vm_id: self.vm_id,
            };
            let mut imp_out = Tb375fcMaliBoCreateOut::default();
            self.transport.call_struct(
                selector::BO_IMPORT_HOST,
                as_bytes(&imp_in),
                as_bytes_mut(&mut imp_out),
            )?;
            (
                imp_out.bo_handle,
                imp_out.size,
                Some(host_ptr as *mut u8),
                (imp_out.pad & 1) != 0,
                (imp_out.pad & 2) != 0,
                false,
            )
        } else {
            let create_in = Tb375fcMaliBoCreateIn {
                size: aligned_size,
                flags: 0,
                exclusive_vm_id: self.vm_id,
            };
            let mut create_out = Tb375fcMaliBoCreateOut::default();
            const K_IO_RETURN_NO_MEMORY: i32 = -536_870_211; // 0xe00002bd
            match self.transport.call_struct(
                selector::BO_CREATE,
                as_bytes(&create_in),
                as_bytes_mut(&mut create_out),
            ) {
                Ok(_) => {
                    let ptr = match self.transport.map_bo_memory(create_out.bo_handle) {
                        Ok((p, _)) => Some(p),
                        Err(e) => {
                            let _ = self.transport.call_struct(
                                selector::BO_DESTROY,
                                as_bytes(&Tb375fcMaliHandleIn {
                                    handle: create_out.bo_handle,
                                    pad: 0,
                                }),
                                &mut [],
                            );
                            return Err(e);
                        }
                    };
                    (create_out.bo_handle, create_out.size, ptr, false, false, false)
                }
                Err(XnuMaliError::IoKitError { status, .. }) if status == K_IO_RETURN_NO_MEMORY => {
                    // Kernel kmem_data_shared WC budget reached/fragmented: fall back to clean
                    // page-aligned Normal-WB anonymous mmap + BO_IMPORT_HOST (zero kmem_data_shared!).
                    let anon_ptr = alloc_anon_mmap(aligned_size as usize).ok_or(
                        XnuMaliError::IoKitError {
                            selector: selector::BO_CREATE,
                            status,
                        },
                    )?;
                    let imp_in = Tb375fcMaliBoImportHostIn {
                        host_ptr: anon_ptr as u64,
                        size: aligned_size,
                        flags: 0,
                        exclusive_vm_id: self.vm_id,
                    };
                    let mut imp_out = Tb375fcMaliBoCreateOut::default();
                    if let Err(e) = self.transport.call_struct(
                        selector::BO_IMPORT_HOST,
                        as_bytes(&imp_in),
                        as_bytes_mut(&mut imp_out),
                    ) {
                        free_anon_mmap(anon_ptr, aligned_size as usize);
                        return Err(e);
                    }
                    // Ensure zero dirty CPU lines on freshly faulted zero pages before GPU writes.
                    if self.dev_info.selected_coherency != 0 {
                        arm64_release_store_barrier();
                    } else {
                        arm64_clean_invalidate_dcache_range(anon_ptr, aligned_size as usize);
                    }
                    (
                        imp_out.bo_handle,
                        imp_out.size,
                        Some(anon_ptr),
                        false,
                        false,
                        true,
                    )
                }
                Err(e) => return Err(e),
            }
        };
        let is_imported = request.external_handle.is_some() || owned_anon_mmap;

        // Executable only for shader binaries (ResourceKind::ShaderBinary = 9); place them in the
        // dedicated single-4GiB EXEC VA zone alongside `static_bo` so Valhall blend shader 32-bit
        // PC offsets `(blend_va >> 32) == (fs_va >> 32)` are ALWAYS valid!
        let is_shader = request.kind == native_metal_schema::ResourceKind::ShaderBinary as u16;
        let iova = match if is_shader {
            self.exec_iova_alloc.alloc(actual_size, align)
        } else {
            self.iova_alloc.alloc(actual_size, align)
        } {
            Ok(va) => va,
            Err(e) => {
                if !is_imported {
                    if let Some(p) = cpu_ptr {
                        let _ = self.transport.unmap_bo_memory(bo_handle, p);
                    }
                }
                let _ = self.transport.call_struct(
                    selector::BO_DESTROY,
                    as_bytes(&Tb375fcMaliHandleIn {
                        handle: bo_handle,
                        pad: 0,
                    }),
                    &mut [],
                );
                if owned_anon_mmap {
                    if let Some(p) = cpu_ptr {
                        free_anon_mmap(p, actual_size as usize);
                    }
                }
                return Err(e);
            }
        };

        let map_flags = if is_shader {
            0
        } else {
            vm_map_flags::NOEXEC
        };
        let bind_in = Tb375fcMaliVmBindIn {
            vm_id: self.vm_id,
            op: vm_bind_op::MAP,
            bo_handle,
            flags: map_flags,
            bo_offset: 0,
            va: iova,
            size: actual_size,
        };
        if let Err(e) = self
            .transport
            .call_struct(selector::VM_BIND, as_bytes(&bind_in), &mut [])
        {
            if is_shader {
                self.exec_iova_alloc.free(iova, actual_size);
            } else {
                self.iova_alloc.free(iova, actual_size);
            }
            if !is_imported {
                if let Some(p) = cpu_ptr {
                    let _ = self.transport.unmap_bo_memory(bo_handle, p);
                }
            }
            let _ = self.transport.call_struct(
                selector::BO_DESTROY,
                as_bytes(&Tb375fcMaliHandleIn {
                    handle: bo_handle,
                    pad: 0,
                }),
                &mut [],
            );
            if owned_anon_mmap {
                if let Some(p) = cpu_ptr {
                    free_anon_mmap(p, actual_size as usize);
                }
            }
            return Err(e);
        }

        let id = self.next_token_id;
        self.next_token_id = self.next_token_id.saturating_add(1);
        let token = NmResourceToken {
            id,
            generation: 1,
            kind: request.kind,
            flags: if is_imported { 1 } else { 0 },
        };

        let ace_lite = self.dev_info.selected_coherency != 0;
        let (coherency, vis_flags) = if is_imported {
            let mut vf = if ace_lite {
                visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU
            } else {
                visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU
                    | visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU
            };
            let is_iosurface = request.kind == native_metal_schema::ResourceKind::ExternalIoSurface as u16;
            if is_iosurface || import_is_ro {
                vf |= visibility_flags::HOST_IMPORT_NO_BLIND_CLEAN;
            }
            if import_gpu_clean {
                vf |= 0x8000_0000;
            }
            (CoherencyMode::HostImportExplicitMaint as u32, vf)
        } else if self.is_owned_coherent() {
            (CoherencyMode::OwnedCoherent as u32, 0)
        } else {
            (
                CoherencyMode::NonCoherent as u32,
                visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU
                    | visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU,
            )
        };

        let descriptor = NmResourceDescriptor {
            token,
            gpu_addr: NmGpuAddress {
                va: iova,
                address_space_generation: self.address_space_generation,
                size_bytes: actual_size,
                align_bytes: align as u32,
                flags: 0,
            },
            visibility: NmVisibilityContract {
                coherency_mode: coherency,
                cpu_access_mask: request.visibility.cpu_access_mask,
                gpu_access_mask: request.visibility.gpu_access_mask,
                capability_flags: vis_flags,
            },
            layout: request.layout,
            pixel_format: request.pixel_format,
            width: request.width,
            height: request.height,
            stride_bytes: request.stride_bytes,
        };

        self.bos.insert(
            id,
            MaliBo {
                token,
                handle: bo_handle,
                iova,
                size_bytes: actual_size,
                cpu_ptr,
                is_imported,
                owned_anon_mmap,
                is_exec_zone: is_shader,
                descriptor,
            },
        );
        Ok(descriptor)
    }

    fn make_gpu_visible(&mut self, token: NmResourceToken) -> Result<(), Self::Error> {
        let Some(bo) = self.bos.get(&token.id) else {
            return Err(XnuMaliError::InvalidBoHandle);
        };
        if (bo.descriptor.visibility.capability_flags & visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU) != 0 {
            if let Some(p) = bo.cpu_ptr {
                arm64_clean_dcache_range(p, bo.size_bytes as usize);
                self.cpu_clean_count = self.cpu_clean_count.saturating_add(1);
            }
        } else if self.dev_info.selected_coherency != 0 {
            arm64_release_store_barrier();
        }
        Ok(())
    }

    fn make_cpu_visible(&mut self, token: NmResourceToken) -> Result<(), Self::Error> {
        let Some(bo) = self.bos.get(&token.id) else {
            return Err(XnuMaliError::InvalidBoHandle);
        };
        if (bo.descriptor.visibility.capability_flags & visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU)
            != 0
        {
            if let Some(p) = bo.cpu_ptr {
                arm64_clean_invalidate_dcache_range(p, bo.size_bytes as usize);
                self.cpu_invalidate_count = self.cpu_invalidate_count.saturating_add(1);
            }
        }
        Ok(())
    }

    fn submit(
        &mut self,
        batch_bytes: &[u8],
        _wait_fences: &[NmFenceToken],
    ) -> Result<NmFenceToken, Self::Error> {
        if batch_bytes.is_empty() {
            return Err(XnuMaliError::EmptySubmission);
        }
        // Raw CSF submission helper (copies pre-encoded 64-bit CSF instructions into slab ring).
        let padded = (batch_bytes.len() + 7) & !7;
        let slice = self.reserve_csf_slab(padded, padded)?;
        unsafe {
            core::ptr::copy_nonoverlapping(batch_bytes.as_ptr(), slice.cpu_ptr, batch_bytes.len());
            if padded > batch_bytes.len() {
                core::ptr::write_bytes(slice.cpu_ptr.add(batch_bytes.len()), 0, padded - batch_bytes.len());
            }
        }
        self.submit_csf_slab(slice, padded, slice.gpu_va, padded as u32)
    }

    fn wait(&mut self, fence: NmFenceToken, timeout_ns: u64) -> Result<bool, Self::Error> {
        if fence.value <= self.last_completed_seq {
            return Ok(true);
        }
        let req = Tb375fcMaliFenceWaitIn {
            group_handle: self.group_handle,
            pad: 0,
            fence_seq: fence.value,
            timeout_ns,
        };
        let mut rep = Tb375fcMaliFenceWaitOut::default();
        self.transport.call_struct(
            selector::FENCE_WAIT,
            as_bytes(&req),
            as_bytes_mut(&mut rep),
        )?;
        self.last_completed_seq = self.last_completed_seq.max(rep.current_seq);
        self.csf_slab.retire_up_to(self.last_completed_seq);
        self.reap_retired_tls_bos(false);
        self.reap_retired_bos(false);
        Ok(rep.signaled != 0)
    }

    fn retire(&mut self, completed_fence: NmFenceToken) -> Result<Vec<NmResourceToken>, Self::Error> {
        self.last_completed_seq = self.last_completed_seq.max(completed_fence.value);
        self.csf_slab.retire_up_to(self.last_completed_seq);
        self.reap_retired_tls_bos(false);
        self.reap_retired_bos(false);
        Ok(Vec::new())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::transport::MockMaliTransport;
    use native_metal_schema::{ImageLayout, PixelFormat, ResourceKind};

    fn buf_req(size: u64, ext: Option<u64>) -> ResourceAllocRequest {
        ResourceAllocRequest {
            kind: ResourceKind::Buffer as u16,
            size_bytes: size,
            align_bytes: 4096,
            layout: ImageLayout::Linear as u16,
            pixel_format: PixelFormat::None as u16,
            width: size as u32,
            height: 1,
            stride_bytes: size as u32,
            visibility: NmVisibilityContract {
                coherency_mode: 0,
                cpu_access_mask: 0x3,
                gpu_access_mask: 0x3,
                capability_flags: 0,
            },
            external_handle: ext,
        }
    }

    #[test]
    fn mali_backend_1000x_alloc_submit_free_zero_leak() {
        let mock = MockMaliTransport::new_tb375fc();
        let mut be = XnuMaliBackend::new(mock, 1).expect("init backend");
        assert_eq!(be.backend_kind(), BackendKind::XnuMali);
        assert_eq!(be.dev_info().gpu_id, 0xB8A3_1030);
        assert_eq!(be.dev_info().shader_present, 0x0013_0011);
        assert_ne!(be.tiler_heap_ctx_va(), 0);
        assert_ne!(be.tls_scratch_iova(), 0);

        let initial_free_va = be.free_iova_bytes();
        let initial_bos = be.transport().live_bo_count(); // 3 internal BOs (CSF slab + static BO + TLS scratch)
        assert_eq!(initial_bos, 3);
        assert_ne!(be.static_bo_iova(), 0);
        // Verify ShaderBinary BOs land in the same 4 GiB VA window as static_bo (Valhall blend shader invariant!)
        let mut sh_req = buf_req(4096, None);
        sh_req.kind = ResourceKind::ShaderBinary as u16;
        let sh_desc = be.allocate_or_import(&sh_req).unwrap();
        assert_eq!(sh_desc.gpu_addr.va >> 32, be.static_bo_iova() >> 32);
        be.free_bo(sh_desc.token).unwrap();

        for i in 0..1000u32 {
            let desc = be.allocate_or_import(&buf_req(8192, None)).unwrap();
            assert_eq!(desc.visibility.coherency_mode, CoherencyMode::OwnedCoherent as u32);
            let p = be.bo_cpu_ptr(desc.token).unwrap();
            unsafe { *(p as *mut u32) = 0xCAFE_0000 | i };

            // Reserve CSF slab + submit 64B dummy CSF packet
            let slab = be.reserve_csf_slab(1024, 4096).unwrap();
            unsafe {
                *(slab.cpu_ptr as *mut u64) = 0x2F00_0000_0000_0000; // CS_ERROR_BARRIER
            }
            let fence = be.submit_csf_slab(slab, 64, slab.gpu_va, 64).unwrap();
            assert_eq!(fence.value, u64::from(i + 1));
            assert!(be.wait(fence, 1_000_000).unwrap());

            be.free_bo(desc.token).unwrap();
        }

        assert_eq!(be.transport().live_bo_count(), initial_bos);
        assert_eq!(be.free_iova_bytes(), initial_free_va);
        assert_eq!(be.submit_count, 1000);
        be.check_group_health().unwrap();
    }

    #[test]
    fn mali_backend_host_import_sets_explicit_cache_maint() {
        // 1. ACE-Lite (selected_coherency == 1): CPU->GPU dc cvac elided, GPU->CPU invalidate retained.
        let mock = MockMaliTransport::new_tb375fc();
        let mut be = XnuMaliBackend::new(mock, 1).unwrap();
        assert!(be.is_ace_lite_coherent());
        let mut backing = vec![0xA5u8; 16384];
        let desc = be
            .allocate_or_import(&buf_req(16384, Some(backing.as_mut_ptr() as u64)))
            .unwrap();
        assert_eq!(
            desc.visibility.coherency_mode,
            CoherencyMode::HostImportExplicitMaint as u32
        );
        assert_eq!(
            desc.visibility.capability_flags & visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU,
            0
        );
        assert_ne!(
            desc.visibility.capability_flags & visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU,
            0
        );
        be.make_gpu_visible(desc.token).unwrap();
        be.make_cpu_visible(desc.token).unwrap();
        assert_eq!(be.cpu_clean_count, 0);
        assert_eq!(be.cpu_invalidate_count, 1);
        be.free_bo(desc.token).unwrap();

        // 2. Non-coherent fallback (selected_coherency == 0): both clean & invalidate required.
        let mut mock_nc = MockMaliTransport::new_tb375fc();
        mock_nc.dev_info.selected_coherency = 0;
        let mut be_nc = XnuMaliBackend::new(mock_nc, 1).unwrap();
        assert!(!be_nc.is_ace_lite_coherent());
        let desc_nc = be_nc
            .allocate_or_import(&buf_req(16384, Some(backing.as_mut_ptr() as u64)))
            .unwrap();
        assert_ne!(
            desc_nc.visibility.capability_flags & visibility_flags::REQUIRES_CPU_CLEAN_BEFORE_GPU,
            0
        );
        assert_ne!(
            desc_nc.visibility.capability_flags & visibility_flags::REQUIRES_CPU_INVALIDATE_AFTER_GPU,
            0
        );
        be_nc.make_gpu_visible(desc_nc.token).unwrap();
        be_nc.make_cpu_visible(desc_nc.token).unwrap();
        assert_eq!(be_nc.cpu_clean_count, 1);
        assert_eq!(be_nc.cpu_invalidate_count, 1);
        be_nc.free_bo(desc_nc.token).unwrap();
    }

    #[test]
    fn mali_backend_csf_slab_wraparound_and_fault_detection() {
        let mut mock = MockMaliTransport::new_tb375fc();
        mock.auto_complete_on_submit = false;
        let mut be = XnuMaliBackend::new(mock, 1).unwrap();

        // Fill the entire 8 MiB slab ring with 8 × 1 MiB slices.
        let mut fences = Vec::new();
        for i in 0..8 {
            let s = be.reserve_csf_slab(1024 * 1024, 1024 * 1024).unwrap();
            assert_eq!(s.ring_offset, i * 1024 * 1024);
            let f = be.submit_csf_slab(s, 1024 * 1024, s.gpu_va, 64).unwrap();
            fences.push(f);
        }
        // Ring is now completely full: reserving without retiring fails with SlabExhausted.
        assert!(matches!(
            be.reserve_csf_slab(1024 * 1024, 1024 * 1024),
            Err(XnuMaliError::SlabExhausted)
        ));
        // Complete first 4 fences -> ring should cleanly wrap to offset 0!
        be.transport_mut().completed_seq = fences[3].value;
        let s_wrap = be.reserve_csf_slab(1024 * 1024, 1024 * 1024).unwrap();
        assert_eq!(s_wrap.ring_offset, 0);
        let _ = be.submit_csf_slab(s_wrap, 1024 * 1024, s_wrap.gpu_va, 64).unwrap();
        // Next reservation sits at 1 MiB (bounded by in-flight head at 4 MiB).
        let s_wrap2 = be.reserve_csf_slab(3 * 1024 * 1024, 3 * 1024 * 1024).unwrap();
        assert_eq!(s_wrap2.ring_offset, 1024 * 1024);
        let _ = be.submit_csf_slab(s_wrap2, 3 * 1024 * 1024, s_wrap2.gpu_va, 64).unwrap();
        // Now completely full again (wrapped: [0..4M] + [4M..8M]).
        assert!(matches!(
            be.reserve_csf_slab(64, 64),
            Err(XnuMaliError::SlabExhausted)
        ));

        // Fault detection via MALI_SEL_GROUP_GET_STATE
        be.transport_mut().inject_group_fatal = true;
        assert!(matches!(be.check_group_health(), Err(XnuMaliError::GpuFault { .. })));

        // Debug log over MALI_SEL_DEBUG_LOG
        be.debug_log("native-mali-v11-ok");
        assert_eq!(be.transport().debug_logs, vec!["native-mali-v11-ok"]);
    }
}
