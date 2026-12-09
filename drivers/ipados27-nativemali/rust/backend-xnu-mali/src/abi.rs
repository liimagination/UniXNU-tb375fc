//! Exact `#[repr(C)]` bindings for TB375FC / MT6897 Mali-G615 (`Tb375fcMali`) IOUserClient ABI.
//! Bit-exact mirror of `gpu-m5/kdriver/Tb375fcMaliABI.h`.

use core::mem::{offset_of, size_of};

pub const TB375FC_MALI_SERVICE_NAME: &str = "Tb375fcMali";
pub const TB375FC_MALI_ABI_VERSION: u32 = 1;
pub const MALI_MAX_QUEUES_PER_GROUP: usize = 8;
pub const MALI_MAX_SUBMITS_PER_CALL: usize = 64;

pub mod selector {
    pub const DEV_QUERY: u32 = 0;
    pub const VM_CREATE: u32 = 1;
    pub const VM_DESTROY: u32 = 2;
    pub const VM_BIND: u32 = 3;
    pub const BO_CREATE: u32 = 4;
    pub const BO_DESTROY: u32 = 5;
    pub const BO_IMPORT_HOST: u32 = 6;
    pub const TILER_HEAP_CREATE: u32 = 7;
    pub const TILER_HEAP_DESTROY: u32 = 8;
    pub const GROUP_CREATE: u32 = 9;
    pub const GROUP_DESTROY: u32 = 10;
    pub const GROUP_SUBMIT: u32 = 11;
    pub const FENCE_WAIT: u32 = 12;
    pub const GROUP_GET_STATE: u32 = 13;
    pub const DEBUG_LOG: u32 = 14;
}

pub mod vm_bind_op {
    pub const MAP: u32 = 0;
    pub const UNMAP: u32 = 1;
}

pub mod vm_map_flags {
    pub const READONLY: u32 = 1 << 0;
    pub const NOEXEC: u32 = 1 << 1;
    pub const UNCACHED: u32 = 1 << 2;
}

pub mod bo_flags {
    pub const NO_MMAP: u32 = 1 << 0;
}

pub mod group_state {
    pub const HEALTHY: u32 = 0;
    pub const TIMEDOUT: u32 = 1 << 0;
    pub const FATAL: u32 = 1 << 1;
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct Tb375fcMaliDebugLogIn {
    pub msg: [u8; 192],
}

impl Default for Tb375fcMaliDebugLogIn {
    fn default() -> Self {
        Self { msg: [0u8; 192] }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliDevInfo {
    pub abi_version: u32,
    pub pad0: u32,
    pub gpu_id: u32,
    pub gpu_rev: u32,
    pub csf_id: u32,
    pub l2_features: u32,
    pub tiler_features: u32,
    pub mem_features: u32,
    pub mmu_features: u32,
    pub thread_features: u32,
    pub max_threads: u32,
    pub thread_max_workgroup_size: u32,
    pub thread_max_barrier_size: u32,
    pub coherency_features: u32,
    pub texture_features: [u32; 4],
    pub as_present: u32,
    pub selected_coherency: u32,
    pub shader_present: u64,
    pub tiler_present: u64,
    pub l2_present: u64,
    pub csg_slot_count: u32,
    pub cs_slot_count: u32,
    pub cs_reg_count: u32,
    pub scoreboard_slot_count: u32,
    pub unpreserved_cs_reg_count: u32,
    pub csif_pad: u32,
    pub timestamp_frequency: u64,
    pub current_timestamp: u64,
    pub timestamp_offset: u64,
    pub fw_iface_ver: u32,
    pub mcu_alive: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliHandleIn {
    pub handle: u32,
    pub pad: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliVmCreateIn {
    pub flags: u32,
    pub pad: u32,
    pub user_va_range: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliVmCreateOut {
    pub vm_id: u32,
    pub as_slot: u32,
    pub va_start: u64,
    pub va_size: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliVmBindIn {
    pub vm_id: u32,
    pub op: u32,
    pub bo_handle: u32,
    pub flags: u32,
    pub bo_offset: u64,
    pub va: u64,
    pub size: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliBoCreateIn {
    pub size: u64,
    pub flags: u32,
    pub exclusive_vm_id: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliBoCreateOut {
    pub bo_handle: u32,
    pub pad: u32,
    pub size: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliBoImportHostIn {
    pub host_ptr: u64,
    pub size: u64,
    pub flags: u32,
    pub exclusive_vm_id: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliTilerHeapCreateIn {
    pub vm_id: u32,
    pub initial_chunk_count: u32,
    pub chunk_size: u32,
    pub max_chunks: u32,
    pub target_in_flight: u32,
    pub pad: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliTilerHeapCreateOut {
    pub handle: u32,
    pub pad: u32,
    pub tiler_heap_ctx_gpu_va: u64,
    pub first_heap_chunk_gpu_va: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliQueueCreateDesc {
    pub priority: u8,
    pub pad: [u8; 3],
    pub ringbuf_size: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliGroupCreateIn {
    pub vm_id: u32,
    pub max_compute_cores: u32,
    pub max_fragment_cores: u32,
    pub max_tiler_cores: u32,
    pub priority: u32,
    pub queue_count: u32,
    pub compute_core_mask: u64,
    pub fragment_core_mask: u64,
    pub tiler_core_mask: u64,
    pub queues: [Tb375fcMaliQueueCreateDesc; MALI_MAX_QUEUES_PER_GROUP],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliGroupCreateOut {
    pub group_handle: u32,
    pub csg_slot: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliQueueSubmitDesc {
    pub queue_index: u32,
    pub stream_size: u32,
    pub stream_addr: u64,
    pub latest_flush: u32,
    pub pad: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct Tb375fcMaliGroupSubmitIn {
    pub group_handle: u32,
    pub submit_count: u32,
    pub submits: [Tb375fcMaliQueueSubmitDesc; MALI_MAX_SUBMITS_PER_CALL],
}

impl Default for Tb375fcMaliGroupSubmitIn {
    fn default() -> Self {
        Self {
            group_handle: 0,
            submit_count: 0,
            submits: [Tb375fcMaliQueueSubmitDesc::default(); MALI_MAX_SUBMITS_PER_CALL],
        }
    }
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliGroupSubmitOut {
    pub fence_seq: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliFenceWaitIn {
    pub group_handle: u32,
    pub pad: u32,
    pub fence_seq: u64,
    pub timeout_ns: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliFenceWaitOut {
    pub signaled: u32,
    pub pad: u32,
    pub current_seq: u64,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct Tb375fcMaliGroupStateOut {
    pub state: u32,
    pub fatal_queues: u32,
}

#[inline]
pub fn as_bytes<T: Copy>(v: &T) -> &[u8] {
    unsafe { core::slice::from_raw_parts((v as *const T).cast::<u8>(), size_of::<T>()) }
}

#[inline]
pub fn as_bytes_mut<T: Copy>(v: &mut T) -> &mut [u8] {
    unsafe { core::slice::from_raw_parts_mut((v as *mut T).cast::<u8>(), size_of::<T>()) }
}

// Compile-time ABI layout checks matching Tb375fcMaliABI.h on 64-bit LP64 (arm64e & x86_64).
const _: () = {
    assert!(size_of::<Tb375fcMaliDebugLogIn>() == 192);
    assert!(size_of::<Tb375fcMaliDevInfo>() == 160);
    assert!(offset_of!(Tb375fcMaliDevInfo, shader_present) == 80);
    assert!(offset_of!(Tb375fcMaliDevInfo, csg_slot_count) == 104);
    assert!(offset_of!(Tb375fcMaliDevInfo, timestamp_frequency) == 128);
    assert!(offset_of!(Tb375fcMaliDevInfo, fw_iface_ver) == 152);
    assert!(size_of::<Tb375fcMaliHandleIn>() == 8);
    assert!(size_of::<Tb375fcMaliVmCreateIn>() == 16);
    assert!(size_of::<Tb375fcMaliVmCreateOut>() == 24);
    assert!(size_of::<Tb375fcMaliVmBindIn>() == 40);
    assert!(size_of::<Tb375fcMaliBoCreateIn>() == 16);
    assert!(size_of::<Tb375fcMaliBoCreateOut>() == 16);
    assert!(size_of::<Tb375fcMaliBoImportHostIn>() == 24);
    assert!(size_of::<Tb375fcMaliTilerHeapCreateIn>() == 24);
    assert!(size_of::<Tb375fcMaliTilerHeapCreateOut>() == 24);
    assert!(size_of::<Tb375fcMaliQueueCreateDesc>() == 8);
    assert!(size_of::<Tb375fcMaliGroupCreateIn>() == 112);
    assert!(size_of::<Tb375fcMaliGroupCreateOut>() == 8);
    assert!(size_of::<Tb375fcMaliQueueSubmitDesc>() == 24);
    assert!(size_of::<Tb375fcMaliGroupSubmitIn>() == 8 + 24 * 64);
    assert!(size_of::<Tb375fcMaliGroupSubmitOut>() == 8);
    assert!(size_of::<Tb375fcMaliFenceWaitIn>() == 24);
    assert!(size_of::<Tb375fcMaliFenceWaitOut>() == 16);
    assert!(size_of::<Tb375fcMaliGroupStateOut>() == 8);
};
