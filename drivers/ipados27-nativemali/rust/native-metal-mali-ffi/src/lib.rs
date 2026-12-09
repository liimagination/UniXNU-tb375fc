//! Coarse-grained C FFI staticlib (`libnative_metal_mali_ffi.a`) for NativeMetal-on-Mali-G615.
//!
//! Enforces Contract 4:
//! - Coarse-grained calls ONLY (device, resource alloc/import/free, batch submit/wait, priority, status).
//! - EVERY `extern "C"` entry point wraps its body in `std::panic::catch_unwind` (never unwinds across C/ObjC).
//! - ZERO `metal2vulkan`, Vulkan, PanVK, or Adreno runtime references.

use std::collections::{BTreeMap, BTreeSet};
use std::ffi::c_void;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;

use backend_xnu_mali::XnuMaliBackend;
use metal_plan::{
    compute_linear_mip_layout, BatchLifecycleManager, CacheAction, CacheOwnershipTracker,
    CommandPlan, ComputePipelineReflectionPayload, DepthStencilState, GpuBackendPrimitives,
    MemoryLimits, PipelineCacheKeyInput, PrepareScratch, PreparedVecs, RenderPassAttachment,
    RenderPipelineMrtExt, RenderPipelineMrtState, RenderPipelineState, ResourceAllocRequest,
    ResourceLeaseSet, ResourceRegistry, ScissorRect, VertexAttributeSpec, VertexBufferBindingSpec,
    ViewportRect, ACCESS_READ, ACCESS_WRITE,
};
use native_metal_schema::{
    BackendKind, BlendFactor, BlendOp, CoherencyMode, CompareFunc, CullMode, ImageLayout,
    IndexType, LoadAction, NmFenceToken, NmFsPrefetchCmd, NmFsPrefetchPayload, NmGpuAddress,
    NmRenderPipelineExt2Payload, NmRenderPipelineLinkageExtPayload,
    NmResourceDescriptor, NmResourceToken, NmVisibilityContract, PixelFormat, PrimitiveType,
    RenderMode, ResourceKind, StoreAction, VertexFormat, MALI_G615_CHIP_ID,
};

const MAX_BINDLESS_REFS: u32 = 4096;
const MAX_CACHE_ATTACHMENT_FORMATS: u32 = 64;
const MAX_CACHE_LINKED_HASHES: u32 = 4096;

/// Mali-G615 CSF command batch planner limits (single unified CSF queue + 8 MiB slab ring).
const MALI_MAX_DWORDS_PER_IB: u32 = 1_000_000;
const MALI_MAX_BO_REFS_PER_IB: u32 = 65_536;
const MALI_MAX_RELOCS_PER_IB: u32 = 1_048_576;
/// Matches `NM_EMIT_ERR_OUT_OF_CAPACITY = -11` in `schema/include/native_metal/command_batch.h`.
#[allow(dead_code)]
const NM_EMIT_ERR_OUT_OF_CAPACITY: i32 = -11;

/// Resident memory quota for `ResourceRegistry` on 8 GiB iPadOS 27 (TB375FC).
const DESKTOP_MIN_RESIDENT_BYTES: u64 = 3 * 1024 * 1024 * 1024; // 3 GiB
#[allow(dead_code)]
const DESKTOP_MAX_RESIDENT_BYTES: u64 = 6 * 1024 * 1024 * 1024; // 6 GiB

fn desktop_resident_quota_bytes() -> u64 {
    if let Ok(val) = std::env::var("NATIVE_METAL_MAX_RESIDENT_MIB") {
        if let Ok(mib) = val.trim().parse::<u64>() {
            if mib >= 512 {
                return mib.saturating_mul(1024 * 1024);
            }
        }
    }
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    {
        unsafe extern "C" {
            fn sysctlbyname(
                name: *const core::ffi::c_char,
                oldp: *mut c_void,
                oldlenp: *mut usize,
                newp: *mut c_void,
                newlen: usize,
            ) -> i32;
        }
        let mut memsize: u64 = 0;
        let mut len = core::mem::size_of::<u64>();
        let rc = unsafe {
            sysctlbyname(
                c"hw.memsize".as_ptr(),
                (&mut memsize as *mut u64).cast::<c_void>(),
                &mut len,
                core::ptr::null_mut(),
                0,
            )
        };
        if rc == 0 && memsize > 0 {
            let scaled = (memsize / 100).saturating_mul(48);
            return scaled.clamp(DESKTOP_MIN_RESIDENT_BYTES, DESKTOP_MAX_RESIDENT_BYTES);
        }
    }
    DESKTOP_MIN_RESIDENT_BYTES
}
const DESKTOP_MAX_INFLIGHT_BATCHES: usize = 256;
const DESKTOP_MAX_RECLAIMABLE_POOL_BYTES: u64 = 256 * 1024 * 1024;
const DESKTOP_MAX_BINDLESS_DESCRIPTORS: u32 = 131_072;

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
type ActiveTransport = backend_xnu_mali::transport::iokit::IoKitMaliTransport;
#[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
type ActiveTransport = backend_xnu_mali::transport::MockMaliTransport;

/// Opaque C handle to `NmMaliV11Context` from `libcsf_mali_v11_ios27.a`.
#[repr(C)]
pub struct NmMaliV11Context {
    _opaque: [u8; 0],
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[repr(C)]
struct NmMaliV11ContextConfig {
    gpu_id: u32,
    gpu_variant: u32,
    shader_present: u64,
    tiler_features: u32,
    cs_reg_count: u32,
    unpreserved_cs_reg_count: u32,
    tiler_chunk_size: u32,
    tiler_heap_ctx_va: u64,
    tiler_first_chunk_va: u64,
    tls_scratch_va: u64,
    tls_scratch_size: u64,
    static_bo_cpu: *mut u8,
    static_bo_gpu_va: u64,
    static_bo_size: u64,
    max_threads_per_core: u32,
    pad_cfg: u32,
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
struct NmCsfMaliEmitResult {
    stream_gpu_va: u64,
    stream_size_bytes: u32,
    slab_used_bytes: u32,
    compute_dispatches: u32,
    blit_ops: u32,
    render_passes: u32,
    draw_calls: u32,
    required_tls_bytes: u64,
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
const NM_MALI_PROF_MAX_OPS: usize = 48;

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
struct NmMaliProfOp {
    kind: u8,
    layout: u8,
    load_action: u8,
    store_action: u8,
    width: u16,
    height: u16,
    fmt: u16,
    draws: u16,
    bbox_w: u16,
    bbox_h: u16,
    fs_regs: u8,
    fs_tls: u8,
    color_count: u8,
    flags: u8,
    ts_idx_start: u32,
    ts_idx_mid: u32,
    ts_idx_end: u32,
    draw_stats: u32,
    fs_name: [u8; 24],
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[repr(C)]
#[derive(Debug, Clone, Copy)]
struct NmMaliProfTrace {
    ts_gpu_va: u64,
    ts_capacity_u64: u32,
    op_count: u32,
    ts_used_u64: u32,
    ts_idx_batch_start: u32,
    ts_idx_batch_end: u32,
    ts_idx_cyc_start: u32,
    ts_idx_cyc_end: u32,
    total_ops: u32,
    ops: [NmMaliProfOp; NM_MALI_PROF_MAX_OPS],
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
impl Default for NmMaliProfTrace {
    fn default() -> Self {
        Self {
            ts_gpu_va: 0,
            ts_capacity_u64: 0,
            op_count: 0,
            ts_used_u64: 0,
            ts_idx_batch_start: u32::MAX,
            ts_idx_batch_end: u32::MAX,
            ts_idx_cyc_start: u32::MAX,
            ts_idx_cyc_end: u32::MAX,
            total_ops: 0,
            ops: [NmMaliProfOp::default(); NM_MALI_PROF_MAX_OPS],
        }
    }
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
unsafe extern "C" {
    fn nm_mali_v11_ctx_create(cfg: *const NmMaliV11ContextConfig) -> *mut NmMaliV11Context;
    fn nm_mali_v11_ctx_destroy(ctx: *mut NmMaliV11Context);
    fn nm_mali_v11_ctx_update_tls(ctx: *mut NmMaliV11Context, tls_va: u64, tls_size: u64);
    fn nm_mali_v11_ctx_set_prof_trace(ctx: *mut NmMaliV11Context, trace: *mut NmMaliProfTrace);
    fn nm_mali_v11_ctx_set_shader_name(
        ctx: *mut NmMaliV11Context,
        shader_gpu_va: u64,
        name: *const core::ffi::c_char,
    );
    fn nm_mali_v11_ctx_static_bo_used(ctx: *const NmMaliV11Context) -> u64;
    fn nm_mali_v11_ctx_register_shader(
        ctx: *mut NmMaliV11Context,
        shader_gpu_va: u64,
        meta: *const c_void,
    ) -> i32;
    fn nm_mali_v11_ctx_unregister_shader(ctx: *mut NmMaliV11Context, shader_gpu_va: u64);
    fn nm_csf_mali_v11_emit_batch(
        ctx: *mut NmMaliV11Context,
        batch_bytes: *const u8,
        batch_len: usize,
        expected_as_generation: u64,
        verify_checksum: i32,
        slab_cpu: *mut u8,
        slab_gpu_va: u64,
        slab_capacity: usize,
        out_result: *mut NmCsfMaliEmitResult,
    ) -> i32;
    fn nm_csf_mali_v11_take_last_failure(
        site_out: *mut core::ffi::c_char,
        site_cap: usize,
        cmd_index_out: *mut u32,
        opcode_out: *mut u32,
    ) -> i32;
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
fn mali_emit_failure_detail() -> String {
    let mut site = [0 as core::ffi::c_char; 96];
    let mut ci = u32::MAX;
    let mut op = 0u32;
    let got = unsafe {
        nm_csf_mali_v11_take_last_failure(site.as_mut_ptr(), site.len(), &mut ci, &mut op)
    };
    let site_str = if got == 1 {
        unsafe { core::ffi::CStr::from_ptr(site.as_ptr()) }
            .to_string_lossy()
            .into_owned()
    } else {
        String::from("-")
    };
    format!(" site={} ci={} op={}", site_str, ci as i64, op)
}

pub const NM_V2_OK: i32 = 0;
pub const NM_V2_ERR_INVALID_ARG: i32 = -1;
pub const NM_V2_ERR_BACKEND: i32 = -2;
pub const NM_V2_ERR_PLAN: i32 = -3;
pub const NM_V2_ERR_EMIT: i32 = -4;
pub const NM_V2_ERR_UNSUPPORTED: i32 = -5;
pub const NM_V2_ERR_FAULT: i32 = -6;
pub const NM_V2_ERR_TIMEOUT: i32 = -10;
pub const NM_V2_ERR_PANIC: i32 = -99;

const K_IORETURN_TIMEOUT: i32 = -536_870_186;
static NEXT_DEVICE_ID: AtomicU64 = AtomicU64::new(1);

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2DeviceInfo {
    pub chip_id: u32,
    pub gmem_bytes: u32,
    pub gpu_core_count: u32,
    pub owned_coherent: u32,
    pub va_start: u64,
    pub va_size: u64,
    pub max_bo_bytes: u64,
    pub address_space_generation: u64,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2ResourceInfo {
    pub token_id: u64,
    pub token_generation: u32,
    pub token_kind: u16,
    pub token_flags: u16,
    pub gpu_va: u64,
    pub size_bytes: u64,
    pub cpu_ptr: *mut c_void,
    pub coherency_mode: u32,
    pub stride_bytes: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2MemoryStats {
    pub allocated_bytes: u64,
    pub resident_bytes: u64,
    pub inflight_bytes: u64,
    pub reclaimable_bytes: u64,
    pub retired_count: u64,
    pub active_resources: u32,
    pub inflight_batches: u32,
}

/// Commit-time `IOSurfaceGetSeed()` snapshot for upstream `UniXNU/Adreno740` Method 19 `P0-B1`
/// (`NativeAdrenoAbiSubmitManifest` `cpu_tag` `impw` cache-clean skip).
#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2ImportSeed {
    pub token_id: u64,
    pub seed: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2TelemetrySnapshot {
    pub gmem_pass_count: u64,
    pub sysmem_pass_count: u64,
    pub ubwc_alloc_count: u64,
    pub linear_alloc_count: u64,
    pub tiled_alloc_count: u64,
    pub ubwc_pass_count: u64,
    pub cache_clean_calls: u64,
    pub cache_clean_bytes: u64,
    pub cache_invalidate_calls: u64,
    pub cache_invalidate_bytes: u64,
    pub submit_count: u64,
    pub completed_count: u64,
    pub last_submit_ns: u64,
    pub last_complete_ns: u64,
    pub allocated_bytes: u64,
    pub resident_bytes: u64,
    pub inflight_bytes: u64,
    pub gmem_fused_pass_count: u64,
    pub active_resources: u32,
    pub inflight_batches: u32,
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[derive(Debug, Default, Clone, Copy)]
struct ProfCpuMeta {
    prep_us: u32,
    ser_us: u32,
    clean_us: u32,
    emit_us: u32,
    sub_us: u32,
    gap_us: u32,
    clean_kb: u32,
    clean_top_kb: u32,
    clean_cnt: u16,
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[inline(always)]
fn prof_read_cntvct() -> u64 {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        let mut t: u64;
        core::arch::asm!("mrs {}, cntvct_el0", out(reg) t, options(nomem, nostack, preserves_flags));
        t
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        0
    }
}

#[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
#[inline(always)]
fn prof_ticks_to_us(dt: u64) -> u32 {
    #[cfg(target_arch = "aarch64")]
    let frq: u64 = unsafe {
        let mut f: u64;
        core::arch::asm!("mrs {}, cntfrq_el0", out(reg) f, options(nomem, nostack, preserves_flags));
        if f > 0 { f } else { 13_000_000 }
    };
    #[cfg(not(target_arch = "aarch64"))]
    let frq: u64 = 13_000_000;
    ((dt.saturating_mul(1_000_000)) / frq).min(u32::MAX as u64) as u32
}

#[derive(Debug, Default, Clone, Copy)]
struct DeviceTelemetry {
    gmem_pass_count: u64,
    gmem_fused_pass_count: u64,
    sysmem_pass_count: u64,
    ubwc_alloc_count: u64,
    linear_alloc_count: u64,
    tiled_alloc_count: u64,
    ubwc_pass_count: u64,
    cache_clean_calls: u64,
    cache_clean_bytes: u64,
    cache_invalidate_calls: u64,
    cache_invalidate_bytes: u64,
    submit_count: u64,
    completed_count: u64,
    last_submit_ns: u64,
    last_complete_ns: u64,
}

/// Status codes returned via `out_status` of `nm_v2_resource_destroy_ex`.
pub const NM_V2_DESTROY_FREED: u32 = 0;
pub const NM_V2_DESTROY_PENDING: u32 = 1;
pub const NM_V2_DESTROY_FAILED: u32 = 2;

const VIEW_TOKEN_TAG: u64 = 1u64 << 62;

type ExRootKey = (u64, u32, u16, u16);

fn ex_root_key(tok: NmResourceToken) -> ExRootKey {
    (tok.id, tok.generation, tok.kind, tok.flags)
}

struct DeviceInner {
    backend: XnuMaliBackend<ActiveTransport>,
    /// Device-lifetime Mali-G615 CSF v11 emitter context (owns blit/blend/preload shader caches).
    mali_ctx: *mut NmMaliV11Context,
    /// High-water mark of `static_bo` bytes already flushed to GPU memory.
    #[allow(dead_code)]
    static_bo_flushed_bytes: u64,
    registry: ResourceRegistry,
    lifecycle: BatchLifecycleManager,
    cache: CacheOwnershipTracker,
    next_view_seq: u64,
    last_submitted_fence: u64,
    last_completed_fence: u64,
    start_time: std::time::Instant,
    telemetry: DeviceTelemetry,
    /// Maps aliased view token id -> owning root BO token (for cache maintenance & non-BO retire).
    view_to_root: metal_plan::FxHashMap<u64, NmResourceToken>,
    /// Tracks explicit MSAA sample count for tiled resources (default 1 when absent).
    tiled_sample_counts: metal_plan::FxHashMap<u64, u32>,
    /// Exact submitted fence tokens keyed by fence value.
    submitted_fences: BTreeMap<u64, NmFenceToken>,
    /// Root BO tokens whose `free_bo()` returned an error and must be retried until freed.
    pending_bo_free_retries: Vec<NmResourceToken>,
    /// Root BOs that returned `NM_V2_DESTROY_PENDING` or `FAILED` from `nm_v2_resource_destroy_ex`.
    pending_ex_roots: BTreeSet<ExRootKey>,
    /// Root BOs from `pending_ex_roots` whose kernel `BO_FREE` subsequently succeeded on retire/retry.
    retired_freed_ex_roots: BTreeSet<ExRootKey>,
    /// Per-root-BO monotonic in-process CPU write generation.
    root_cpu_write_gen: metal_plan::FxHashMap<u64, u32>,
    /// Last observed `IOSurfaceGetSeed()` per imported `ExternalIoSurface` root token id (v16).
    iosurface_seeds: metal_plan::FxHashMap<u64, u32>,
    /// Bounded diagnostic detail string for the most recent failed FFI call on this device.
    last_error: String,
    /// Frozen plans kept for the next `nm_v2_batch_create`.
    plan_pool: Vec<CommandPlan>,
    /// PR #70: Reusable Phase-1 scratch (`HazardTracker`, `res_index_by_id`, per-op vecs).
    prepare_scratch: PrepareScratch,
    /// PR #70: Pooled Phase-1/Phase-2 output vecs recycled after `serialize_inprocess_returning_vecs`.
    prepared_vecs_pool: Vec<PreparedVecs>,
    /// PR #70: Pooled `ResourceLeaseSet` maps recycled on GPU completion.
    lease_set_pool: Vec<ResourceLeaseSet>,
    /// PR #70: Reusable scratch for `prepare_leases_in_place_with_scratch`.
    lease_expand_scratch: Vec<(NmResourceToken, u32)>,
    /// On-demand 2-slot ping-pong HW cycle/timestamp profiler for WindowServer (`csg_slot == 0`).
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_slots: [Option<(u64, NmMaliProfTrace, ProfCpuMeta)>; 2],
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_base_dumps: u32,
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_slow_seen: u32,
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_slow_dumps: u32,
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_traced_frames: u32,
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_last_dump_cntvct: u64,
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    prof_last_commit_cntvct: u64,
    /// Host-mock test inspection buffer holding the most recently committed frozen CommandBatch.
    #[cfg(any(test, feature = "host-mock"))]
    last_frozen_batch_bytes: Vec<u8>,
    #[cfg(any(test, feature = "host-mock"))]
    last_frozen_as_gen: u64,
}

// SAFETY: `mali_ctx` is internally thread-safe and exclusively owned by `DeviceInner` behind `Mutex`.
unsafe impl Send for DeviceInner {}

/// Plans kept by `DeviceInner::plan_pool` (one per command buffer that can be encoding at once).
const MAX_POOLED_PLANS: usize = 8;
const XNU_BATCH_FLAGS: u32 = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING;

impl DeviceInner {
    /// A plan for a new command buffer: a pooled one when available, else a fresh one.
    fn checkout_plan(&mut self, batch_id: u64) -> CommandPlan {
        let mut plan = match self.plan_pool.pop() {
            Some(mut p) => {
                p.reset_for_reuse(batch_id, BackendKind::XnuMali, 0, XNU_BATCH_FLAGS);
                p
            }
            None => CommandPlan::new(batch_id, BackendKind::XnuMali, 0, XNU_BATCH_FLAGS),
        };
        plan.set_ib_limits(
            MALI_MAX_DWORDS_PER_IB,
            MALI_MAX_BO_REFS_PER_IB,
            MALI_MAX_RELOCS_PER_IB,
        );
        if let Some(leases) = self.lease_set_pool.pop() {
            plan.set_explicit_leases(leases);
        } else {
            plan.reserve_explicit_leases(512, 64);
        }
        plan.set_chip_id(self.backend.dev_info().gpu_id);
        plan
    }

    /// Returns a frozen (or abandoned) plan to the pool.
    fn checkin_plan(&mut self, mut plan: CommandPlan) {
        if self.plan_pool.len() < MAX_POOLED_PLANS {
            plan.reset_for_reuse(0, BackendKind::XnuMali, 0, XNU_BATCH_FLAGS);
            self.plan_pool.push(plan);
        }
    }
}

impl Drop for DeviceInner {
    fn drop(&mut self) {
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        if !self.mali_ctx.is_null() {
            unsafe {
                nm_mali_v11_ctx_destroy(self.mali_ctx);
            }
            self.mali_ctx = core::ptr::null_mut();
        }
    }
}

impl DeviceInner {
    fn root_bo_token(&self, tok: NmResourceToken) -> NmResourceToken {
        self.view_to_root.get(&tok.id).copied().unwrap_or(tok)
    }

    fn is_view_token(&self, id: u64) -> bool {
        (id & VIEW_TOKEN_TAG) != 0 || self.view_to_root.contains_key(&id)
    }

    fn queue_failed_bo_free(&mut self, tok: NmResourceToken) {
        if !self.pending_bo_free_retries.contains(&tok) {
            self.pending_bo_free_retries.push(tok);
        }
    }

    fn retry_pending_bo_frees(&mut self) {
        if self.pending_bo_free_retries.is_empty() {
            return;
        }
        let retries = core::mem::take(&mut self.pending_bo_free_retries);
        for tok in retries {
            if self.backend.free_bo(tok).is_ok() {
                self.tiled_sample_counts.remove(&tok.id);
                self.root_cpu_write_gen.remove(&tok.id);
                self.iosurface_seeds.remove(&tok.id);
                self.cache.remove(tok);
                let key = ex_root_key(tok);
                if self.pending_ex_roots.remove(&key) {
                    self.retired_freed_ex_roots.insert(key);
                }
            } else {
                self.pending_bo_free_retries.push(tok);
            }
        }
    }

    fn finish_retired_tokens(&mut self, retired_tokens: Vec<NmResourceToken>) {
        self.retry_pending_bo_frees();
        for tok in retired_tokens {
            if self.is_view_token(tok.id) {
                self.view_to_root.remove(&tok.id);
                self.tiled_sample_counts.remove(&tok.id);
                self.cache.remove(tok);
                let key = ex_root_key(tok);
                if self.pending_ex_roots.remove(&key) {
                    self.retired_freed_ex_roots.insert(key);
                }
            } else if self.backend.free_bo(tok).is_ok() {
                self.tiled_sample_counts.remove(&tok.id);
                self.root_cpu_write_gen.remove(&tok.id);
                self.iosurface_seeds.remove(&tok.id);
                self.cache.remove(tok);
                let key = ex_root_key(tok);
                if self.pending_ex_roots.remove(&key) {
                    self.retired_freed_ex_roots.insert(key);
                }
            } else {
                self.queue_failed_bo_free(tok);
            }
        }
    }

    /// Non-blocking fence poll on `Tb375fcMali` (`timeout_ns = 0`) to retire completed BOs/slabs.
    fn poll_status_page_retire(&mut self) {
        if self.submitted_fences.is_empty() {
            return;
        }
        let Some((&latest_val, &latest_tok)) = self.submitted_fences.iter().next_back() else {
            return;
        };
        let _ = self.backend.wait(latest_tok, 0);
        let done_seq = self.backend.last_completed_seq();
        if done_seq > self.last_completed_fence {
            let retire_to = done_seq.min(latest_val);
            let ftok = NmFenceToken::new(
                BackendKind::XnuMali as u32,
                self.backend.group_handle(),
                self.backend.address_space_generation(),
                retire_to,
            );
            self.retire_completed_fences_up_to(retire_to, ftok);
            self.last_completed_fence = self.last_completed_fence.max(retire_to);
        }
    }

    fn retire_completed_fences_up_to(&mut self, fence_value: u64, fallback_fence: NmFenceToken) {
        let mut max_per_gen: BTreeMap<(u32, u32, u64), NmFenceToken> = BTreeMap::new();
        let keys_to_drain: Vec<u64> = self
            .submitted_fences
            .range(..=fence_value)
            .map(|(&k, _)| k)
            .collect();
        for k in keys_to_drain {
            if let Some(f) = self.submitted_fences.remove(&k) {
                let gk = (f.backend_kind, f.ctx_id, f.generation);
                max_per_gen
                    .entry(gk)
                    .and_modify(|cur| {
                        if f.value > cur.value {
                            *cur = f;
                        }
                    })
                    .or_insert(f);
            }
        }
        if max_per_gen.is_empty() {
            max_per_gen.insert(
                (
                    fallback_fence.backend_kind,
                    fallback_fence.ctx_id,
                    fallback_fence.generation,
                ),
                fallback_fence,
            );
        }
        let mut all_retired = Vec::new();
        for (_, f) in max_per_gen {
            let _ = self.backend.retire(f);
            let mut retired = self.lifecycle.on_gpu_completion_recycling_leases(
                &mut self.registry,
                f,
                &mut self.lease_set_pool,
                MAX_POOLED_PLANS * 2,
            );
            all_retired.append(&mut retired);
        }
        self.finish_retired_tokens(all_retired);
    }

    fn sync_registry_generation(&mut self) {
        let bg = self.backend.address_space_generation();
        if bg > self.registry.address_space_generation() {
            let retired = self.lifecycle.on_device_reset(&mut self.registry, bg);
            self.finish_retired_tokens(retired);
        }
    }

    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    fn drain_completed_prof_slots(&mut self) {
        if self.backend.csg_slot() != 0 {
            return;
        }
        let _ = self.backend.poll_completed_seq();
        let done_seq = self.backend.last_completed_seq();
        let static_cpu = self.backend.static_bo_cpu_ptr();
        if static_cpu.is_null() {
            return;
        }
        #[cfg(target_arch = "aarch64")]
        let cntfrq: u64 = unsafe {
            let mut f: u64;
            core::arch::asm!("mrs {}, cntfrq_el0", out(reg) f, options(nomem, nostack, preserves_flags));
            if f > 0 { f } else { 13_000_000 }
        };
        #[cfg(not(target_arch = "aarch64"))]
        let cntfrq: u64 = 13_000_000;

        for slot_idx in 0..2 {
            let ready = self.prof_slots[slot_idx]
                .as_ref()
                .is_some_and(|(seq, _, _)| *seq <= done_seq);
            if !ready {
                continue;
            }
            let Some((fence_seq, tr, cpu_m)) = self.prof_slots[slot_idx].take() else {
                continue;
            };
            let base_off = 0x12400usize + slot_idx * 0x500usize;
            let buf = unsafe {
                core::slice::from_raw_parts(static_cpu.add(base_off) as *const u64, 160)
            };
            let rd = |idx: u32| -> u64 {
                if (idx as usize) < buf.len() {
                    unsafe { core::ptr::read_volatile(&buf[idx as usize]) }
                } else {
                    0
                }
            };
            let ts0 = rd(tr.ts_idx_batch_start);
            let ts1 = rd(tr.ts_idx_batch_end);
            let cyc0 = rd(tr.ts_idx_cyc_start);
            let cyc1 = rd(tr.ts_idx_cyc_end);
            let d_ts = ts1.saturating_sub(ts0);
            let d_cyc = cyc1.saturating_sub(cyc0);
            let ts_ms = (d_ts as f64) * 1000.0 / (cntfrq as f64);
            let cyc_ms = (d_cyc as f64) / 1_400_000.0;
            let eff_mhz = if ts_ms > 0.01 {
                ((d_cyc as f64) / (ts_ms * 1000.0)) as u32
            } else {
                0
            };

            let n_ops = (tr.op_count as usize).min(NM_MALI_PROF_MAX_OPS);
            let cpu_tot = (cpu_m.prep_us + cpu_m.ser_us + cpu_m.clean_us + cpu_m.emit_us + cpu_m.sub_us) as f64 / 1000.0;
            let gap_ms = cpu_m.gap_us as f64 / 1000.0;
            let is_gpu_slow = d_cyc >= 7_000_000 || ts_ms >= 5.0;
            let is_cpu_slow = cpu_tot >= 2.5;
            let is_gap_slow = gap_ms >= 15.0 && gap_ms <= 60.0 && ts_ms >= 1.5;
            // v20l: Do NOT burn slow-frame profiler dumps on benign idle gap-only frames (fl=--P);
            // reserve the 32 dump slots for genuine GPU/CPU slow frames (e.g. Stage Manager sidebar)!
            let is_slow = is_gpu_slow || is_cpu_slow;
            let now_vct = prof_read_cntvct();
            let rate_ok = self.prof_last_dump_cntvct == 0
                || now_vct.saturating_sub(self.prof_last_dump_cntvct) >= (cntfrq * 4) / 5;
            let should_log = if fence_seq >= 200 && is_slow {
                self.prof_slow_seen = self.prof_slow_seen.saturating_add(1);
                if self.prof_slow_dumps < 32 && rate_ok {
                    self.prof_slow_dumps += 1;
                    self.prof_last_dump_cntvct = now_vct;
                    true
                } else {
                    false
                }
            } else if self.prof_base_dumps < 1 && (d_cyc >= 2_500_000 || ts_ms >= 1.8) {
                self.prof_base_dumps += 1;
                true
            } else {
                false
            };
            if !should_log {
                continue;
            }
            let tot_dr: u32 = tr.ops[..n_ops]
                .iter()
                .filter(|o| o.kind == 1)
                .map(|o| o.draws as u32)
                .sum();
            let hdr = format!(
                "[ws-prof] seq={} ts={:.2}ms cyc={:.2}ms({}MHz) gap={:.2}ms ops={}/{} dr={} fl={}{}{} cpu={:.2}ms(p={:.2} s={:.2} c={:.2}[{}K/{}x/m{}K] e={:.2} u={:.2})",
                fence_seq, ts_ms, cyc_ms, eff_mhz, gap_ms, n_ops, tr.total_ops, tot_dr,
                if is_gpu_slow { "G" } else { "-" },
                if is_cpu_slow { "C" } else { "-" },
                if is_gap_slow { "P" } else { "-" },
                cpu_tot,
                cpu_m.prep_us as f64 / 1000.0,
                cpu_m.ser_us as f64 / 1000.0,
                cpu_m.clean_us as f64 / 1000.0,
                cpu_m.clean_kb,
                cpu_m.clean_cnt,
                cpu_m.clean_top_kb,
                cpu_m.emit_us as f64 / 1000.0,
                cpu_m.sub_us as f64 / 1000.0,
            );
            self.backend.debug_log(&hdr);
            for (oi, op) in tr.ops[..n_ops].iter().enumerate() {
                let c0 = rd(op.ts_idx_start);
                let cm = rd(op.ts_idx_mid);
                let c1 = rd(op.ts_idx_end);
                let vt_ms = cm.saturating_sub(c0) as f64 / 1_400_000.0;
                let fr_ms = c1.saturating_sub(cm) as f64 / 1_400_000.0;
                let nul_pos = op.fs_name.iter().position(|&b| b == 0).unwrap_or(op.fs_name.len());
                let sh_name = core::str::from_utf8(&op.fs_name[..nul_pos]).unwrap_or("");
                let line = match op.kind {
                    1 => {
                        let lay = match op.layout {
                            3 => "TILE",
                            1 => "AFBC",
                            _ => "LIN",
                        };
                        let ld = match op.load_action { 0 => "D", 1 => "L", 2 => "C", _ => "?" };
                        let st = match op.store_action { 0 => "D", 1 => "S", 2 => "R", 3 => "SR", _ => "?" };
                        let fpk = op.draw_stats & 0xFFFu32;
                        let bl = (op.draw_stats >> 12) & 0xFFFu32;
                        let disc = (op.draw_stats >> 24) & 0xFFu32;
                        if vt_ms >= 0.05 || disc > 0 || op.fs_tls > 0 {
                            format!(
                                "[ws-prof]  #{:02} RP {}x{}(bb={}x{}) f={} {} {}/{} dr={}(fpk={},bl={},d={}) r={} tls={} fl={:x} vt={:.2} fr={:.2}ms sh={}",
                                oi, op.width, op.height, op.bbox_w, op.bbox_h, op.fmt, lay, ld, st,
                                op.draws, fpk, bl, disc, op.fs_regs, op.fs_tls, op.flags, vt_ms, fr_ms,
                                if sh_name.is_empty() { "-" } else { sh_name }
                            )
                        } else {
                            format!(
                                "[ws-prof]  #{:02} RP {}x{}(bb={}x{}) f={} {} {}/{} dr={}(fpk={},bl={}) r={} fl={:x} fr={:.2}ms sh={}",
                                oi, op.width, op.height, op.bbox_w, op.bbox_h, op.fmt, lay, ld, st,
                                op.draws, fpk, bl, op.fs_regs, op.flags, fr_ms,
                                if sh_name.is_empty() { "-" } else { sh_name }
                            )
                        }
                    }
                    2 => format!(
                        "[ws-prof]  #{:02} CS wg={}x{} lsz={} r={} t={:.2}ms sh={}",
                        oi, op.width, op.height, op.draws, op.fs_regs, fr_ms,
                        if sh_name.is_empty() { "-" } else { sh_name }
                    ),
                    3 => format!(
                        "[ws-prof]  #{:02} BLIT {}x{}(bb={}x{}) f={} lay={:x} t={:.2}ms",
                        oi, op.width, op.height, op.bbox_w, op.bbox_h, op.fmt, op.layout, fr_ms
                    ),
                    _ => continue,
                };
                self.backend.debug_log(&line);
            }
        }
    }
}

pub struct NmV2Device {
    device_id: u64,
    chip_id: u32,
    next_batch_id: AtomicU64,
    /// Highest fence value already retired in `DeviceInner` (0-lock fast-path return for `nm_v2_wait_fence`).
    #[allow(dead_code)]
    retired_fence: AtomicU64,
    /// Immutable `Tb375fcMali` `(io_connect_t, group_handle, vm_id)` for unlocked kernel calls.
    #[allow(dead_code)]
    raw_connect: u32,
    #[allow(dead_code)]
    group_handle: u32,
    #[allow(dead_code)]
    vm_id: u32,
    /// Leaf lock (always acquired AFTER `inner` if nested, never before) for lock-free-to-`inner`
    /// `nm_v2_resource_mark_cpu_written` queuing, drained at commit / CPU-read / destroy boundaries.
    pending_cpu_writes: Mutex<Vec<NmResourceToken>>,
    inner: Mutex<DeviceInner>,
}

impl NmV2Device {
    fn drain_pending_cpu_writes(&self, g: &mut DeviceInner) {
        let toks = {
            let Ok(mut pw) = self.pending_cpu_writes.lock() else {
                return;
            };
            if pw.is_empty() {
                return;
            }
            core::mem::take(&mut *pw)
        };
        for tok in toks {
            let root_tok = g.root_bo_token(tok);
            let entry = g.root_cpu_write_gen.entry(root_tok.id).or_insert(0);
            *entry = entry.wrapping_add(1);
            g.cache.mark_cpu_written(tok);
            if root_tok != tok {
                g.cache.mark_cpu_written(root_tok);
            }
        }
    }
}

pub struct NmV2CommandBatch {
    owner_device_id: u64,
    plan: Mutex<CommandPlan>,
}

fn guard_ffi<F>(f: F) -> i32
where
    F: FnOnce() -> i32,
{
    match catch_unwind(AssertUnwindSafe(f)) {
        Ok(rc) => rc,
        Err(_) => NM_V2_ERR_PANIC,
    }
}

fn token_from_raw(id: u64, generation: u32, kind: u16, flags: u16) -> NmResourceToken {
    NmResourceToken {
        id,
        generation,
        kind,
        flags,
    }
}

fn device_create_with_backend(
    #[allow(unused_mut)] mut backend: XnuMaliBackend<ActiveTransport>,
) -> Result<*mut NmV2Device, i32> {
    let limits = MemoryLimits {
        max_resident_bytes: desktop_resident_quota_bytes(),
        max_inflight_batches: DESKTOP_MAX_INFLIGHT_BATCHES,
        max_reclaimable_pool_bytes: DESKTOP_MAX_RECLAIMABLE_POOL_BYTES,
        max_bindless_descriptors: DESKTOP_MAX_BINDLESS_DESCRIPTORS,
    };
    let device_id = NEXT_DEVICE_ID.fetch_add(1, Ordering::Relaxed);
    let chip_id = backend.dev_info().gpu_id;
    let raw_connect = backend.raw_connect();
    let group_handle = backend.group_handle();
    let vm_id = backend.vm_id();

    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    let (mali_ctx, static_bo_flushed_bytes) = {
        let di = *backend.dev_info();
        let cfg = NmMaliV11ContextConfig {
            gpu_id: di.gpu_id,
            gpu_variant: 0,
            shader_present: di.shader_present,
            tiler_features: di.tiler_features,
            cs_reg_count: 96,
            unpreserved_cs_reg_count: 4,
            tiler_chunk_size: backend.tiler_chunk_size(),
            tiler_heap_ctx_va: backend.tiler_heap_ctx_va(),
            tiler_first_chunk_va: backend.tiler_first_chunk_va(),
            tls_scratch_va: backend.tls_scratch_iova(),
            tls_scratch_size: backend.tls_scratch_size(),
            static_bo_cpu: backend.static_bo_cpu_ptr(),
            static_bo_gpu_va: backend.static_bo_iova(),
            static_bo_size: backend.static_bo_size(),
            max_threads_per_core: backend.max_threads_per_core(),
            pad_cfg: 0,
        };
        let ctx = unsafe { nm_mali_v11_ctx_create(&cfg) };
        if ctx.is_null() {
            return Err(NM_V2_ERR_EMIT);
        }
        let used = unsafe { nm_mali_v11_ctx_static_bo_used(ctx) };
        backend.flush_static_bo(0, used as usize);
        (ctx, used)
    };
    #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
    let (mali_ctx, static_bo_flushed_bytes) = (core::ptr::null_mut::<NmMaliV11Context>(), 0u64);

    let registry = ResourceRegistry::new(backend.address_space_generation(), limits);
    let dev = Box::new(NmV2Device {
        device_id,
        chip_id,
        next_batch_id: AtomicU64::new(1),
        retired_fence: AtomicU64::new(0),
        raw_connect,
        group_handle,
        vm_id,
        pending_cpu_writes: Mutex::new(Vec::with_capacity(64)),
        inner: Mutex::new(DeviceInner {
            backend,
            mali_ctx,
            static_bo_flushed_bytes,
            registry,
            lifecycle: BatchLifecycleManager::new(DESKTOP_MAX_INFLIGHT_BATCHES),
            cache: CacheOwnershipTracker::default(),
            next_view_seq: 1,
            last_submitted_fence: 0,
            last_completed_fence: 0,
            start_time: std::time::Instant::now(),
            telemetry: DeviceTelemetry::default(),
            view_to_root: metal_plan::FxHashMap::default(),
            tiled_sample_counts: metal_plan::FxHashMap::default(),
            submitted_fences: BTreeMap::new(),
            pending_bo_free_retries: Vec::new(),
            pending_ex_roots: BTreeSet::new(),
            retired_freed_ex_roots: BTreeSet::new(),
            root_cpu_write_gen: metal_plan::FxHashMap::default(),
            iosurface_seeds: metal_plan::FxHashMap::default(),
            last_error: String::new(),
            plan_pool: Vec::new(),
            prepare_scratch: PrepareScratch::default(),
            prepared_vecs_pool: Vec::new(),
            lease_set_pool: Vec::new(),
            lease_expand_scratch: Vec::new(),
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_slots: [None, None],
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_base_dumps: 0,
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_slow_seen: 0,
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_slow_dumps: 0,
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_traced_frames: 0,
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_last_dump_cntvct: 0,
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            prof_last_commit_cntvct: 0,
            #[cfg(any(test, feature = "host-mock"))]
            last_frozen_batch_bytes: Vec::new(),
            #[cfg(any(test, feature = "host-mock"))]
            last_frozen_as_gen: 0,
        }),
    });
    Ok(Box::into_raw(dev))
}

/// Create a NativeMetal-on-Mali-G615 device bound to XNU `Tb375fcMali` IOUserClient.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_create(
    accelerator_port: u32,
    out_dev: *mut *mut NmV2Device,
) -> i32 {
    guard_ffi(|| {
        if out_dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_dev = core::ptr::null_mut();
        }
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let transport = {
            let _ = accelerator_port;
            match backend_xnu_mali::transport::iokit::IoKitMaliTransport::open_default() {
                Ok(t) => t,
                Err(_) => return NM_V2_ERR_BACKEND,
            }
        };
        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        let transport = {
            let _ = accelerator_port;
            backend_xnu_mali::transport::MockMaliTransport::new_tb375fc()
        };

        let backend = match XnuMaliBackend::new(transport, 1) {
            Ok(b) => b,
            Err(_) => return NM_V2_ERR_BACKEND,
        };
        match device_create_with_backend(backend) {
            Ok(ptr) => {
                unsafe {
                    *out_dev = ptr;
                }
                NM_V2_OK
            }
            Err(rc) => rc,
        }
    })
}

/// Register Mali-G615 Valhall shader metadata (from `air-to-valhall`) keyed by uploaded binary GPU VA.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_register_mali_shader_meta(
    dev: *mut NmV2Device,
    shader_gpu_va: u64,
    meta: *const c_void,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || shader_gpu_va == 0 || meta.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        {
            if g.mali_ctx.is_null() {
                return NM_V2_ERR_EMIT;
            }
            let rc = unsafe { nm_mali_v11_ctx_register_shader(g.mali_ctx, shader_gpu_va, meta) };
            if rc == 0 { NM_V2_OK } else { NM_V2_ERR_EMIT }
        }
        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        {
            let _ = &g;
            NM_V2_OK
        }
    })
}

/// Unregister Mali-G615 Valhall shader metadata when a shader binary BO is destroyed.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_unregister_mali_shader_meta(
    dev: *mut NmV2Device,
    shader_gpu_va: u64,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || shader_gpu_va == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        if !g.mali_ctx.is_null() {
            unsafe { nm_mali_v11_ctx_unregister_shader(g.mali_ctx, shader_gpu_va) };
        }
        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        let _ = &g;
        NM_V2_OK
    })
}

/// Optional diagnostic short shader name for `[ws-prof]` per-pass profiling.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_set_mali_shader_name(
    dev: *mut NmV2Device,
    shader_gpu_va: u64,
    name: *const core::ffi::c_char,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || shader_gpu_va == 0 || name.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        if !g.mali_ctx.is_null() {
            unsafe { nm_mali_v11_ctx_set_shader_name(g.mali_ctx, shader_gpu_va, name) };
        }
        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        let _ = &g;
        NM_V2_OK
    })
}

/// Write a sandbox-safe diagnostic line over TB375FC kernel CDC (`MALI_SEL_DEBUG_LOG`).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_debug_log(
    dev: *mut NmV2Device,
    msg: *const core::ffi::c_char,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || msg.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let s = unsafe { core::ffi::CStr::from_ptr(msg) }.to_string_lossy();
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        g.backend.debug_log(&s);
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_destroy(dev: *mut NmV2Device) {
    let _ = guard_ffi(|| {
        if !dev.is_null() {
            unsafe {
                drop(Box::from_raw(dev));
            }
        }
        NM_V2_OK
    });
}

/// Copies the most recent FFI diagnostic detail string for `dev` into `buf` (NUL-terminated).
/// Returns the number of bytes copied excluding NUL (0 if empty or invalid args).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_copy_last_error(
    dev: *mut NmV2Device,
    buf: *mut core::ffi::c_char,
    buf_len: u32,
) -> u32 {
    if dev.is_null() || buf.is_null() || buf_len == 0 {
        return 0;
    }
    match catch_unwind(AssertUnwindSafe(|| {
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            unsafe {
                *buf = 0;
            }
            return 0u32;
        };
        let bytes = g.last_error.as_bytes();
        let max_copy = (buf_len as usize).saturating_sub(1);
        let n = bytes.len().min(max_copy);
        unsafe {
            if n > 0 {
                core::ptr::copy_nonoverlapping(bytes.as_ptr(), buf.cast::<u8>(), n);
            }
            *buf.add(n) = 0;
        }
        n as u32
    })) {
        Ok(n) => n,
        Err(_) => 0,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_get_info(
    dev: *mut NmV2Device,
    out_info: *mut NmV2DeviceInfo,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_info.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let di = g.backend.dev_info();
        unsafe {
            *out_info = NmV2DeviceInfo {
                chip_id: if di.gpu_id != 0 { di.gpu_id } else { MALI_G615_CHIP_ID },
                gmem_bytes: 0,
                gpu_core_count: di.shader_present.count_ones().max(1),
                owned_coherent: u32::from(g.backend.is_owned_coherent())
            | (u32::from(g.backend.is_ace_lite_coherent()) << 1),
                va_start: g.backend.va_start(),
                va_size: g.backend.va_size(),
                max_bo_bytes: 1024 * 1024 * 1024,
                address_space_generation: g.backend.address_space_generation(),
            };
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_memory_stats(
    dev: *mut NmV2Device,
    out_stats: *mut NmV2MemoryStats,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_stats.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let acc = g.registry.accounting();
        unsafe {
            *out_stats = NmV2MemoryStats {
                allocated_bytes: acc.allocated_bytes,
                resident_bytes: acc.resident_bytes,
                inflight_bytes: acc.inflight_bytes,
                reclaimable_bytes: acc.reclaimable_bytes,
                retired_count: acc.retired_count,
                active_resources: acc.active_resource_count as u32,
                inflight_batches: g.lifecycle.inflight_count() as u32,
            };
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_get_telemetry(
    dev: *mut NmV2Device,
    out_snap: *mut NmV2TelemetrySnapshot,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_snap.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let acc = g.registry.accounting();
        let t = g.telemetry;
        unsafe {
            *out_snap = NmV2TelemetrySnapshot {
                gmem_pass_count: t.gmem_pass_count,
                sysmem_pass_count: t.sysmem_pass_count,
                ubwc_alloc_count: t.ubwc_alloc_count,
                linear_alloc_count: t.linear_alloc_count,
                tiled_alloc_count: t.tiled_alloc_count,
                ubwc_pass_count: t.ubwc_pass_count,
                cache_clean_calls: t.cache_clean_calls,
                cache_clean_bytes: t.cache_clean_bytes,
                cache_invalidate_calls: t.cache_invalidate_calls,
                cache_invalidate_bytes: t.cache_invalidate_bytes,
                submit_count: t.submit_count,
                completed_count: t.completed_count,
                last_submit_ns: t.last_submit_ns,
                last_complete_ns: t.last_complete_ns,
                allocated_bytes: acc.allocated_bytes,
                resident_bytes: acc.resident_bytes,
                inflight_bytes: acc.inflight_bytes,
                gmem_fused_pass_count: t.gmem_fused_pass_count,
                active_resources: acc.active_resource_count as u32,
                inflight_batches: g.lifecycle.inflight_count() as u32,
            };
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_reset_telemetry(dev: *mut NmV2Device) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        g.telemetry = DeviceTelemetry::default();
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_wait_idle(dev: *mut NmV2Device, timeout_ns: u64) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let target_fence = {
            let d = unsafe { &*dev };
            let Ok(mut g) = d.inner.lock() else {
                return NM_V2_ERR_FAULT;
            };
            g.retry_pending_bo_frees();
            if g.lifecycle.inflight_count() == 0 && g.last_completed_fence >= g.last_submitted_fence
            {
                0
            } else {
                g.last_submitted_fence
            }
        };
        if target_fence == 0 {
            return NM_V2_OK;
        }
        nm_v2_wait_fence(dev, target_fence, timeout_ns)
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_set_priority(
    dev: *mut NmV2Device,
    _foreground: u32,
    _background: u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        NM_V2_OK
    })
}

/// Immediately purges cached/retired pools (e.g. on iOS memory pressure).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_purge_pools(dev: *mut NmV2Device) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        g.poll_status_page_retire();
        g.retry_pending_bo_frees();
        g.plan_pool = Vec::new();
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_device_trim_on_pressure(
    dev: *mut NmV2Device,
    out_under_pressure: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        if !out_under_pressure.is_null() {
            unsafe {
                *out_under_pressure = 0;
            }
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        g.poll_status_page_retire();
        g.retry_pending_bo_frees();
        NM_V2_OK
    })
}

fn resource_alloc_impl(
    dev: *mut NmV2Device,
    kind: u16,
    size_bytes: u64,
    align_bytes: u32,
    pixel_format: u16,
    layout: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    host_import_addr: u64,
    gpu_access_mask: u32,
    out_gpu_access_mask: *mut u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    if dev.is_null() || out_res.is_null() || size_bytes == 0 {
        return NM_V2_ERR_INVALID_ARG;
    }
    unsafe {
        *out_res = NmV2ResourceInfo::default();
    }
    if layout != ImageLayout::Linear as u16
        && layout != ImageLayout::Tiled6_3 as u16
        && layout != ImageLayout::Ubwc4 as u16
    {
        return NM_V2_ERR_INVALID_ARG;
    }
    if layout == ImageLayout::Ubwc4 as u16 && host_import_addr != 0 {
        return NM_V2_ERR_UNSUPPORTED;
    }
    if metal_plan::is_compressed_format(pixel_format) {
        if layout == ImageLayout::Ubwc4 as u16 {
            return NM_V2_ERR_UNSUPPORTED;
        }
        if width > 0 && height > 0 {
            let min_row = metal_plan::format_tight_row_bytes(pixel_format, width);
            let block_rows = u64::from(metal_plan::format_block_rows(pixel_format, height));
            if stride_bytes == 0 || (stride_bytes & 63) != 0 || u64::from(stride_bytes) < min_row {
                return NM_V2_ERR_INVALID_ARG;
            }
            let Some(min_tight) = block_rows
                .saturating_sub(1)
                .checked_mul(u64::from(stride_bytes))
                .and_then(|v| v.checked_add(min_row))
            else {
                return NM_V2_ERR_INVALID_ARG;
            };
            if size_bytes < min_tight {
                return NM_V2_ERR_INVALID_ARG;
            }
        }
    }
    let has_import_seed = host_import_addr != 0 && (gpu_access_mask & 0x8000_0000) != 0;
    let import_seed = (gpu_access_mask >> 2) & 0x1FFF_FFFF;
    let base_access = gpu_access_mask & 3;
    let req_gpu_access = if base_access == 0 {
        3
    } else {
        base_access | 1
    };
    let import_flags = if has_import_seed {
        0x8000_0000u32
            | if (req_gpu_access & 2) != 0 { 0x4000_0000u32 } else { 0u32 }
            | import_seed
    } else {
        0u32
    };
    let req = ResourceAllocRequest {
        kind: if kind == 0 { ResourceKind::Buffer as u16 } else { kind },
        size_bytes,
        align_bytes: align_bytes.max(4096),
        layout,
        pixel_format,
        width,
        height,
        stride_bytes,
        visibility: NmVisibilityContract {
            coherency_mode: if host_import_addr != 0 {
                CoherencyMode::HostImportExplicitMaint as u32
            } else {
                CoherencyMode::OwnedCoherent as u32
            },
            cpu_access_mask: 3,
            gpu_access_mask: req_gpu_access,
            capability_flags: import_flags,
        },
        external_handle: if host_import_addr != 0 {
            Some(host_import_addr)
        } else {
            None
        },
    };
    let d = unsafe { &*dev };
    // Fast path for live XNU IOKit host imports: pin pages in kernel OUTSIDE `d.inner.lock()` so
    // background/concurrent IOSurface imports never stall `backboardd` commits!
    #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
    let preimported_host = if host_import_addr != 0 && d.raw_connect != 0 {
        let aligned_sz = size_bytes.saturating_add(4095) & !4095;
        match backend_xnu_mali::transport::iokit::import_host_bo_raw(
            d.raw_connect,
            d.vm_id,
            host_import_addr,
            aligned_sz,
            import_flags,
        ) {
            Ok(out) => Some(out),
            Err(_) => None,
        }
    } else {
        None
    };
    let (mut g, desc) = {
        let Ok(mut g) = d.inner.lock() else {
            #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
            if let Some(imp) = preimported_host {
                backend_xnu_mali::transport::iokit::destroy_bo_raw(
                    d.raw_connect, d.vm_id, imp.bo_handle, 0, 0, None, true, false,
                );
            }
            return NM_V2_ERR_FAULT;
        };
        g.last_error.clear();
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let alloc_res = if let Some(imp) = preimported_host {
            g.backend.finish_preimported_host_bo(&req, host_import_addr, imp)
        } else {
            match g.backend.allocate_or_import(&req) {
                Ok(desc) => Ok(desc),
                Err(_) => {
                    g.poll_status_page_retire();
                    g.retry_pending_bo_frees();
                    g.backend.allocate_or_import(&req)
                }
            }
        };
        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        let alloc_res = match g.backend.allocate_or_import(&req) {
            Ok(desc) => Ok(desc),
            Err(_) => {
                // Reclaim completed fences and PendingDestroy BOs before retrying.
                g.poll_status_page_retire();
                g.retry_pending_bo_frees();
                g.backend.allocate_or_import(&req)
            }
        };
        match alloc_res {
            Ok(desc) => (g, desc),
            Err(e) => {
                let is_reclaimable_oom = matches!(
                    e,
                    backend_xnu_mali::XnuMaliError::VaSpaceExhausted
                        | backend_xnu_mali::XnuMaliError::IoKitError { .. }
                );
                let should_drain = is_reclaimable_oom
                    && (g.registry.has_pending_destroy() || g.lifecycle.inflight_count() > 0)
                    && g.last_submitted_fence > 0;
                if !should_drain {
                    g.last_error = format!(
                        "allocate_or_import failed: {:?} (kind={} layout={} fmt={} {}x{} stride={} bytes={} ext={})",
                        e, req.kind, req.layout, req.pixel_format, req.width, req.height,
                        req.stride_bytes, req.size_bytes, host_import_addr != 0
                    );
                    return NM_V2_ERR_BACKEND;
                }
                let drain_fence = g.last_submitted_fence;
                drop(g);
                let wrc = nm_v2_wait_fence(dev, drain_fence, 2_000_000_000);
                if wrc == NM_V2_ERR_FAULT {
                    return NM_V2_ERR_FAULT;
                }
                let Ok(mut g2) = d.inner.lock() else {
                    return NM_V2_ERR_FAULT;
                };
                if wrc != NM_V2_OK {
                    g2.last_error = format!(
                        "deferred drain wait failed rc={} before alloc retry (fence={})",
                        wrc, drain_fence
                    );
                    return wrc;
                }
                g2.retry_pending_bo_frees();
                match g2.backend.allocate_or_import(&req) {
                    Ok(desc) => (g2, desc),
                    Err(e2) => {
                        g2.last_error = format!(
                            "allocate_or_import failed after deferred drain: {:?} (kind={} layout={} fmt={} {}x{} stride={} bytes={} ext={})",
                            e2, req.kind, req.layout, req.pixel_format, req.width, req.height,
                            req.stride_bytes, req.size_bytes, host_import_addr != 0
                        );
                        return NM_V2_ERR_BACKEND;
                    }
                }
            }
        }
    };
    g.sync_registry_generation();
    let reg_res = match g.registry.register_resource(desc, None, None) {
        Ok(tok) => Ok(tok),
        Err(metal_plan::ResourceError::QuotaExceeded(_)) => {
            g.poll_status_page_retire();
            g.retry_pending_bo_frees();
            g.registry.register_resource(desc, None, None)
        }
        Err(e) => Err(e),
    };
    if let Err(e) = reg_res {
        let acct = g.registry.accounting();
        g.last_error = format!(
            "register_resource failed: {:?} (resident={} add={} active={} ext_ios={})",
            e, acct.resident_bytes, desc.gpu_addr.size_bytes,
            acct.active_resource_count, acct.external_iosurface_count
        );
        if g.backend.free_bo(desc.token).is_err() {
            // P1 #2: Keep the mapped BO trackable & pollable via `nm_v2_resource_destroy_ex` so
            // callers retain IOSurface/host backing until kernel BO_FREE succeeds.
            g.queue_failed_bo_free(desc.token);
            g.pending_ex_roots.insert(ex_root_key(desc.token));
            unsafe {
                *out_res = NmV2ResourceInfo {
                    token_id: desc.token.id,
                    token_generation: desc.token.generation,
                    token_kind: desc.token.kind,
                    token_flags: desc.token.flags,
                    gpu_va: 0,
                    size_bytes: desc.gpu_addr.size_bytes,
                    cpu_ptr: core::ptr::null_mut(),
                    coherency_mode: desc.visibility.coherency_mode,
                    stride_bytes: desc.stride_bytes,
                };
            }
        }
        return NM_V2_ERR_PLAN;
    }
    if req.kind == ResourceKind::ExternalIoSurface as u16 && has_import_seed {
        g.iosurface_seeds.insert(desc.token.id, import_seed);
    } else if host_import_addr != 0
        && req.kind != ResourceKind::ExternalIoSurface as u16
        && (desc.visibility.capability_flags
            & native_metal_schema::visibility_flags::HOST_IMPORT_NO_BLIND_CLEAN)
            != 0
    {
        // Immutable read-only host import (`VM_PROT_WRITE == 0`): clean once before first GPU read,
        // then never blindly clean on subsequent frames.
        g.cache.mark_cpu_written(desc.token);
    }
    if layout == ImageLayout::Ubwc4 as u16 {
        // Backend initialized the 0xFF uncompressed UBWC flag plane via CPU view; mark dirty
        // so non-coherent backends clean it before first GPU access.
        g.cache.mark_cpu_written(desc.token);
        g.telemetry.ubwc_alloc_count = g.telemetry.ubwc_alloc_count.saturating_add(1);
    } else if layout == ImageLayout::Tiled6_3 as u16 {
        g.telemetry.tiled_alloc_count = g.telemetry.tiled_alloc_count.saturating_add(1);
    } else if req.kind == ResourceKind::Texture2D as u16 || pixel_format != 0 {
        g.telemetry.linear_alloc_count = g.telemetry.linear_alloc_count.saturating_add(1);
    }
    let cpu_ptr = g
        .backend
        .bo_cpu_ptr(desc.token)
        .map(|p| p.cast::<c_void>())
        .unwrap_or(core::ptr::null_mut());
    if !out_gpu_access_mask.is_null() {
        let mut out_mask = desc.visibility.gpu_access_mask & 3;
        if (desc.visibility.capability_flags & 0x8000_0000) != 0 {
            out_mask |= 4;
        }
        unsafe {
            *out_gpu_access_mask = out_mask;
        }
    }
    unsafe {
        *out_res = NmV2ResourceInfo {
            token_id: desc.token.id,
            token_generation: desc.token.generation,
            token_kind: desc.token.kind,
            token_flags: desc.token.flags,
            gpu_va: desc.gpu_addr.va,
            size_bytes: desc.gpu_addr.size_bytes,
            cpu_ptr,
            coherency_mode: desc.visibility.coherency_mode,
            stride_bytes: desc.stride_bytes,
        };
    }
    NM_V2_OK
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_alloc(
    dev: *mut NmV2Device,
    kind: u16,
    size_bytes: u64,
    align_bytes: u32,
    pixel_format: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    host_import_addr: u64,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        resource_alloc_impl(
            dev,
            kind,
            size_bytes,
            align_bytes,
            pixel_format,
            ImageLayout::Linear as u16,
            width,
            height,
            stride_bytes,
            host_import_addr,
            3,
            core::ptr::null_mut(),
            out_res,
        )
    })
}

/// Phase 3 Layer 3: Allocate a GPU resource with explicit A740 image layout (`NM_LAYOUT_LINEAR`
/// or `NM_LAYOUT_UBWC_4`). UBWC 4.0 is strictly restricted to owned (non-external) surfaces.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_alloc_with_layout(
    dev: *mut NmV2Device,
    kind: u16,
    size_bytes: u64,
    align_bytes: u32,
    pixel_format: u16,
    layout: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    host_import_addr: u64,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        resource_alloc_impl(
            dev,
            kind,
            size_bytes,
            align_bytes,
            pixel_format,
            layout,
            width,
            height,
            stride_bytes,
            host_import_addr,
            3,
            core::ptr::null_mut(),
            out_res,
        )
    })
}

/// Phase 5 120 Hz (`import ro`): Allocate or import a GPU resource with explicit `gpu_access_mask`
/// (`1` = GPU read-only -> `BO_MAP(READ)` hardware I/O coherent `import ro`, `3` = read/write)
/// and optional `out_gpu_access_mask` reporting the effective mapped permissions (including any
/// `RO -> RW` same-process `aliasClass` fallback).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_alloc_ex(
    dev: *mut NmV2Device,
    kind: u16,
    size_bytes: u64,
    align_bytes: u32,
    pixel_format: u16,
    layout: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    host_import_addr: u64,
    gpu_access_mask: u32,
    out_gpu_access_mask: *mut u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        resource_alloc_impl(
            dev,
            kind,
            size_bytes,
            align_bytes,
            pixel_format,
            layout,
            width,
            height,
            stride_bytes,
            host_import_addr,
            gpu_access_mask,
            out_gpu_access_mask,
            out_res,
        )
    })
}

fn resource_create_view_impl(
    dev: *mut NmV2Device,
    parent_id: u64,
    parent_gen: u32,
    parent_kind: u16,
    parent_flags: u16,
    view_kind: u16,
    view_layout: u16,
    byte_offset: u64,
    view_size_bytes: u64,
    pixel_format: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    if dev.is_null() || out_res.is_null() || parent_id == 0 || view_size_bytes == 0 {
        return NM_V2_ERR_INVALID_ARG;
    }
    if view_layout != ImageLayout::Linear as u16
        && view_layout != ImageLayout::Tiled6_3 as u16
        && view_layout != ImageLayout::Ubwc4 as u16
    {
        return NM_V2_ERR_INVALID_ARG;
    }
    let d = unsafe { &*dev };
    let Ok(mut g) = d.inner.lock() else {
        return NM_V2_ERR_FAULT;
    };
    g.last_error.clear();
    let parent_tok = token_from_raw(parent_id, parent_gen, parent_kind, parent_flags);
    let parent_desc = match g.registry.get_live(parent_tok) {
        Ok(r) => r.descriptor,
        Err(e) => {
            g.last_error = format!("view parent not live: {:?} (parent_id={})", e, parent_id);
            return NM_V2_ERR_PLAN;
        }
    };
    if parent_desc.gpu_addr.address_space_generation != g.backend.address_space_generation() {
        g.last_error = format!(
            "view parent stale address_space_generation={} current={}",
            parent_desc.gpu_addr.address_space_generation,
            g.backend.address_space_generation()
        );
        return NM_V2_ERR_FAULT;
    }
    // Contract 7: UBWC_4 parents only allow full-surface same-layout views (format/swizzle
    // reinterpret); TILE6_3 parents allow full-surface views OR level-0 slice views aligned to
    // the A740 macrotile `layer_size` (e.g. RenderBox/QuartzCore multi-slice Stencil8/D32S8).
    // Linear or arbitrary sub-range views over tiled/UBWC backing are strictly rejected.
    if parent_desc.layout == ImageLayout::Ubwc4 as u16
        || parent_desc.layout == ImageLayout::Tiled6_3 as u16
    {
        let parent_blk = metal_plan::format_block_info(parent_desc.pixel_format);
        let view_blk = metal_plan::format_block_info(pixel_format);
        let parent_samples = g
            .tiled_sample_counts
            .get(&parent_desc.token.id)
            .copied()
            .unwrap_or(1u32);
        let full_surface_ok = byte_offset == 0 && view_size_bytes == parent_desc.gpu_addr.size_bytes;
        let tiled63_slice_ok = parent_desc.layout == ImageLayout::Tiled6_3 as u16
            && view_size_bytes > 0
            && (byte_offset & 4095) == 0
            && metal_plan::compute_tiled63_layout(
                width,
                height,
                parent_desc.pixel_format,
                parent_samples,
                1,
            )
            .is_some_and(|t| {
                let ls = u64::from(t.layer_size);
                t.pixel_pitch == parent_desc.stride_bytes
                    && ls > 0
                    && (byte_offset % ls) == 0
                    && view_size_bytes >= ls
                    && (view_size_bytes % ls) == 0
            });
        let d32fs8_plane_ok = parent_desc.layout == ImageLayout::Tiled6_3 as u16
            && parent_desc.pixel_format == PixelFormat::Depth32FloatStencil8 as u16
            && (pixel_format == PixelFormat::Stencil8 as u16
                || pixel_format == PixelFormat::Depth32Float as u16)
            && width == parent_desc.width
            && height == parent_desc.height
            && (byte_offset & 4095) == 0
            && view_size_bytes > 0
            && metal_plan::compute_tiled63_layout(
                width,
                height,
                pixel_format,
                parent_samples,
                1,
            )
            .is_some_and(|p| p.pixel_pitch == stride_bytes && view_size_bytes >= u64::from(p.layer_size));
        let mali_mip_view_ok = g.backend.backend_kind() == BackendKind::XnuMali
            && view_layout == parent_desc.layout
            && width > 0
            && height > 0
            && width <= parent_desc.width
            && height <= parent_desc.height
            && view_size_bytes > 0
            && parent_blk.2 > 0
            && view_blk == parent_blk
            && ((parent_desc.layout == ImageLayout::Tiled6_3 as u16 && (byte_offset & 63) == 0)
                || (parent_desc.layout == ImageLayout::Ubwc4 as u16 && (byte_offset & 4095) == 0));
        if view_layout != parent_desc.layout
            || (!d32fs8_plane_ok
                && !mali_mip_view_ok
                && ((!full_surface_ok && !tiled63_slice_ok)
                    || width != parent_desc.width
                    || height != parent_desc.height
                    || stride_bytes != parent_desc.stride_bytes
                    || parent_blk.2 == 0
                    || view_blk != parent_blk))
        {
            g.last_error = format!(
                "tiled/ubwc view mismatch parent_layout={} view_layout={} off={} sz={}/{} {}x{} vs {}x{} stride={}/{} blk={:?}/{:?}",
                parent_desc.layout, view_layout, byte_offset, view_size_bytes, parent_desc.gpu_addr.size_bytes,
                width, height, parent_desc.width, parent_desc.height, stride_bytes, parent_desc.stride_bytes,
                view_blk, parent_blk
            );
            return NM_V2_ERR_UNSUPPORTED;
        }
    } else if view_layout != ImageLayout::Linear as u16 {
        g.last_error = format!("linear parent cannot create non-linear view layout={}", view_layout);
        return NM_V2_ERR_UNSUPPORTED;
    } else if metal_plan::is_compressed_format(pixel_format) && width > 0 && height > 0 {
        let min_row = metal_plan::format_tight_row_bytes(pixel_format, width);
        let block_rows = u64::from(metal_plan::format_block_rows(pixel_format, height));
        if stride_bytes == 0 || (stride_bytes & 63) != 0 || u64::from(stride_bytes) < min_row {
            g.last_error = format!(
                "compressed linear view invalid block stride={} min_row={} ({}x{} fmt={})",
                stride_bytes, min_row, width, height, pixel_format
            );
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(min_tight) = block_rows
            .saturating_sub(1)
            .checked_mul(u64::from(stride_bytes))
            .and_then(|v| v.checked_add(min_row))
        else {
            return NM_V2_ERR_INVALID_ARG;
        };
        if view_size_bytes < min_tight {
            g.last_error = format!(
                "compressed linear view undersized sz={} min_tight={} ({}x{} stride={} fmt={})",
                view_size_bytes, min_tight, width, height, stride_bytes, pixel_format
            );
            return NM_V2_ERR_INVALID_ARG;
        }
    }
    let Some(end_off) = byte_offset.checked_add(view_size_bytes) else {
        g.last_error = format!("view offset overflow off={} sz={}", byte_offset, view_size_bytes);
        return NM_V2_ERR_INVALID_ARG;
    };
    if end_off > parent_desc.gpu_addr.size_bytes {
        g.last_error = format!(
            "view out of bounds off={} sz={} parent_sz={}",
            byte_offset, view_size_bytes, parent_desc.gpu_addr.size_bytes
        );
        return NM_V2_ERR_INVALID_ARG;
    }
    let Some(view_va) = parent_desc.gpu_addr.va.checked_add(byte_offset) else {
        return NM_V2_ERR_INVALID_ARG;
    };
    let root_tok = g.root_bo_token(parent_tok);
    let Some(root_desc) = g.backend.bo_descriptor(root_tok) else {
        g.last_error = format!("view root BO unavailable (root_id={})", root_tok.id);
        return NM_V2_ERR_PLAN;
    };
    let root_va = root_desc.gpu_addr.va;
    let Some(total_off_u64) = view_va.checked_sub(root_va) else {
        g.last_error = format!("view VA below root VA (view_va={} root_va={})", view_va, root_va);
        return NM_V2_ERR_PLAN;
    };
    let root_cpu_ptr = g
        .backend
        .bo_cpu_ptr(root_tok)
        .map(|p| {
            let sz = root_desc.gpu_addr.size_bytes as usize;
            let total_off = total_off_u64 as usize;
            if (total_off as u64) == total_off_u64
                && total_off.saturating_add(view_size_bytes as usize) <= sz
            {
                unsafe { p.add(total_off).cast::<c_void>() }
            } else {
                core::ptr::null_mut()
            }
        })
        .unwrap_or(core::ptr::null_mut());

    let seq = g.next_view_seq;
    g.next_view_seq += 1;
    let view_tok = NmResourceToken {
        id: VIEW_TOKEN_TAG | seq,
        generation: parent_desc.token.generation,
        kind: if view_kind == 0 {
            ResourceKind::Texture2D as u16
        } else {
            view_kind
        },
        flags: 0,
    };
    let view_align = 1u32 << view_va.trailing_zeros().min(12);
    let view_desc = NmResourceDescriptor {
        token: view_tok,
        gpu_addr: NmGpuAddress {
            va: view_va,
            address_space_generation: parent_desc.gpu_addr.address_space_generation,
            size_bytes: view_size_bytes,
            align_bytes: view_align,
            flags: 0,
        },
        visibility: parent_desc.visibility,
        layout: view_layout,
        pixel_format,
        width,
        height,
        stride_bytes,
    };
    // Sub-range mip/slice/buffer views on non-UBWC parents retain their exact `(offset, size)`
    // byte range in `ResourceRegistry` / `HazardTracker` so disjoint mip-chain/slice passes
    // (Hi-Z pyramid, Bloom, FSR2 mip downsamples) never trigger false whole-texture WFI barriers.
    let sub_range = if (parent_desc.layout != ImageLayout::Ubwc4 as u16
        || g.backend.backend_kind() == BackendKind::XnuMali)
        && view_size_bytes > 0
        && view_size_bytes < parent_desc.gpu_addr.size_bytes
    {
        Some(metal_plan::HeapSubRange {
            heap_token: root_tok,
            offset: byte_offset,
            size: view_size_bytes,
        })
    } else {
        None
    };
    if g.registry
        .register_resource(view_desc, Some(parent_tok), sub_range)
        .is_err()
    {
        return NM_V2_ERR_PLAN;
    }
    g.view_to_root.insert(view_tok.id, root_tok);
    if let Some(&parent_samples) = g.tiled_sample_counts.get(&parent_desc.token.id) {
        g.tiled_sample_counts.insert(view_tok.id, parent_samples);
    }
    unsafe {
        *out_res = NmV2ResourceInfo {
            token_id: view_tok.id,
            token_generation: view_tok.generation,
            token_kind: view_tok.kind,
            token_flags: view_tok.flags,
            gpu_va: view_desc.gpu_addr.va,
            size_bytes: view_desc.gpu_addr.size_bytes,
            cpu_ptr: root_cpu_ptr,
            coherency_mode: view_desc.visibility.coherency_mode,
            stride_bytes: view_desc.stride_bytes,
        };
    }
    NM_V2_OK
}

/// Creates a zero-copy aliased resource view (e.g. buffer-backed texture or multi-plane
/// IOSurface plane view) sharing the parent BO's GPU VA + CPU pointer + `metal-plan` leases (#179.4).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_create_view(
    dev: *mut NmV2Device,
    parent_id: u64,
    parent_gen: u32,
    parent_kind: u16,
    parent_flags: u16,
    view_kind: u16,
    byte_offset: u64,
    view_size_bytes: u64,
    pixel_format: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        resource_create_view_impl(
            dev,
            parent_id,
            parent_gen,
            parent_kind,
            parent_flags,
            view_kind,
            ImageLayout::Linear as u16,
            byte_offset,
            view_size_bytes,
            pixel_format,
            width,
            height,
            stride_bytes,
            out_res,
        )
    })
}

/// Phase 3 Layer 6: Creates a zero-copy texture view with explicit layout preservation
/// (enabling sRGB/swizzle views over UBWC_4 / TILE6_3 surfaces as well as Linear mip/slice views).
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_resource_create_view_with_layout(
    dev: *mut NmV2Device,
    parent_id: u64,
    parent_gen: u32,
    parent_kind: u16,
    parent_flags: u16,
    view_kind: u16,
    view_layout: u16,
    byte_offset: u64,
    view_size_bytes: u64,
    pixel_format: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        resource_create_view_impl(
            dev,
            parent_id,
            parent_gen,
            parent_kind,
            parent_flags,
            view_kind,
            view_layout,
            byte_offset,
            view_size_bytes,
            pixel_format,
            width,
            height,
            stride_bytes,
            out_res,
        )
    })
}

/// Phase 3 Layer 6: Sub-allocates a Buffer or Texture inside an `MTLHeap` BO with full
/// `metal-plan` `HeapSubRange` overlap aliasing barrier tracking and parent heap keep-alive.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_resource_alloc_in_heap(
    dev: *mut NmV2Device,
    heap_id: u64,
    heap_gen: u32,
    heap_kind: u16,
    heap_flags: u16,
    res_kind: u16,
    byte_offset: u64,
    size_bytes: u64,
    align_bytes: u32,
    pixel_format: u16,
    layout: u16,
    width: u32,
    height: u32,
    stride_bytes: u32,
    out_res: *mut NmV2ResourceInfo,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_res.is_null() || heap_id == 0 || size_bytes == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let img_layout = if layout == ImageLayout::Linear as u16 {
            ImageLayout::Linear
        } else if layout == ImageLayout::Tiled6_3 as u16 {
            ImageLayout::Tiled6_3
        } else {
            // Contract 7: UBWC_4 sub-range aliasing inside a heap is unsafe without explicit
            // flag-plane resets; require Linear or TILE6_3 inside MTLHeap.
            return NM_V2_ERR_UNSUPPORTED;
        };
        let eff_align = if img_layout == ImageLayout::Tiled6_3 {
            align_bytes.max(4096)
        } else {
            align_bytes.max(64)
        };
        if !eff_align.is_power_of_two() || (byte_offset % u64::from(eff_align)) != 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        if metal_plan::is_compressed_format(pixel_format) && width > 0 && height > 0 {
            let min_row = metal_plan::format_tight_row_bytes(pixel_format, width);
            let block_rows = u64::from(metal_plan::format_block_rows(pixel_format, height));
            if stride_bytes == 0 || (stride_bytes & 63) != 0 || u64::from(stride_bytes) < min_row {
                return NM_V2_ERR_INVALID_ARG;
            }
            let Some(min_tight) = block_rows
                .saturating_sub(1)
                .checked_mul(u64::from(stride_bytes))
                .and_then(|v| v.checked_add(min_row))
            else {
                return NM_V2_ERR_INVALID_ARG;
            };
            if size_bytes < min_tight {
                return NM_V2_ERR_INVALID_ARG;
            }
            if img_layout == ImageLayout::Tiled6_3 {
                let Some(t) = metal_plan::compute_tiled63_layout(width, height, pixel_format, 1, 1)
                else {
                    return NM_V2_ERR_UNSUPPORTED;
                };
                if stride_bytes < t.pixel_pitch
                    || (stride_bytes % t.pitch_align_bytes) != 0
                    || size_bytes < t.total_bo_bytes
                {
                    return NM_V2_ERR_INVALID_ARG;
                }
            }
        }

        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let heap_tok = token_from_raw(heap_id, heap_gen, heap_kind, heap_flags);
        let heap_desc = match g.registry.get_live(heap_tok) {
            Ok(r) => r.descriptor,
            Err(_) => return NM_V2_ERR_PLAN,
        };
        let Some(sub_va) = heap_desc.gpu_addr.va.checked_add(byte_offset) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let Some(end_off) = byte_offset.checked_add(size_bytes) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        if end_off > heap_desc.gpu_addr.size_bytes {
            return NM_V2_ERR_INVALID_ARG;
        }

        let seq = g.next_view_seq;
        g.next_view_seq += 1;
        let sub_tok = NmResourceToken {
            id: VIEW_TOKEN_TAG | seq,
            generation: heap_desc.token.generation,
            kind: if res_kind == 0 {
                ResourceKind::Buffer as u16
            } else {
                res_kind
            },
            flags: 0,
        };
        if g.registry
            .create_heap_subresource(
                heap_tok,
                sub_tok,
                byte_offset,
                size_bytes,
                eff_align,
                img_layout,
                pixel_format,
                width,
                height,
                stride_bytes,
            )
            .is_err()
        {
            return NM_V2_ERR_PLAN;
        }

        let root_tok = g.root_bo_token(heap_tok);
        let root_desc_opt = g.backend.bo_descriptor(root_tok);
        let sub_cpu_ptr = g
            .backend
            .bo_cpu_ptr(root_tok)
            .map(|p| {
                let (root_va, sz) = root_desc_opt
                    .map(|d| (d.gpu_addr.va, d.gpu_addr.size_bytes as usize))
                    .unwrap_or((sub_va, 0));
                let total_off = sub_va.saturating_sub(root_va) as usize;
                if total_off.saturating_add(size_bytes as usize) <= sz {
                    unsafe { p.add(total_off).cast::<c_void>() }
                } else {
                    core::ptr::null_mut()
                }
            })
            .unwrap_or(core::ptr::null_mut());
        g.view_to_root.insert(sub_tok.id, root_tok);

        unsafe {
            *out_res = NmV2ResourceInfo {
                token_id: sub_tok.id,
                token_generation: sub_tok.generation,
                token_kind: sub_tok.kind,
                token_flags: sub_tok.flags,
                gpu_va: sub_va,
                size_bytes,
                cpu_ptr: sub_cpu_ptr,
                coherency_mode: heap_desc.visibility.coherency_mode,
                stride_bytes,
            };
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_make_aliasable(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        match g.registry.mark_aliasable(tok) {
            Ok(_) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_is_aliasable(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
    out_aliasable: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_aliasable.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        match g.registry.is_aliasable(tok) {
            Ok(a) => {
                unsafe {
                    *out_aliasable = u32::from(a);
                }
                NM_V2_OK
            }
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_set_sample_count(
    dev: *mut NmV2Device,
    token_id: u64,
    sample_count: u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 || !matches!(sample_count, 1 | 2 | 4) {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        if sample_count > 1 {
            g.tiled_sample_counts.insert(token_id, sample_count);
        } else {
            g.tiled_sample_counts.remove(&token_id);
        }
        NM_V2_OK
    })
}

fn resource_destroy_impl(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
    track_ex_status: bool,
) -> (i32, u32) {
    if dev.is_null() || token_id == 0 {
        return (NM_V2_ERR_INVALID_ARG, NM_V2_DESTROY_FAILED);
    }
    let d = unsafe { &*dev };
    let Ok(mut g) = d.inner.lock() else {
        return (NM_V2_ERR_FAULT, NM_V2_DESTROY_FAILED);
    };
    d.drain_pending_cpu_writes(&mut g);
    let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
    let key = ex_root_key(tok);
    let is_view = g.is_view_token(token_id);

    // Proactively retire GPU-completed fences via 0-trap status page so destroyed BOs are
    // unwired/freed immediately rather than accumulating as PendingDestroy zombies.
    g.poll_status_page_retire();

    // 1. If a previous kernel BO_FREE failed for this exact token, retry `free_bo()` directly.
    if let Some(pos) = g.pending_bo_free_retries.iter().position(|t| *t == tok) {
        if g.backend.free_bo(tok).is_ok() {
            g.pending_bo_free_retries.remove(pos);
            g.tiled_sample_counts.remove(&token_id);
            g.root_cpu_write_gen.remove(&token_id);
            g.iosurface_seeds.remove(&token_id);
            g.cache.remove(tok);
            if track_ex_status {
                g.pending_ex_roots.remove(&key);
                g.retired_freed_ex_roots.remove(&key);
            } else if g.pending_ex_roots.remove(&key) {
                // P2 #3: Legacy destroy succeeded on retry -> preserve receipt for any `_ex` waiter!
                g.retired_freed_ex_roots.insert(key);
            }
            return (NM_V2_OK, NM_V2_DESTROY_FREED);
        }
        if track_ex_status {
            g.pending_ex_roots.insert(key);
        }
        return (NM_V2_ERR_BACKEND, NM_V2_DESTROY_FAILED);
    }

    // 2. If this exact root token was previously deferred/failed via `nm_v2_resource_destroy_ex`
    //    and its kernel `BO_FREE` subsequently succeeded on retire/retry, confirm FREED once!
    if track_ex_status && g.retired_freed_ex_roots.remove(&key) {
        return (NM_V2_OK, NM_V2_DESTROY_FREED);
    }

    match g.registry.request_destroy(tok) {
        Ok(true) => {
            // Zero active GPU leases -> immediately safe to retire!
            // Views never free the parent's kernel BO.
            if is_view {
                if track_ex_status {
                    g.pending_ex_roots.remove(&key);
                    g.retired_freed_ex_roots.remove(&key);
                } else if g.pending_ex_roots.remove(&key) {
                    g.retired_freed_ex_roots.insert(key);
                }
                g.view_to_root.remove(&token_id);
                g.tiled_sample_counts.remove(&token_id);
                g.cache.remove(tok);
                (NM_V2_OK, NM_V2_DESTROY_FREED)
            } else {
                match g.backend.detach_bo_for_free(tok) {
                    Err(_) => {
                        // C2-P0.4: Retain token in retry queue and propagate kernel BO_FREE failure.
                        g.queue_failed_bo_free(tok);
                        if track_ex_status {
                            g.pending_ex_roots.insert(key);
                        }
                        (NM_V2_ERR_BACKEND, NM_V2_DESTROY_FAILED)
                    }
                    Ok(detached_opt) => {
                        if track_ex_status {
                            g.pending_ex_roots.remove(&key);
                            g.retired_freed_ex_roots.remove(&key);
                        } else if g.pending_ex_roots.remove(&key) {
                            g.retired_freed_ex_roots.insert(key);
                        }
                        g.tiled_sample_counts.remove(&token_id);
                        g.root_cpu_write_gen.remove(&token_id);
                        g.iosurface_seeds.remove(&token_id);
                        g.cache.remove(tok);
                        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
                        if let Some(detached) = detached_opt {
                            drop(g);
                            backend_xnu_mali::transport::iokit::destroy_bo_raw(
                                d.raw_connect,
                                d.vm_id,
                                detached.handle,
                                detached.iova,
                                detached.size_bytes,
                                detached.cpu_ptr,
                                detached.is_imported,
                                detached.owned_anon_mmap,
                            );
                            if let Ok(mut g2) = d.inner.lock() {
                                g2.backend.release_detached_bo_iova(detached);
                            }
                            return (NM_V2_OK, NM_V2_DESTROY_FREED);
                        }
                        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
                        let _ = detached_opt;
                        (NM_V2_OK, NM_V2_DESTROY_FREED)
                    }
                }
            }
        }
        Ok(false) => {
            // Deferred until GPU completion retires its active leases.
            if track_ex_status {
                g.pending_ex_roots.insert(key);
            }
            (NM_V2_OK, NM_V2_DESTROY_PENDING)
        }
        Err(_) => {
            // If a prior `BO_FREE` left the BO in the backend without a retry record, retry now.
            if !is_view && g.backend.bo_descriptor(tok).is_some() {
                if g.backend.free_bo(tok).is_ok() {
                    if track_ex_status {
                        g.pending_ex_roots.remove(&key);
                        g.retired_freed_ex_roots.remove(&key);
                    } else if g.pending_ex_roots.remove(&key) {
                        g.retired_freed_ex_roots.insert(key);
                    }
                    g.tiled_sample_counts.remove(&token_id);
                    g.root_cpu_write_gen.remove(&token_id);
                    g.iosurface_seeds.remove(&token_id);
                    g.cache.remove(tok);
                    return (NM_V2_OK, NM_V2_DESTROY_FREED);
                }
                g.queue_failed_bo_free(tok);
                if track_ex_status {
                    g.pending_ex_roots.insert(key);
                }
                return (NM_V2_ERR_BACKEND, NM_V2_DESTROY_FAILED);
            }
            (NM_V2_ERR_PLAN, NM_V2_DESTROY_FAILED)
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_destroy(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        let (rc, _) = resource_destroy_impl(
            dev,
            token_id,
            token_generation,
            token_kind,
            token_flags,
            false,
        );
        rc
    })
}

/// Phase 5 P0: Destroy a root BO resource (or poll/retry a deferred/failed root BO destroy) with
/// explicit physical retirement receipt via non-null `out_status`:
/// - `NM_V2_DESTROY_FREED (0)`: kernel `BO_FREE` confirmed succeeded (pages unwired & unmapped).
/// - `NM_V2_DESTROY_PENDING (1)`: deferred in `metal-plan` due to active GPU lease (BO still mapped).
/// - `NM_V2_DESTROY_FAILED (2)`: kernel `BO_FREE` failed or token invalid (BO still retained for retry).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_destroy_ex(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
    out_status: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if out_status.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_status = NM_V2_DESTROY_FAILED;
        }
        let (rc, status) = resource_destroy_impl(
            dev,
            token_id,
            token_generation,
            token_kind,
            token_flags,
            true,
        );
        unsafe {
            *out_status = status;
        }
        rc
    })
}

/// 0-trap reuse gate for `nm04a` bounded `64K..2M` owned BO pool:
/// Polls the coherent status page to retire completed batches, then sets `*out_reusable = 1`
/// strictly iff `token` is a live non-view owned BO on the current `address_space_generation`
/// with `active_leases == 0` and no pending destroy/BO_FREE retry.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_try_retire_for_reuse(
    dev: *mut NmV2Device,
    token_id: u64,
    token_gen: u32,
    token_kind: u16,
    token_flags: u16,
    out_reusable: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_reusable.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_reusable = 0;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        g.poll_status_page_retire();
        if g.is_view_token(token_id) {
            return NM_V2_OK;
        }
        let tok = token_from_raw(token_id, token_gen, token_kind, token_flags);
        if g.pending_bo_free_retries.iter().any(|t| *t == tok) {
            return NM_V2_OK;
        }
        let cur_gen = g.backend.address_space_generation();
        let reusable = match g.registry.get_live(tok) {
            Ok(entry) => {
                entry.descriptor.gpu_addr.address_space_generation == cur_gen
                    && entry.active_leases == 0
                    && entry.state == metal_plan::ResourceLifecycleState::Live
            }
            Err(_) => false,
        };
        unsafe {
            *out_reusable = u32::from(reusable);
        }
        NM_V2_OK
    })
}

/// Mali-G615 Valhall does not use Adreno CP_SET_DRAW_STATE blobs; return 0 written dwords cleanly.
#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_compile_pso_draw_state(
    dev: *mut NmV2Device,
    desc: *const NmV2RenderPipelineDesc,
    _mrt_ext: *const NmV2RenderPipelineMrtExt,
    _linkage_ext: *const NmV2RenderPipelineLinkageExt,
    _ext2: *const NmV2RenderPipelineExt2,
    out_dwords: *mut u32,
    max_dwords: u32,
    out_written_dwords: *mut u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null()
            || desc.is_null()
            || out_dwords.is_null()
            || max_dwords == 0
            || out_written_dwords.is_null()
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_written_dwords = 0;
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_reset_ubwc_flags(
    dev: *mut NmV2Device,
    token_id: u64,
    _token_gen: u32,
    _token_kind: u16,
    _token_flags: u16,
    width: u32,
    height: u32,
    _pixel_format: u16,
    _sample_count: u32,
    _stride_bytes: u32,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 || width == 0 || height == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_mark_cpu_written(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut pw) = d.pending_cpu_writes.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        pw.push(tok);
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn nm_v2_resources_mark_cpu_written_batch(
    dev: *mut NmV2Device,
    infos: *const NmV2ResourceInfo,
    count: usize,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        if count == 0 {
            return NM_V2_OK;
        }
        if infos.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut pw) = d.pending_cpu_writes.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let slice = unsafe { std::slice::from_raw_parts(infos, count) };
        pw.reserve(count);
        for info in slice {
            if info.token_id != 0 {
                let tok = token_from_raw(
                    info.token_id,
                    info.token_generation,
                    info.token_kind,
                    info.token_flags,
                );
                pw.push(tok);
            }
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_prepare_cpu_read(
    dev: *mut NmV2Device,
    token_id: u64,
    token_generation: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        d.drain_pending_cpu_writes(&mut g);
        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        let desc = match g.registry.get_live(tok) {
            Ok(r) => r.descriptor,
            Err(_) => return NM_V2_ERR_PLAN,
        };
        let root_tok = g.root_bo_token(tok);
        let tok_inv = g.cache.prepare_for_cpu_read(&desc) == CacheAction::MakeCpuVisible(tok);
        let root_inv = if root_tok != tok {
            let root_desc = g.registry.get_live(root_tok).ok().map(|m| m.descriptor);
            root_desc.is_some_and(|rd| {
                g.cache.prepare_for_cpu_read(&rd) == CacheAction::MakeCpuVisible(root_tok)
            })
        } else {
            false
        };
        if tok_inv || root_inv {
            if g.backend.make_cpu_visible(root_tok).is_err() {
                return NM_V2_ERR_BACKEND;
            }
            g.telemetry.cache_invalidate_calls =
                g.telemetry.cache_invalidate_calls.saturating_add(1);
            g.telemetry.cache_invalidate_bytes = g
                .telemetry
                .cache_invalidate_bytes
                .saturating_add(desc.gpu_addr.size_bytes);
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_create(
    dev: *mut NmV2Device,
    out_batch: *mut *mut NmV2CommandBatch,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_batch = core::ptr::null_mut();
        }
        let d = unsafe { &*dev };
        let bid = d.next_batch_id.fetch_add(1, Ordering::Relaxed);
        let plan = {
            let Ok(mut g) = d.inner.lock() else {
                return NM_V2_ERR_FAULT;
            };
            g.checkout_plan(bid)
        };
        let batch = Box::new(NmV2CommandBatch {
            owner_device_id: d.device_id,
            plan: Mutex::new(plan),
        });
        unsafe {
            *out_batch = Box::into_raw(batch);
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_destroy(batch: *mut NmV2CommandBatch) {
    let _ = guard_ffi(|| {
        if !batch.is_null() {
            unsafe {
                drop(Box::from_raw(batch));
            }
        }
        NM_V2_OK
    });
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_blit_fill_buffer(
    batch: *mut NmV2CommandBatch,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    dst_offset: u64,
    size_bytes: u64,
    fill_dword: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.blit_fill_buffer(
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            dst_offset,
            size_bytes,
            fill_dword,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_blit_copy_buffer(
    batch: *mut NmV2CommandBatch,
    src_id: u64,
    src_gen: u32,
    src_kind: u16,
    src_flags: u16,
    src_offset: u64,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    dst_offset: u64,
    size_bytes: u64,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || src_id == 0 || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.blit_copy_buffer(
            token_from_raw(src_id, src_gen, src_kind, src_flags),
            src_offset,
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            dst_offset,
            size_bytes,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_blit_copy_texture(
    batch: *mut NmV2CommandBatch,
    src_id: u64,
    src_gen: u32,
    src_kind: u16,
    src_flags: u16,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    width: u32,
    height: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || src_id == 0 || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.blit_copy_texture(
            token_from_raw(src_id, src_gen, src_kind, src_flags),
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            width,
            height,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_blit_resolve_afbc_shadow(
    batch: *mut NmV2CommandBatch,
    src_id: u64,
    src_gen: u32,
    src_kind: u16,
    src_flags: u16,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    width: u32,
    height: u32,
    dirty_clip: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || src_id == 0 || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.blit_copy_texture_ex(
            token_from_raw(src_id, src_gen, src_kind, src_flags),
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            width,
            height,
            dirty_clip != 0,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_bind_compute_pipeline(
    batch: *mut NmV2CommandBatch,
    shader_id: u64,
    shader_gen: u32,
    shader_kind: u16,
    shader_flags: u16,
    shader_offset: u64,
    constlen_vec4s: u32,
    full_regs: u32,
    half_regs: u32,
    branchstack: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || shader_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.bind_compute_pipeline(
            token_from_raw(shader_id, shader_gen, shader_kind, shader_flags),
            shader_offset,
            constlen_vec4s,
            full_regs,
            half_regs,
            branchstack,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_dispatch_compute(
    batch: *mut NmV2CommandBatch,
    gx: u32,
    gy: u32,
    gz: u32,
    lx: u32,
    ly: u32,
    lz: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
) -> i32 {
    nm_v2_batch_dispatch_compute_ex(
        batch,
        gx,
        gy,
        gz,
        lx,
        ly,
        lz,
        bound_token_ids,
        bound_token_gens,
        bound_token_kinds,
        bound_offsets,
        bound_slots,
        std::ptr::null(),
        bound_count,
        push_consts,
        push_const_bytes,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_dispatch_compute_ex(
    batch: *mut NmV2CommandBatch,
    gx: u32,
    gy: u32,
    gz: u32,
    lx: u32,
    ly: u32,
    lz: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_is_write: *const u8,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
) -> i32 {
    nm_v2_batch_dispatch_compute_unaligned_ex(
        batch,
        gx,
        gy,
        gz,
        lx,
        ly,
        lz,
        0,
        0,
        0,
        bound_token_ids,
        bound_token_gens,
        bound_token_kinds,
        bound_offsets,
        bound_slots,
        bound_is_write,
        bound_count,
        push_consts,
        push_const_bytes,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_dispatch_compute_unaligned_ex(
    batch: *mut NmV2CommandBatch,
    gx: u32,
    gy: u32,
    gz: u32,
    lx: u32,
    ly: u32,
    lz: u32,
    last_lx: u32,
    last_ly: u32,
    last_lz: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_is_write: *const u8,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        if (last_lx != 0 && last_lx > lx)
            || (last_ly != 0 && last_ly > ly)
            || (last_lz != 0 && last_lz > lz)
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        // C2-P1: Reject non-zero counts paired with NULL pointers instead of silently dropping args.
        if bound_count > 0
            && (bound_token_ids.is_null()
                || bound_token_gens.is_null()
                || bound_token_kinds.is_null())
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        if push_const_bytes > 0 && push_consts.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let mut bound: Vec<(NmResourceToken, u32)> = Vec::new();
        if bound_count > 0 {
            let mut ordered: Vec<(u32, NmResourceToken, u64, u32)> =
                Vec::with_capacity(bound_count as usize);
            for i in 0..bound_count as usize {
                let id = unsafe { *bound_token_ids.add(i) };
                let generation = unsafe { *bound_token_gens.add(i) };
                let kind = unsafe { *bound_token_kinds.add(i) };
                let offset = if !bound_offsets.is_null() {
                    unsafe { *bound_offsets.add(i) }
                } else {
                    0
                };
                let slot = if !bound_slots.is_null() {
                    unsafe { *bound_slots.add(i) }
                } else {
                    i as u32
                };
                let access = if bound_is_write.is_null() || unsafe { *bound_is_write.add(i) } != 0 {
                    ACCESS_READ | ACCESS_WRITE
                } else {
                    ACCESS_READ
                };
                if id != 0 {
                    ordered.push((slot, token_from_raw(id, generation, kind, 0), offset, access));
                }
            }
            ordered.sort_by_key(|&(slot, _, _, _)| slot);
            bound.extend(ordered.iter().map(|&(_, tok, _, access)| (tok, access)));
        }
        let pc_slice: &[u8] = if push_const_bytes > 0 {
            unsafe { core::slice::from_raw_parts(push_consts, push_const_bytes as usize) }
        } else {
            &[]
        };
        p.dispatch_compute_unaligned_slice(
            [gx, gy, gz],
            [lx, ly, lz],
            [last_lx, last_ly, last_lz],
            None,
            &bound,
            pc_slice,
        );
        NM_V2_OK
    })
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderAttachmentDesc {
    pub token_id: u64,
    pub token_generation: u32,
    pub token_kind: u16,
    pub token_flags: u16,
    pub load_action: u32,
    pub store_action: u32,
    pub clear_value: [u32; 4],
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderPassDesc {
    pub colors: [NmV2RenderAttachmentDesc; 8],
    pub depth_stencil: NmV2RenderAttachmentDesc,
    pub color_count: u32,
    pub has_depth_stencil: u32,
    pub render_width: u32,
    pub render_height: u32,
    pub sample_count: u32,
    pub render_mode: u32,
    pub stencil_clear_value: u32,
    pub stencil_flags: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderPipelineDesc {
    pub vs_token_id: u64,
    pub vs_token_generation: u32,
    pub vs_token_kind: u16,
    pub vs_token_flags: u16,
    pub vs_offset: u64,
    pub vs_constlen_vec4s: u32,
    pub vs_instrlen: u32,
    pub vs_full_regs: u32,
    pub vs_half_regs: u32,
    pub vs_branchstack: u32,
    pub vs_flags: u32,
    pub fs_token_id: u64,
    pub fs_token_generation: u32,
    pub fs_token_kind: u16,
    pub fs_token_flags: u16,
    pub fs_offset: u64,
    pub fs_constlen_vec4s: u32,
    pub fs_instrlen: u32,
    pub fs_full_regs: u32,
    pub fs_half_regs: u32,
    pub fs_branchstack: u32,
    pub fs_flags: u32,
    pub vpc_stride: u32,
    pub pos_loc: u32,
    pub psize_loc: u32,
    pub num_nonpos_var: u32,
    pub vs_out_count: u32,
    pub vfd_vertex_regid: u32,
    pub vfd_instance_regid: u32,
    pub ps_ij_persp_pixel_regid: u32,
    pub vs_out_reg: [u32; 4],
    pub vs_vpc_dst: [u32; 4],
    pub cull_mode: u32,
    pub front_facing_cw: u32,
    pub sample_count: u32,
    pub color_write_mask: u32,
    pub blend_enable: u32,
    pub src_rgb_factor: u32,
    pub dst_rgb_factor: u32,
    pub rgb_blend_op: u32,
    pub src_alpha_factor: u32,
    pub dst_alpha_factor: u32,
    pub alpha_blend_op: u32,
    pub mrt0_format: u32,
    pub ps_output_regid: u32,
    pub ps_sysval_regs: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2VertexBindingDesc {
    pub token_id: u64,
    pub token_generation: u32,
    pub token_kind: u16,
    pub token_flags: u16,
    pub offset: u64,
    pub stride: u32,
    pub per_instance: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2VertexAttrDesc {
    pub buffer_index: u32,
    pub offset: u32,
    pub vertex_format: u32,
    pub dst_regid: u32,
}

fn map_load_action(v: u32) -> LoadAction {
    match v {
        1 => LoadAction::Load,
        2 => LoadAction::Clear,
        _ => LoadAction::DontCare,
    }
}

fn map_store_action_strict(v: u32) -> Option<StoreAction> {
    match v {
        0 => Some(StoreAction::DontCare),
        1 => Some(StoreAction::Store),
        2 => Some(StoreAction::MultisampleResolve),
        3 => Some(StoreAction::StoreAndMultisampleResolve),
        _ => None,
    }
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2ViewportScissorEntry {
    pub origin_x: f32,
    pub origin_y: f32,
    pub width: f32,
    pub height: f32,
    pub znear: f32,
    pub zfar: f32,
    pub scissor_x: u32,
    pub scissor_y: u32,
    pub scissor_w: u32,
    pub scissor_h: u32,
    pub viewport_index: u32,
    pub reserved: u32,
}

fn map_cull_mode(v: u32) -> CullMode {
    match v {
        1 => CullMode::Front,
        2 => CullMode::Back,
        _ => CullMode::None,
    }
}

fn map_compare_func(v: u32) -> CompareFunc {
    match v {
        0 => CompareFunc::Never,
        1 => CompareFunc::Less,
        2 => CompareFunc::Equal,
        3 => CompareFunc::LessEqual,
        4 => CompareFunc::Greater,
        5 => CompareFunc::NotEqual,
        6 => CompareFunc::GreaterEqual,
        _ => CompareFunc::Always,
    }
}

fn map_blend_factor(v: u32) -> BlendFactor {
    match v {
        0 => BlendFactor::Zero,
        1 => BlendFactor::One,
        2 => BlendFactor::SrcColor,
        3 => BlendFactor::OneMinusSrcColor,
        4 => BlendFactor::SrcAlpha,
        5 => BlendFactor::OneMinusSrcAlpha,
        6 => BlendFactor::DstColor,
        7 => BlendFactor::OneMinusDstColor,
        8 => BlendFactor::DstAlpha,
        9 => BlendFactor::OneMinusDstAlpha,
        10 => BlendFactor::SrcAlphaSaturated,
        11 => BlendFactor::BlendColor,
        12 => BlendFactor::OneMinusBlendColor,
        13 => BlendFactor::BlendAlpha,
        14 => BlendFactor::OneMinusBlendAlpha,
        15 => BlendFactor::Src1Color,
        16 => BlendFactor::OneMinusSrc1Color,
        17 => BlendFactor::Src1Alpha,
        18 => BlendFactor::OneMinusSrc1Alpha,
        _ => BlendFactor::One,
    }
}

fn map_blend_op(v: u32) -> BlendOp {
    match v {
        1 => BlendOp::Subtract,
        2 => BlendOp::ReverseSubtract,
        3 => BlendOp::Min,
        4 => BlendOp::Max,
        _ => BlendOp::Add,
    }
}

fn map_prim_type(v: u32) -> Option<PrimitiveType> {
    match v {
        0 => Some(PrimitiveType::PointList),
        1 => Some(PrimitiveType::LineList),
        2 => Some(PrimitiveType::LineStrip),
        3 => Some(PrimitiveType::TriangleList),
        4 => Some(PrimitiveType::TriangleStrip),
        _ => None,
    }
}

fn map_vertex_format(v: u32) -> Option<VertexFormat> {
    match v {
        1 => Some(VertexFormat::Float),
        2 => Some(VertexFormat::Float2),
        3 => Some(VertexFormat::Float3),
        4 => Some(VertexFormat::Float4),
        5 => Some(VertexFormat::UChar4Norm),
        6 => Some(VertexFormat::Half2),
        7 => Some(VertexFormat::Half4),
        8 => Some(VertexFormat::UInt),
        9 => Some(VertexFormat::UInt4),
        10 => Some(VertexFormat::UChar),
        11 => Some(VertexFormat::UCharNorm),
        12 => Some(VertexFormat::UChar2),
        13 => Some(VertexFormat::UChar2Norm),
        14 => Some(VertexFormat::UChar3),
        15 => Some(VertexFormat::UChar3Norm),
        16 => Some(VertexFormat::UChar4),
        17 => Some(VertexFormat::Char),
        18 => Some(VertexFormat::CharNorm),
        19 => Some(VertexFormat::Char2),
        20 => Some(VertexFormat::Char2Norm),
        21 => Some(VertexFormat::Char3),
        22 => Some(VertexFormat::Char3Norm),
        23 => Some(VertexFormat::Char4),
        24 => Some(VertexFormat::Char4Norm),
        25 => Some(VertexFormat::UShort),
        26 => Some(VertexFormat::UShortNorm),
        27 => Some(VertexFormat::UShort2),
        28 => Some(VertexFormat::UShort2Norm),
        29 => Some(VertexFormat::UShort3),
        30 => Some(VertexFormat::UShort3Norm),
        31 => Some(VertexFormat::UShort4),
        32 => Some(VertexFormat::UShort4Norm),
        33 => Some(VertexFormat::Short),
        34 => Some(VertexFormat::ShortNorm),
        35 => Some(VertexFormat::Short2),
        36 => Some(VertexFormat::Short2Norm),
        37 => Some(VertexFormat::Short3),
        38 => Some(VertexFormat::Short3Norm),
        39 => Some(VertexFormat::Short4),
        40 => Some(VertexFormat::Short4Norm),
        41 => Some(VertexFormat::Half),
        42 => Some(VertexFormat::Half3),
        43 => Some(VertexFormat::Int),
        44 => Some(VertexFormat::Int2),
        45 => Some(VertexFormat::Int3),
        46 => Some(VertexFormat::Int4),
        47 => Some(VertexFormat::UInt2),
        48 => Some(VertexFormat::UInt3),
        49 => Some(VertexFormat::UChar4NormBgra),
        50 => Some(VertexFormat::UInt1010102Norm),
        51 => Some(VertexFormat::Int1010102Norm),
        _ => None,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_begin_render_pass(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPassDesc,
) -> i32 {
    nm_v2_batch_begin_render_pass_mrt(batch, desc, core::ptr::null(), 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_begin_render_pass_ex(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPassDesc,
    resolve_color0: *const NmV2RenderAttachmentDesc,
) -> i32 {
    if resolve_color0.is_null() {
        nm_v2_batch_begin_render_pass_mrt(batch, desc, core::ptr::null(), 0)
    } else {
        let mut arr = [NmV2RenderAttachmentDesc::default(); 8];
        arr[0] = unsafe { *resolve_color0 };
        let mask = if arr[0].token_id != 0 { 1u32 } else { 0u32 };
        nm_v2_batch_begin_render_pass_mrt(batch, desc, arr.as_ptr(), mask)
    }
}

/// Phase 3 Layer 7: Multi-MRT (`0..=8`, including sparse unused slots and per-MRT MSAA resolve targets).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_begin_render_pass_mrt(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPassDesc,
    resolves_8: *const NmV2RenderAttachmentDesc,
    resolve_mask: u32,
) -> i32 {
    nm_v2_batch_begin_render_pass_mrt_ex(batch, desc, resolves_8, resolve_mask, 0)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_begin_render_pass_mrt_ex(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPassDesc,
    resolves_8: *const NmV2RenderAttachmentDesc,
    resolve_mask: u32,
    render_array_length: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || desc.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*desc };
        let render_mode = match d.render_mode {
            x if x == RenderMode::Sysmem as u32 => RenderMode::Sysmem,
            x if x == RenderMode::Gmem as u32 => RenderMode::Gmem,
            _ => return NM_V2_ERR_UNSUPPORTED,
        };
        if d.color_count > 8 || d.render_width == 0 || d.render_height == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let samples = d.sample_count.max(1);
        if !matches!(samples, 1 | 2 | 4) {
            return NM_V2_ERR_UNSUPPORTED;
        }
        let empty = RenderPassAttachment {
            texture: token_from_raw(0, 0, 0, 0),
            resolve_texture: None,
            load_action: LoadAction::DontCare,
            store_action: StoreAction::DontCare,
            clear_value: [0; 4],
        };
        let mut colors = [empty; 8];
        let mut active_colors = 0u32;
        for i in 0..d.color_count as usize {
            let a = d.colors[i];
            if a.token_id == 0 {
                // Sparse unused MRT slot (valid in Multi-MRT when another slot or depth is active).
                if d.color_count == 1 {
                    return NM_V2_ERR_INVALID_ARG;
                }
                continue;
            }
            active_colors += 1;
            let Some(store_action) = map_store_action_strict(a.store_action) else {
                return NM_V2_ERR_UNSUPPORTED;
            };
            let wants_resolve = matches!(
                store_action,
                StoreAction::MultisampleResolve | StoreAction::StoreAndMultisampleResolve
            );
            let res_tex = if wants_resolve {
                if samples <= 1 || resolves_8.is_null() || (resolve_mask & (1u32 << i)) == 0 {
                    return NM_V2_ERR_UNSUPPORTED;
                }
                let r = unsafe { *resolves_8.add(i) };
                if r.token_id == 0 {
                    return NM_V2_ERR_UNSUPPORTED;
                }
                Some(token_from_raw(
                    r.token_id,
                    r.token_generation,
                    r.token_kind,
                    r.token_flags,
                ))
            } else {
                None
            };
            colors[i] = RenderPassAttachment {
                texture: token_from_raw(a.token_id, a.token_generation, a.token_kind, a.token_flags),
                resolve_texture: res_tex,
                load_action: map_load_action(a.load_action),
                store_action,
                clear_value: a.clear_value,
            };
        }
        if active_colors == 0 && d.has_depth_stencil == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let depth_stencil_attachment = if d.has_depth_stencil != 0 {
            let ds = d.depth_stencil;
            if ds.token_id == 0 {
                return NM_V2_ERR_INVALID_ARG;
            }
            let Some(store_action) = map_store_action_strict(ds.store_action) else {
                return NM_V2_ERR_UNSUPPORTED;
            };
            if matches!(
                store_action,
                StoreAction::MultisampleResolve | StoreAction::StoreAndMultisampleResolve
            ) {
                return NM_V2_ERR_UNSUPPORTED;
            }
            Some(RenderPassAttachment {
                texture: token_from_raw(ds.token_id, ds.token_generation, ds.token_kind, ds.token_flags),
                resolve_texture: None,
                load_action: map_load_action(ds.load_action),
                store_action,
                clear_value: ds.clear_value,
            })
        } else {
            None
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.begin_render_pass_from_parts(
            &colors[..d.color_count as usize],
            depth_stencil_attachment,
            d.render_width,
            d.render_height,
            samples,
            render_mode,
            d.stencil_clear_value,
            d.stencil_flags,
            true,
            render_array_length,
        ) {
            Ok(_) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_end_render_pass(batch: *mut NmV2CommandBatch) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.end_render_pass() {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_color_store_action(
    batch: *mut NmV2CommandBatch,
    color_index: u32,
    store_action: u32,
    resolve_desc: *const NmV2RenderAttachmentDesc,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || color_index >= 8 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(sa) = map_store_action_strict(store_action) else {
            return NM_V2_ERR_UNSUPPORTED;
        };
        let resolve_tok = if !resolve_desc.is_null() {
            let r = unsafe { &*resolve_desc };
            if r.token_id != 0 {
                Some(token_from_raw(
                    r.token_id,
                    r.token_generation,
                    r.token_kind,
                    r.token_flags,
                ))
            } else {
                None
            }
        } else {
            None
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_color_store_action(color_index as usize, sa, resolve_tok) {
            Ok(()) => NM_V2_OK,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::UnsupportedFeature)) => NM_V2_ERR_UNSUPPORTED,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::InvalidArgument)) => NM_V2_ERR_INVALID_ARG,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_depth_store_action(
    batch: *mut NmV2CommandBatch,
    store_action: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(sa) = map_store_action_strict(store_action) else {
            return NM_V2_ERR_UNSUPPORTED;
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_depth_store_action(sa) {
            Ok(()) => NM_V2_OK,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::UnsupportedFeature)) => NM_V2_ERR_UNSUPPORTED,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::InvalidArgument)) => NM_V2_ERR_INVALID_ARG,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_stencil_store_action(
    batch: *mut NmV2CommandBatch,
    store_action: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(sa) = map_store_action_strict(store_action) else {
            return NM_V2_ERR_UNSUPPORTED;
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_stencil_store_action(sa) {
            Ok(()) => NM_V2_OK,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::UnsupportedFeature)) => NM_V2_ERR_UNSUPPORTED,
            Err(metal_plan::PlanError::Emit(native_metal_schema::EmitStatus::InvalidArgument)) => NM_V2_ERR_INVALID_ARG,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_bind_render_pipeline(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPipelineDesc,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || desc.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*desc };
        if d.vs_token_id == 0 || d.fs_token_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let pso = RenderPipelineState {
            vs_shader: token_from_raw(d.vs_token_id, d.vs_token_generation, d.vs_token_kind, d.vs_token_flags),
            vs_offset: d.vs_offset,
            vs_constlen_vec4s: d.vs_constlen_vec4s,
            vs_instrlen: d.vs_instrlen.max(1),
            vs_full_regs: d.vs_full_regs,
            vs_half_regs: d.vs_half_regs,
            vs_branchstack: d.vs_branchstack,
            vs_flags: d.vs_flags,
            fs_shader: token_from_raw(d.fs_token_id, d.fs_token_generation, d.fs_token_kind, d.fs_token_flags),
            fs_offset: d.fs_offset,
            fs_constlen_vec4s: d.fs_constlen_vec4s,
            fs_instrlen: d.fs_instrlen.max(1),
            fs_full_regs: d.fs_full_regs,
            fs_half_regs: d.fs_half_regs,
            fs_branchstack: d.fs_branchstack,
            fs_flags: d.fs_flags,
            vpc_stride: d.vpc_stride.max(4),
            pos_loc: d.pos_loc,
            psize_loc: d.psize_loc,
            num_nonpos_var: d.num_nonpos_var,
            vs_out_count: d.vs_out_count.max(1),
            vfd_vertex_regid: d.vfd_vertex_regid,
            vfd_instance_regid: d.vfd_instance_regid,
            ps_ij_persp_pixel_regid: d.ps_ij_persp_pixel_regid,
            vs_out_reg: d.vs_out_reg,
            vs_vpc_dst: d.vs_vpc_dst,
            cull_mode: map_cull_mode(d.cull_mode),
            front_facing_cw: d.front_facing_cw != 0,
            sample_count: d.sample_count.max(1),
            color_write_mask: d.color_write_mask & 0xF,
            blend_enable: d.blend_enable != 0,
            src_rgb_factor: map_blend_factor(d.src_rgb_factor),
            dst_rgb_factor: map_blend_factor(d.dst_rgb_factor),
            rgb_blend_op: map_blend_op(d.rgb_blend_op),
            src_alpha_factor: map_blend_factor(d.src_alpha_factor),
            dst_alpha_factor: map_blend_factor(d.dst_alpha_factor),
            alpha_blend_op: map_blend_op(d.alpha_blend_op),
            mrt0_format: d.mrt0_format as u16,
            ps_output_regid: d.ps_output_regid,
            ps_sysval_regs: d.ps_sysval_regs,
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.bind_render_pipeline(pso) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_viewport_scissor(
    batch: *mut NmV2CommandBatch,
    origin_x: f32,
    origin_y: f32,
    width: f32,
    height: f32,
    znear: f32,
    zfar: f32,
    scissor_x: u32,
    scissor_y: u32,
    scissor_w: u32,
    scissor_h: u32,
    viewport_index: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let vp = ViewportRect {
            origin_x,
            origin_y,
            width,
            height,
            znear,
            zfar,
        };
        let sc = ScissorRect {
            x: scissor_x,
            y: scissor_y,
            width: scissor_w,
            height: scissor_h,
        };
        match p.set_viewport_and_scissor(vp, sc, viewport_index) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_viewports_scissors(
    batch: *mut NmV2CommandBatch,
    entries: *const NmV2ViewportScissorEntry,
    count: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || entries.is_null() || count == 0 || count > 16 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let slice = unsafe { core::slice::from_raw_parts(entries, count as usize) };
        let mut mapped = Vec::with_capacity(slice.len());
        for e in slice {
            if e.viewport_index >= 16 {
                return NM_V2_ERR_INVALID_ARG;
            }
            mapped.push((
                ViewportRect {
                    origin_x: e.origin_x,
                    origin_y: e.origin_y,
                    width: e.width,
                    height: e.height,
                    znear: e.znear,
                    zfar: e.zfar,
                },
                ScissorRect {
                    x: e.scissor_x,
                    y: e.scissor_y,
                    width: e.scissor_w,
                    height: e.scissor_h,
                },
                e.viewport_index,
            ));
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_viewports_and_scissors(mapped) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_present_drawable(
    batch: *mut NmV2CommandBatch,
    target_id: u64,
    target_gen: u32,
    target_kind: u16,
    target_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || target_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.present_drawable(token_from_raw(target_id, target_gen, target_kind, target_flags));
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_vertex_buffers(
    batch: *mut NmV2CommandBatch,
    bindings: *const NmV2VertexBindingDesc,
    binding_count: u32,
    attrs: *const NmV2VertexAttrDesc,
    attr_count: u32,
) -> i32 {
    nm_v2_batch_set_vertex_buffers_ex(
        batch,
        bindings,
        std::ptr::null(),
        binding_count,
        attrs,
        attr_count,
    )
}

/// Vertex bindings and attributes copied from the FFI arrays into fixed-size storage (at most
/// 16 of each), so recording them needs no heap list.
struct VertexInput {
    bindings: [VertexBufferBindingSpec; 16],
    sizes: [u64; 16],
    attrs: [VertexAttributeSpec; 16],
    binding_count: usize,
    has_sizes: bool,
    attr_count: usize,
}

impl VertexInput {
    fn from_raw(
        bindings: *const NmV2VertexBindingDesc,
        binding_sizes: *const u64,
        binding_count: u32,
        attrs: *const NmV2VertexAttrDesc,
        attr_count: u32,
    ) -> Result<Self, i32> {
        if binding_count > 16
            || attr_count > 16
            || (binding_count > 0 && bindings.is_null())
            || (attr_count > 0 && attrs.is_null())
        {
            return Err(NM_V2_ERR_INVALID_ARG);
        }
        let mut vi = Self {
            bindings: [VertexBufferBindingSpec {
                buffer: token_from_raw(0, 0, 0, 0),
                offset: 0,
                stride: 0,
                per_instance: false,
            }; 16],
            sizes: [0; 16],
            attrs: [VertexAttributeSpec {
                buffer_index: 0,
                offset: 0,
                format: VertexFormat::Float4,
                dst_regid: 0,
            }; 16],
            binding_count: binding_count as usize,
            has_sizes: !binding_sizes.is_null(),
            attr_count: attr_count as usize,
        };
        for i in 0..vi.binding_count {
            let v = unsafe { *bindings.add(i) };
            if v.token_id == 0 {
                return Err(NM_V2_ERR_INVALID_ARG);
            }
            vi.bindings[i] = VertexBufferBindingSpec {
                buffer: token_from_raw(v.token_id, v.token_generation, v.token_kind, v.token_flags),
                offset: v.offset,
                stride: v.stride,
                per_instance: v.per_instance != 0,
            };
            if vi.has_sizes {
                vi.sizes[i] = unsafe { *binding_sizes.add(i) };
            }
        }
        for i in 0..vi.attr_count {
            let a = unsafe { *attrs.add(i) };
            let Some(fmt) = map_vertex_format(a.vertex_format) else {
                return Err(NM_V2_ERR_UNSUPPORTED);
            };
            vi.attrs[i] = VertexAttributeSpec {
                buffer_index: a.buffer_index,
                offset: a.offset,
                format: fmt,
                dst_regid: a.dst_regid,
            };
        }
        Ok(vi)
    }

    fn bindings(&self) -> &[VertexBufferBindingSpec] {
        &self.bindings[..self.binding_count]
    }

    /// Empty when the caller passed no sizes.
    fn sizes(&self) -> &[u64] {
        if self.has_sizes {
            &self.sizes[..self.binding_count]
        } else {
            &[]
        }
    }

    fn attrs(&self) -> &[VertexAttributeSpec] {
        &self.attrs[..self.attr_count]
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_vertex_buffers_ex(
    batch: *mut NmV2CommandBatch,
    bindings: *const NmV2VertexBindingDesc,
    binding_sizes: *const u64,
    binding_count: u32,
    attrs: *const NmV2VertexAttrDesc,
    attr_count: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || binding_count > 16 || attr_count > 16 {
            return NM_V2_ERR_INVALID_ARG;
        }
        if (binding_count > 0 && bindings.is_null()) || (attr_count > 0 && attrs.is_null()) {
            return NM_V2_ERR_INVALID_ARG;
        }
        let vi = match VertexInput::from_raw(bindings, binding_sizes, binding_count, attrs, attr_count) {
            Ok(v) => v,
            Err(rc) => return rc,
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_vertex_buffers_slice(vi.bindings(), vi.sizes(), vi.attrs()) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_bind_compute_pipeline_ex(
    batch: *mut NmV2CommandBatch,
    shader_id: u64,
    shader_gen: u32,
    shader_kind: u16,
    shader_flags: u16,
    shader_offset: u64,
    constlen_vec4s: u32,
    full_regs: u32,
    half_regs: u32,
    branchstack: u32,
    instrlen: u32,
    shared_size_bytes: u32,
    threadsize_mode: u32,
    reflect_flags: u32,
    local_id_regid: u32,
    wgid_constid: u32,
    wgsize_constid: u32,
    wgoffset_constid: u32,
) -> i32 {
    nm_v2_batch_bind_compute_pipeline_ex2(
        batch,
        shader_id,
        shader_gen,
        shader_kind,
        shader_flags,
        shader_offset,
        constlen_vec4s,
        full_regs,
        half_regs,
        branchstack,
        instrlen,
        shared_size_bytes,
        threadsize_mode,
        reflect_flags,
        local_id_regid,
        wgid_constid,
        wgsize_constid,
        wgoffset_constid,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_bind_compute_pipeline_ex2(
    batch: *mut NmV2CommandBatch,
    shader_id: u64,
    shader_gen: u32,
    shader_kind: u16,
    shader_flags: u16,
    shader_offset: u64,
    constlen_vec4s: u32,
    full_regs: u32,
    half_regs: u32,
    branchstack: u32,
    instrlen: u32,
    shared_size_bytes: u32,
    threadsize_mode: u32,
    reflect_flags: u32,
    local_id_regid: u32,
    wgid_constid: u32,
    wgsize_constid: u32,
    wgoffset_constid: u32,
    pvt_id: u64,
    pvt_gen: u32,
    pvt_kind: u16,
    pvt_flags: u16,
    pvtmem_size_per_item: u32,
    pvtmem_total_size: u32,
    pvtmem_stack_offset: u32,
    pvtmem_per_wave: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || shader_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let has_pvt = pvt_id != 0 || pvtmem_size_per_item != 0 || pvtmem_total_size != 0;
        if has_pvt && (pvt_id == 0 || pvtmem_size_per_item == 0 || pvtmem_total_size == 0) {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let mut rflags = reflect_flags;
        if pvtmem_per_wave != 0 {
            rflags |= 1u32 << 7; // NM_CS_REFLECT_PVT_PER_WAVE
        }
        let refl = ComputePipelineReflectionPayload {
            instrlen: instrlen.max(1),
            shared_size_bytes,
            threadsize_mode,
            flags: rflags,
            local_id_regid,
            wgid_constid,
            wgsize_constid,
            wgoffset_constid,
            pvtmem_va: 0, // Populated from `pvtmem_bo` descriptor VA during batch freeze.
            pvtmem_size_per_item,
            pvtmem_hw_stack_size: 0,
            pvtmem_total_size,
            pvtmem_stack_offset: if has_pvt && pvtmem_stack_offset == 0 {
                pvtmem_total_size
            } else {
                pvtmem_stack_offset
            },
            ..ComputePipelineReflectionPayload::default()
        };
        let pvt_bo = if pvt_id != 0 {
            Some(token_from_raw(pvt_id, pvt_gen, pvt_kind, pvt_flags))
        } else {
            None
        };
        p.bind_compute_pipeline_with_reflection_pvtmem(
            token_from_raw(shader_id, shader_gen, shader_kind, shader_flags),
            shader_offset,
            constlen_vec4s,
            full_regs,
            half_regs,
            branchstack,
            Some(refl),
            pvt_bo,
        );
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_compute_bindless(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
) -> i32 {
    nm_v2_batch_set_compute_bindless_ex(
        batch,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        0,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_set_compute_bindless_ex(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
    ref_ids: *const u64,
    ref_gens: *const u32,
    ref_kinds: *const u16,
    ref_flags: *const u16,
    ref_is_write: *const u8,
    ref_count: u32,
) -> i32 {
    batch_set_bindless_impl(
        batch,
        false,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        None,
        ref_ids,
        ref_gens,
        ref_kinds,
        ref_flags,
        ref_is_write,
        ref_count,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_set_compute_bindless_at(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
    pool_offset: u64,
    pool_slice_bytes: u64,
    ref_ids: *const u64,
    ref_gens: *const u32,
    ref_kinds: *const u16,
    ref_flags: *const u16,
    ref_is_write: *const u8,
    ref_count: u32,
) -> i32 {
    batch_set_bindless_impl(
        batch,
        false,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        Some((pool_offset, pool_slice_bytes)),
        ref_ids,
        ref_gens,
        ref_kinds,
        ref_flags,
        ref_is_write,
        ref_count,
    )
}

#[allow(clippy::too_many_arguments)]
fn batch_set_bindless_impl(
    batch: *mut NmV2CommandBatch,
    is_graphics: bool,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
    explicit_slice: Option<(u64, u64)>,
    ref_ids: *const u64,
    ref_gens: *const u32,
    ref_kinds: *const u16,
    ref_flags: *const u16,
    ref_is_write: *const u8,
    ref_count: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || pool_id == 0 || ref_count > MAX_BINDLESS_REFS {
            return NM_V2_ERR_INVALID_ARG;
        }
        let refs = match BindlessRefs::from_raw(ref_ids, ref_gens, ref_kinds, ref_flags, ref_is_write, ref_count) {
            Ok(r) => r,
            Err(rc) => return rc,
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let pool_tok = token_from_raw(pool_id, pool_gen, pool_kind, pool_flags);
        let res = match (is_graphics, explicit_slice) {
            (true, Some((off, sz))) => {
                p.set_graphics_bindless_at_iter(slot, pool_tok, off, sz, refs.iter())
            }
            (true, None) => p.set_graphics_bindless_with_refs_iter(slot, pool_tok, refs.iter()),
            (false, Some((off, sz))) => {
                p.set_compute_bindless_at_iter(slot, pool_tok, off, sz, refs.iter())
            }
            (false, None) => p.set_compute_bindless_with_refs_iter(slot, pool_tok, refs.iter()),
        };
        match res {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_depth_stencil(
    batch: *mut NmV2CommandBatch,
    depth_test_enable: u32,
    depth_write_enable: u32,
    depth_compare_func: u32,
    stencil_enable: u32,
    stencil_read_mask: u8,
    stencil_write_mask: u8,
    stencil_ref: u8,
) -> i32 {
    nm_v2_batch_set_depth_stencil_ex(
        batch,
        depth_test_enable,
        depth_write_enable,
        depth_compare_func,
        stencil_enable,
        0,
        0,
        stencil_read_mask,
        stencil_read_mask,
        stencil_write_mask,
        stencil_write_mask,
        stencil_ref,
        stencil_ref,
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_depth_stencil_ex(
    batch: *mut NmV2CommandBatch,
    depth_test_enable: u32,
    depth_write_enable: u32,
    depth_compare_func: u32,
    stencil_enable: u32,
    stencil_front_word: u32,
    stencil_back_word: u32,
    front_read_mask: u8,
    back_read_mask: u8,
    front_write_mask: u8,
    back_write_mask: u8,
    front_ref: u8,
    back_ref: u8,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let ds = DepthStencilState {
            depth_test_enable: depth_test_enable != 0,
            depth_write_enable: depth_write_enable != 0,
            depth_compare_func: map_compare_func(depth_compare_func),
            stencil_enable: stencil_enable != 0,
            stencil_front_word,
            stencil_back_word,
            stencil_read_mask: front_read_mask,
            stencil_back_read_mask: back_read_mask,
            stencil_write_mask: front_write_mask,
            stencil_back_write_mask: back_write_mask,
            stencil_ref: front_ref,
            stencil_back_ref: back_ref,
        };
        match p.set_depth_stencil_state(ds) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_graphics_bindless(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
) -> i32 {
    nm_v2_batch_set_graphics_bindless_ex(
        batch,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        std::ptr::null(),
        0,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_set_graphics_bindless_ex(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
    ref_ids: *const u64,
    ref_gens: *const u32,
    ref_kinds: *const u16,
    ref_flags: *const u16,
    ref_is_write: *const u8,
    ref_count: u32,
) -> i32 {
    batch_set_bindless_impl(
        batch,
        true,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        None,
        ref_ids,
        ref_gens,
        ref_kinds,
        ref_flags,
        ref_is_write,
        ref_count,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_set_graphics_bindless_at(
    batch: *mut NmV2CommandBatch,
    slot: u32,
    pool_id: u64,
    pool_gen: u32,
    pool_kind: u16,
    pool_flags: u16,
    pool_offset: u64,
    pool_slice_bytes: u64,
    ref_ids: *const u64,
    ref_gens: *const u32,
    ref_kinds: *const u16,
    ref_flags: *const u16,
    ref_is_write: *const u8,
    ref_count: u32,
) -> i32 {
    batch_set_bindless_impl(
        batch,
        true,
        slot,
        pool_id,
        pool_gen,
        pool_kind,
        pool_flags,
        Some((pool_offset, pool_slice_bytes)),
        ref_ids,
        ref_gens,
        ref_kinds,
        ref_flags,
        ref_is_write,
        ref_count,
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_resource_is_gpu_dirty(
    dev: *mut NmV2Device,
    token_id: u64,
    token_gen: u32,
    token_kind: u16,
    token_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || token_id == 0 {
            return 0;
        }
        let d = unsafe { &*dev };
        let Ok(mut g) = d.inner.lock() else {
            return 0;
        };
        d.drain_pending_cpu_writes(&mut g);
        let tok = token_from_raw(token_id, token_gen, token_kind, token_flags);
        let root = g.root_bo_token(tok);
        if g.cache.owner(tok) == metal_plan::CacheOwner::GpuDirty
            || g.cache.owner(root) == metal_plan::CacheOwner::GpuDirty
        {
            1
        } else {
            0
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_has_write_to(
    dev: *mut NmV2Device,
    batch: *mut NmV2CommandBatch,
    token_id: u64,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || batch.is_null() || token_id == 0 {
            return 0;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return 0;
        };
        let target_root_id = g
            .view_to_root
            .get(&token_id)
            .map(|r| r.id)
            .unwrap_or(token_id);
        let b = unsafe { &*batch };
        let Ok(p) = b.plan.lock() else {
            return 0;
        };
        if p.has_write_matching(|tok| {
            let root_id = g.view_to_root.get(&tok.id).map(|r| r.id).unwrap_or(tok.id);
            tok.id == token_id || root_id == target_root_id
        }) {
            1
        } else {
            0
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_shader_ubo(
    batch: *mut NmV2CommandBatch,
    stage: u32,
    ubo_idx: u32,
    buf_id: u64,
    buf_gen: u32,
    buf_kind: u16,
    buf_flags: u16,
    offset: u64,
    size_bytes: u64,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || buf_id == 0 || size_bytes == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_shader_ubo(
            stage,
            ubo_idx,
            token_from_raw(buf_id, buf_gen, buf_kind, buf_flags),
            offset,
            size_bytes,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2FsPrefetchCmdDesc {
    pub samp_bindless_id: u16,
    pub tex_bindless_id: u16,
    pub src: u8,
    pub samp_id: u8,
    pub tex_id: u8,
    pub dst: u8,
    pub wrmask: u8,
    pub half_precision: u8,
    pub bindless: u8,
    pub cmd: u8,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2FsPrefetchDesc {
    pub count: u32,
    pub ij_write_disable: u32,
    pub end_of_quad: u32,
    pub reserved: u32,
    pub cmds: [NmV2FsPrefetchCmdDesc; 4],
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_fs_prefetch(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2FsPrefetchDesc,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || desc.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*desc };
        if d.count > 4 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let mut pl = NmFsPrefetchPayload {
            count: d.count,
            ij_write_disable: d.ij_write_disable,
            end_of_quad: d.end_of_quad,
            reserved: 0,
            cmds: [NmFsPrefetchCmd::default(); 4],
        };
        for i in 0..d.count as usize {
            let c = d.cmds[i];
            pl.cmds[i] = NmFsPrefetchCmd {
                samp_bindless_id: c.samp_bindless_id,
                tex_bindless_id: c.tex_bindless_id,
                src: c.src,
                samp_id: c.samp_id,
                tex_id: c.tex_id,
                dst: c.dst,
                wrmask: c.wrmask,
                half_precision: c.half_precision,
                bindless: c.bindless,
                cmd: c.cmd,
                reserved: 0,
            };
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_fs_prefetch(pl) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_pipeline_cache_key_digest(
    compiler_rev: *const core::ffi::c_char,
    shader_abi: u32,
    shader_hash: *const u8,
    fc_hash: *const u8,
    attachment_formats: *const u16,
    attachment_format_count: u32,
    sample_count: u32,
    resource_layout_hash: *const u8,
    specialization_hash: *const u8,
    driver_feature_bits: u64,
    missing_linked_function_count: u32,
    out_digest: *mut u8,
) -> i32 {
    nm_v2_pipeline_cache_key_digest_ex(
        compiler_rev,
        shader_abi,
        shader_hash,
        fc_hash,
        attachment_formats,
        attachment_format_count,
        sample_count,
        core::ptr::null(),
        0,
        resource_layout_hash,
        specialization_hash,
        driver_feature_bits,
        missing_linked_function_count,
        out_digest,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_pipeline_cache_key_digest_ex(
    compiler_rev: *const core::ffi::c_char,
    shader_abi: u32,
    shader_hash: *const u8,
    fc_hash: *const u8,
    attachment_formats: *const u16,
    attachment_format_count: u32,
    sample_count: u32,
    linked_hashes_32: *const u8,
    linked_hash_count: u32,
    resource_layout_hash: *const u8,
    specialization_hash: *const u8,
    driver_feature_bits: u64,
    missing_linked_function_count: u32,
    out_digest: *mut u8,
) -> i32 {
    guard_ffi(|| {
        if compiler_rev.is_null()
            || shader_hash.is_null()
            || fc_hash.is_null()
            || resource_layout_hash.is_null()
            || specialization_hash.is_null()
            || out_digest.is_null()
            || (attachment_format_count > 0 && attachment_formats.is_null())
            || (linked_hash_count > 0 && linked_hashes_32.is_null())
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Ok(rev_str) = unsafe { core::ffi::CStr::from_ptr(compiler_rev) }.to_str() else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let mut sh = [0u8; 32];
        let mut fc = [0u8; 32];
        let mut rl = [0u8; 32];
        let mut sp = [0u8; 32];
        unsafe {
            core::ptr::copy_nonoverlapping(shader_hash, sh.as_mut_ptr(), 32);
            core::ptr::copy_nonoverlapping(fc_hash, fc.as_mut_ptr(), 32);
            core::ptr::copy_nonoverlapping(resource_layout_hash, rl.as_mut_ptr(), 32);
            core::ptr::copy_nonoverlapping(specialization_hash, sp.as_mut_ptr(), 32);
        }
        if attachment_format_count > MAX_CACHE_ATTACHMENT_FORMATS
            || linked_hash_count > MAX_CACHE_LINKED_HASHES
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        let fmts = if attachment_format_count > 0 {
            unsafe {
                core::slice::from_raw_parts(attachment_formats, attachment_format_count as usize)
                    .to_vec()
            }
        } else {
            Vec::new()
        };
        let mut linked_hashes = Vec::with_capacity(linked_hash_count as usize);
        if linked_hash_count > 0 {
            for i in 0..(linked_hash_count as usize) {
                let mut h = [0u8; 32];
                unsafe {
                    core::ptr::copy_nonoverlapping(linked_hashes_32.add(i * 32), h.as_mut_ptr(), 32);
                }
                linked_hashes.push(h);
            }
        }
        let missing = if missing_linked_function_count > 0 {
            vec!["unresolved_linked_function".to_string()]
        } else {
            Vec::new()
        };
        let key = PipelineCacheKeyInput {
            chip_id: MALI_G615_CHIP_ID,
            compiler_rev: rev_str.to_string(),
            shader_abi,
            shader_content_hash: sh,
            function_constants_hash: fc,
            attachment_formats: fmts,
            sample_count: sample_count.max(1),
            linked_function_hashes: linked_hashes,
            missing_linked_functions: missing,
            resource_layout_hash: rl,
            specialization_hash: sp,
            driver_feature_bits,
        };
        match key.compute_digest() {
            Ok(d) => {
                unsafe {
                    core::ptr::copy_nonoverlapping(d.0.as_ptr(), out_digest, 16);
                }
                NM_V2_OK
            }
            Err(_) => NM_V2_ERR_UNSUPPORTED,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_blend_color(
    batch: *mut NmV2CommandBatch,
    r: f32,
    g: f32,
    b_col: f32,
    a: f32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_blend_color([r, g, b_col, a]) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_graphics_constants(
    batch: *mut NmV2CommandBatch,
    stage: u32,
    dst_off_vec4s: u32,
    data: *const u8,
    byte_len: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || (byte_len > 0 && data.is_null()) {
            return NM_V2_ERR_INVALID_ARG;
        }
        let bytes = if byte_len > 0 {
            unsafe { core::slice::from_raw_parts(data, byte_len as usize).to_vec() }
        } else {
            Vec::new()
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_graphics_constants(stage, dst_off_vec4s, bytes) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_draw_primitives(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    vertex_start: u32,
    vertex_count: u32,
    instance_count: u32,
    base_instance: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(pt) = map_prim_type(prim_type) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.draw_primitives(pt, vertex_start, vertex_count, instance_count, base_instance) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_draw_indexed_primitives_ex(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    idx_id: u64,
    idx_gen: u32,
    idx_kind: u16,
    idx_flags: u16,
    idx_offset: u64,
    index_type: u32,
    index_count: u32,
    instance_count: u32,
    vertex_offset: i32,
    base_instance: u32,
    prim_restart_flags: u32,
    prim_restart_index: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || idx_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(pt) = map_prim_type(prim_type) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let it = match index_type {
            0 => IndexType::UInt16,
            1 => IndexType::UInt32,
            _ => return NM_V2_ERR_INVALID_ARG,
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.draw_indexed_primitives_ex(
            pt,
            token_from_raw(idx_id, idx_gen, idx_kind, idx_flags),
            idx_offset,
            it,
            index_count,
            instance_count,
            vertex_offset,
            base_instance,
            prim_restart_flags,
            prim_restart_index,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_draw_indexed_primitives(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    idx_id: u64,
    idx_gen: u32,
    idx_kind: u16,
    idx_flags: u16,
    idx_offset: u64,
    index_type: u32,
    index_count: u32,
    instance_count: u32,
    vertex_offset: i32,
    base_instance: u32,
) -> i32 {
    nm_v2_batch_draw_indexed_primitives_ex(
        batch,
        prim_type,
        idx_id,
        idx_gen,
        idx_kind,
        idx_flags,
        idx_offset,
        index_type,
        index_count,
        instance_count,
        vertex_offset,
        base_instance,
        0,
        0,
    )
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2LinearMipLayout {
    pub width0: u32,
    pub height0: u32,
    pub mip_levels: u32,
    pub array_layers: u32,
    pub cpp: u32,
    pub pitchalign_shift: u32,
    pub level_offset: [u32; 15],
    pub level_pitch: [u32; 15],
    pub level_size: [u32; 15],
    pub layer_size_bytes: u32,
    pub total_bo_bytes: u64,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderPipelineMrtState {
    pub pixel_format: u16,
    pub color_write_mask: u8,
    pub blend_enable: u8,
    pub src_rgb_factor: u8,
    pub dst_rgb_factor: u8,
    pub rgb_blend_op: u8,
    pub src_alpha_factor: u8,
    pub dst_alpha_factor: u8,
    pub alpha_blend_op: u8,
    pub ps_output_regid: u8,
    pub ps_output_half: u8,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderPipelineMrtExt {
    pub mrt_count: u32,
    pub fs_depth_regid: u32,
    pub fs_smask_regid: u32,
    pub flags: u32,
    pub mrts: [NmV2RenderPipelineMrtState; 8],
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NmV2RenderPipelineLinkageExt {
    pub flags: u32,
    pub sp_out_reg_count: u32,
    pub sp_vpc_dst_count: u32,
    pub layer_loc: u32,
    pub viewport_loc: u32,
    pub primid_loc: u32,
    pub viewid_loc: u32,
    pub fs_fragcoord_compmask: u32,
    pub fs_face_regid: u32,
    pub fs_sample_id_regid: u32,
    pub fs_sample_mask_in_regid: u32,
    pub fs_coord_xy_regid: u32,
    pub fs_coord_zw_regid: u32,
    pub fs_stencilref_regid: u32,
    pub fs_ij_regid: [u32; 7],
    pub reserved: u32,
    pub vs_out_reg: [u32; 16],
    pub vs_vpc_dst: [u32; 8],
    pub vpc_interp_mode: [u32; 8],
    pub vpc_ps_repl_mode: [u32; 8],
    pub varmask: [u32; 4],
}

const _: () = assert!(
    core::mem::size_of::<NmV2RenderPipelineLinkageExt>()
        == core::mem::size_of::<NmRenderPipelineLinkageExtPayload>()
);

impl NmV2RenderPipelineLinkageExt {
    fn to_schema(self) -> NmRenderPipelineLinkageExtPayload {
        NmRenderPipelineLinkageExtPayload {
            flags: self.flags,
            sp_out_reg_count: self.sp_out_reg_count,
            sp_vpc_dst_count: self.sp_vpc_dst_count,
            layer_loc: self.layer_loc,
            viewport_loc: self.viewport_loc,
            primid_loc: self.primid_loc,
            viewid_loc: self.viewid_loc,
            fs_fragcoord_compmask: self.fs_fragcoord_compmask,
            fs_face_regid: self.fs_face_regid,
            fs_sample_id_regid: self.fs_sample_id_regid,
            fs_sample_mask_in_regid: self.fs_sample_mask_in_regid,
            fs_coord_xy_regid: self.fs_coord_xy_regid,
            fs_coord_zw_regid: self.fs_coord_zw_regid,
            fs_stencilref_regid: self.fs_stencilref_regid,
            fs_ij_regid: self.fs_ij_regid,
            reserved: self.reserved,
            vs_out_reg: self.vs_out_reg,
            vs_vpc_dst: self.vs_vpc_dst,
            vpc_interp_mode: self.vpc_interp_mode,
            vpc_ps_repl_mode: self.vpc_ps_repl_mode,
            varmask: self.varmask,
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_compute_linear_mip_layout(
    width0: u32,
    height0: u32,
    pixel_format: u16,
    mip_levels: u32,
    array_layers: u32,
    out_layout: *mut NmV2LinearMipLayout,
) -> i32 {
    guard_ffi(|| {
        if out_layout.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(ml) =
            compute_linear_mip_layout(width0, height0, pixel_format, mip_levels, array_layers)
        else {
            return NM_V2_ERR_UNSUPPORTED;
        };
        unsafe {
            *out_layout = NmV2LinearMipLayout {
                width0: ml.width0,
                height0: ml.height0,
                mip_levels: ml.mip_levels,
                array_layers: ml.array_layers,
                cpp: ml.cpp,
                pitchalign_shift: ml.pitchalign_shift,
                level_offset: ml.level_offset,
                level_pitch: ml.level_pitch,
                level_size: ml.level_size,
                layer_size_bytes: ml.layer_size_bytes,
                total_bo_bytes: ml.total_bo_bytes,
            };
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_use_resource(
    batch: *mut NmV2CommandBatch,
    res_id: u64,
    res_gen: u32,
    res_kind: u16,
    res_flags: u16,
    is_write: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || res_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let mask = if is_write != 0 {
            ACCESS_READ | ACCESS_WRITE
        } else {
            ACCESS_READ
        };
        p.use_resource(token_from_raw(res_id, res_gen, res_kind, res_flags), mask);
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_dispatch_compute_indirect(
    batch: *mut NmV2CommandBatch,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    lx: u32,
    ly: u32,
    lz: u32,
    num_wg_constid: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
) -> i32 {
    nm_v2_batch_dispatch_compute_indirect_ex(
        batch,
        ind_id,
        ind_gen,
        ind_kind,
        ind_flags,
        ind_offset,
        lx,
        ly,
        lz,
        num_wg_constid,
        bound_token_ids,
        bound_token_gens,
        bound_token_kinds,
        bound_offsets,
        bound_slots,
        bound_count,
        push_consts,
        push_const_bytes,
        0,
        0,
        0,
        0,
        0,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_dispatch_compute_indirect_ex(
    batch: *mut NmV2CommandBatch,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    lx: u32,
    ly: u32,
    lz: u32,
    num_wg_constid: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
    scratch_id: u64,
    scratch_gen: u32,
    scratch_kind: u16,
    scratch_flags: u16,
    scratch_offset: u64,
) -> i32 {
    nm_v2_batch_dispatch_compute_indirect_ex2(
        batch,
        ind_id,
        ind_gen,
        ind_kind,
        ind_flags,
        ind_offset,
        lx,
        ly,
        lz,
        num_wg_constid,
        bound_token_ids,
        bound_token_gens,
        bound_token_kinds,
        bound_offsets,
        bound_slots,
        std::ptr::null(),
        bound_count,
        push_consts,
        push_const_bytes,
        scratch_id,
        scratch_gen,
        scratch_kind,
        scratch_flags,
        scratch_offset,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_dispatch_compute_indirect_ex2(
    batch: *mut NmV2CommandBatch,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    lx: u32,
    ly: u32,
    lz: u32,
    num_wg_constid: u32,
    bound_token_ids: *const u64,
    bound_token_gens: *const u32,
    bound_token_kinds: *const u16,
    bound_offsets: *const u64,
    bound_slots: *const u32,
    bound_is_write: *const u8,
    bound_count: u32,
    push_consts: *const u8,
    push_const_bytes: u32,
    scratch_id: u64,
    scratch_gen: u32,
    scratch_kind: u16,
    scratch_flags: u16,
    scratch_offset: u64,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || ind_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        // C2-P1: Reject non-zero counts paired with NULL pointers.
        if bound_count > 0
            && (bound_token_ids.is_null()
                || bound_token_gens.is_null()
                || bound_token_kinds.is_null())
        {
            return NM_V2_ERR_INVALID_ARG;
        }
        if push_const_bytes > 0 && push_consts.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let mut ordered: Vec<(u32, NmResourceToken, u64, u32)> = Vec::new();
        if bound_count > 0 {
            for i in 0..bound_count as usize {
                let id = unsafe { *bound_token_ids.add(i) };
                let generation = unsafe { *bound_token_gens.add(i) };
                let kind = unsafe { *bound_token_kinds.add(i) };
                let offset = if !bound_offsets.is_null() {
                    unsafe { *bound_offsets.add(i) }
                } else {
                    0
                };
                let slot = if !bound_slots.is_null() {
                    unsafe { *bound_slots.add(i) }
                } else {
                    i as u32
                };
                let access = if bound_is_write.is_null() || unsafe { *bound_is_write.add(i) } != 0 {
                    ACCESS_READ | ACCESS_WRITE
                } else {
                    ACCESS_READ
                };
                if id != 0 {
                    ordered.push((slot, token_from_raw(id, generation, kind, 0), offset, access));
                }
            }
        }
        ordered.sort_by_key(|&(slot, _, _, _)| slot);
        let bound: Vec<(NmResourceToken, u32)> = ordered
            .iter()
            .map(|&(_, tok, _, access)| (tok, access))
            .collect();
        let pc = if push_const_bytes > 0 {
            unsafe { core::slice::from_raw_parts(push_consts, push_const_bytes as usize).to_vec() }
        } else {
            Vec::new()
        };
        let scratch = if scratch_id != 0 {
            Some((
                token_from_raw(scratch_id, scratch_gen, scratch_kind, scratch_flags),
                scratch_offset,
            ))
        } else {
            None
        };
        match p.dispatch_compute_indirect_with_scratch(
            token_from_raw(ind_id, ind_gen, ind_kind, ind_flags),
            ind_offset,
            [lx, ly, lz],
            num_wg_constid,
            None,
            bound,
            pc,
            scratch,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_draw_primitives_indirect(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    draw_count: u32,
    stride: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || ind_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(pt) = map_prim_type(prim_type) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.draw_primitives_indirect(
            pt,
            token_from_raw(ind_id, ind_gen, ind_kind, ind_flags),
            ind_offset,
            draw_count,
            stride,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_draw_indexed_primitives_indirect_ex(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    idx_id: u64,
    idx_gen: u32,
    idx_kind: u16,
    idx_flags: u16,
    idx_offset: u64,
    index_type: u32,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    draw_count: u32,
    stride: u32,
    prim_restart_flags: u32,
    prim_restart_index: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || idx_id == 0 || ind_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let Some(pt) = map_prim_type(prim_type) else {
            return NM_V2_ERR_INVALID_ARG;
        };
        let it = match index_type {
            0 => IndexType::UInt16,
            1 => IndexType::UInt32,
            _ => return NM_V2_ERR_INVALID_ARG,
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.draw_indexed_primitives_indirect_ex(
            pt,
            token_from_raw(idx_id, idx_gen, idx_kind, idx_flags),
            idx_offset,
            it,
            token_from_raw(ind_id, ind_gen, ind_kind, ind_flags),
            ind_offset,
            draw_count,
            stride,
            prim_restart_flags,
            prim_restart_index,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_draw_indexed_primitives_indirect(
    batch: *mut NmV2CommandBatch,
    prim_type: u32,
    idx_id: u64,
    idx_gen: u32,
    idx_kind: u16,
    idx_flags: u16,
    idx_offset: u64,
    index_type: u32,
    ind_id: u64,
    ind_gen: u32,
    ind_kind: u16,
    ind_flags: u16,
    ind_offset: u64,
    draw_count: u32,
    stride: u32,
) -> i32 {
    nm_v2_batch_draw_indexed_primitives_indirect_ex(
        batch,
        prim_type,
        idx_id,
        idx_gen,
        idx_kind,
        idx_flags,
        idx_offset,
        index_type,
        ind_id,
        ind_gen,
        ind_kind,
        ind_flags,
        ind_offset,
        draw_count,
        stride,
        0,
        0,
    )
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_blit_generate_mipmaps(
    batch: *mut NmV2CommandBatch,
    tex_id: u64,
    tex_gen: u32,
    tex_kind: u16,
    tex_flags: u16,
    mip_levels: u32,
    array_layers: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || tex_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.blit_generate_mipmaps(
            token_from_raw(tex_id, tex_gen, tex_kind, tex_flags),
            mip_levels,
            array_layers,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_signal_event(
    batch: *mut NmV2CommandBatch,
    ev_id: u64,
    ev_gen: u32,
    ev_kind: u16,
    ev_flags: u16,
    ev_offset: u64,
    value: u64,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let ev_tok = if ev_id != 0 {
            Some(token_from_raw(ev_id, ev_gen, ev_kind, ev_flags))
        } else {
            None
        };
        match p.signal_event(ev_tok, ev_offset, value) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

/// Record a 64-bit GPU `CP_ALWAYS_ON_COUNTER` (19.2 MHz) sample into `dst` at `dst_offset`
/// (8-byte aligned) at this point of the batch. Used for opt-in real GPU command-buffer times.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_write_timestamp(
    batch: *mut NmV2CommandBatch,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    dst_offset: u64,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || dst_id == 0 || (dst_offset & 7) != 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.write_timestamp(token_from_raw(dst_id, dst_gen, dst_kind, dst_flags), dst_offset);
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_wait_event(
    batch: *mut NmV2CommandBatch,
    ev_id: u64,
    ev_gen: u32,
    ev_kind: u16,
    ev_flags: u16,
    ev_offset: u64,
    value: u64,
    gpu_poll: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let ev_tok = if ev_id != 0 {
            Some(token_from_raw(ev_id, ev_gen, ev_kind, ev_flags))
        } else {
            None
        };
        match p.wait_event(ev_tok, ev_offset, value, gpu_poll != 0) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_fence_sync(
    batch: *mut NmV2CommandBatch,
    is_signal: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        p.fence_sync(is_signal != 0);
        NM_V2_OK
    })
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct NmV2RenderPipelineExt2 {
    pub vs_pvtmem_va: u64,
    pub fs_pvtmem_va: u64,
    pub vs_pvtmem_size_per_item: u32,
    pub vs_pvtmem_total_size: u32,
    pub fs_pvtmem_size_per_item: u32,
    pub fs_pvtmem_total_size: u32,
    pub vs_driver_param_offset_vec4: u32,
    pub vs_driver_param_dwords: u32,
    pub clip_mask: u32,
    pub clip_dist_03_loc: u32,
    pub clip_dist_47_loc: u32,
    pub ext2_flags: u32,
    pub reserved0: u32,
    pub reserved1: u32,
}

const _: () = assert!(
    core::mem::size_of::<NmV2RenderPipelineExt2>()
        == core::mem::size_of::<NmRenderPipelineExt2Payload>()
);

impl NmV2RenderPipelineExt2 {
    fn to_schema(self) -> NmRenderPipelineExt2Payload {
        NmRenderPipelineExt2Payload {
            vs_pvtmem_va: self.vs_pvtmem_va,
            fs_pvtmem_va: self.fs_pvtmem_va,
            vs_pvtmem_size_per_item: self.vs_pvtmem_size_per_item,
            vs_pvtmem_total_size: self.vs_pvtmem_total_size,
            fs_pvtmem_size_per_item: self.fs_pvtmem_size_per_item,
            fs_pvtmem_total_size: self.fs_pvtmem_total_size,
            vs_driver_param_offset_vec4: self.vs_driver_param_offset_vec4,
            vs_driver_param_dwords: self.vs_driver_param_dwords,
            clip_mask: self.clip_mask,
            clip_dist_03_loc: self.clip_dist_03_loc,
            clip_dist_47_loc: self.clip_dist_47_loc,
            ext2_flags: self.ext2_flags,
            reserved0: self.reserved0,
            reserved1: self.reserved1,
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_barrier(
    batch: *mut NmV2CommandBatch,
    flush_cache: u32,
    invalidate_cache: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let fb_fetch_only = flush_cache == 2;
        p.explicit_barrier_ex(flush_cache != 0, invalidate_cache != 0, fb_fetch_only);
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_bind_render_pipeline_mrt(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPipelineDesc,
    mrt_ext: *const NmV2RenderPipelineMrtExt,
) -> i32 {
    nm_v2_batch_bind_render_pipeline_full(batch, desc, mrt_ext, core::ptr::null())
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_bind_render_pipeline_full(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPipelineDesc,
    mrt_ext: *const NmV2RenderPipelineMrtExt,
    linkage_ext: *const NmV2RenderPipelineLinkageExt,
) -> i32 {
    nm_v2_batch_bind_render_pipeline_full_ext2(
        batch,
        desc,
        mrt_ext,
        linkage_ext,
        core::ptr::null(),
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
    )
}

fn build_render_pipeline_args(
    desc: *const NmV2RenderPipelineDesc,
    mrt_ext: *const NmV2RenderPipelineMrtExt,
    linkage_ext: *const NmV2RenderPipelineLinkageExt,
    ext2: *const NmV2RenderPipelineExt2,
    vs_pvt_id: u64,
    vs_pvt_gen: u32,
    vs_pvt_kind: u16,
    vs_pvt_flags: u16,
    fs_pvt_id: u64,
    fs_pvt_gen: u32,
    fs_pvt_kind: u16,
    fs_pvt_flags: u16,
) -> Result<
    (
        RenderPipelineState,
        Option<RenderPipelineMrtExt>,
        Option<NmRenderPipelineLinkageExtPayload>,
        Option<NmRenderPipelineExt2Payload>,
        PvtBos,
    ),
    i32,
> {
    if desc.is_null() {
        return Err(NM_V2_ERR_INVALID_ARG);
    }
    let d = unsafe { &*desc };
    if d.vs_token_id == 0 || d.fs_token_id == 0 {
        return Err(NM_V2_ERR_INVALID_ARG);
    }
    let pso = RenderPipelineState {
        vs_shader: token_from_raw(d.vs_token_id, d.vs_token_generation, d.vs_token_kind, d.vs_token_flags),
        vs_offset: d.vs_offset,
        vs_constlen_vec4s: d.vs_constlen_vec4s,
        vs_instrlen: d.vs_instrlen.max(1),
        vs_full_regs: d.vs_full_regs,
        vs_half_regs: d.vs_half_regs,
        vs_branchstack: d.vs_branchstack,
        vs_flags: d.vs_flags,
        fs_shader: token_from_raw(d.fs_token_id, d.fs_token_generation, d.fs_token_kind, d.fs_token_flags),
        fs_offset: d.fs_offset,
        fs_constlen_vec4s: d.fs_constlen_vec4s,
        fs_instrlen: d.fs_instrlen.max(1),
        fs_full_regs: d.fs_full_regs,
        fs_half_regs: d.fs_half_regs,
        fs_branchstack: d.fs_branchstack,
        fs_flags: d.fs_flags,
        vpc_stride: d.vpc_stride.max(4),
        pos_loc: d.pos_loc,
        psize_loc: d.psize_loc,
        num_nonpos_var: d.num_nonpos_var,
        vs_out_count: d.vs_out_count.max(1),
        vfd_vertex_regid: d.vfd_vertex_regid,
        vfd_instance_regid: d.vfd_instance_regid,
        ps_ij_persp_pixel_regid: d.ps_ij_persp_pixel_regid,
        vs_out_reg: d.vs_out_reg,
        vs_vpc_dst: d.vs_vpc_dst,
        cull_mode: map_cull_mode(d.cull_mode),
        front_facing_cw: d.front_facing_cw != 0,
        sample_count: d.sample_count.max(1),
        color_write_mask: d.color_write_mask & 0xF,
        blend_enable: d.blend_enable != 0,
        src_rgb_factor: map_blend_factor(d.src_rgb_factor),
        dst_rgb_factor: map_blend_factor(d.dst_rgb_factor),
        rgb_blend_op: map_blend_op(d.rgb_blend_op),
        src_alpha_factor: map_blend_factor(d.src_alpha_factor),
        dst_alpha_factor: map_blend_factor(d.dst_alpha_factor),
        alpha_blend_op: map_blend_op(d.alpha_blend_op),
        mrt0_format: d.mrt0_format as u16,
        ps_output_regid: d.ps_output_regid,
        ps_sysval_regs: d.ps_sysval_regs,
    };
    let ext = if !mrt_ext.is_null() {
        let e = unsafe { &*mrt_ext };
        if e.mrt_count > 8 {
            return Err(NM_V2_ERR_INVALID_ARG);
        }
        let mut mrts = [RenderPipelineMrtState::default(); 8];
        for (i, m) in e.mrts.iter().enumerate() {
            mrts[i] = RenderPipelineMrtState {
                pixel_format: m.pixel_format,
                color_write_mask: m.color_write_mask & 0xF,
                blend_enable: m.blend_enable != 0,
                src_rgb_factor: map_blend_factor(u32::from(m.src_rgb_factor)),
                dst_rgb_factor: map_blend_factor(u32::from(m.dst_rgb_factor)),
                rgb_blend_op: map_blend_op(u32::from(m.rgb_blend_op)),
                src_alpha_factor: map_blend_factor(u32::from(m.src_alpha_factor)),
                dst_alpha_factor: map_blend_factor(u32::from(m.dst_alpha_factor)),
                alpha_blend_op: map_blend_op(u32::from(m.alpha_blend_op)),
                ps_output_regid: m.ps_output_regid,
                ps_output_half: m.ps_output_half != 0,
            };
        }
        Some(RenderPipelineMrtExt {
            mrt_count: e.mrt_count,
            fs_depth_regid: e.fs_depth_regid,
            fs_smask_regid: e.fs_smask_regid,
            flags: e.flags,
            mrts,
        })
    } else {
        None
    };
    let link = if !linkage_ext.is_null() {
        let l = unsafe { *linkage_ext };
        if l.sp_out_reg_count > 16 || l.sp_vpc_dst_count > 8 || l.fs_fragcoord_compmask > 0xF {
            return Err(NM_V2_ERR_INVALID_ARG);
        }
        Some(l.to_schema())
    } else {
        None
    };
    let ext2_opt = if !ext2.is_null() {
        let e2 = unsafe { *ext2 };
        Some(e2.to_schema())
    } else {
        None
    };
    let mut ext2_bos = PvtBos::default();
    if vs_pvt_id != 0 {
        ext2_bos.push(token_from_raw(vs_pvt_id, vs_pvt_gen, vs_pvt_kind, vs_pvt_flags));
    }
    if fs_pvt_id != 0 && (fs_pvt_id != vs_pvt_id || fs_pvt_gen != vs_pvt_gen) {
        ext2_bos.push(token_from_raw(fs_pvt_id, fs_pvt_gen, fs_pvt_kind, fs_pvt_flags));
    }
    Ok((pso, ext, link, ext2_opt, ext2_bos))
}

/// The (at most two) VS/FS private-memory BOs of a render pipeline bind, without a heap list.
#[derive(Clone, Copy)]
struct PvtBos {
    toks: [NmResourceToken; 2],
    len: usize,
}

impl Default for PvtBos {
    fn default() -> Self {
        let none = token_from_raw(0, 0, 0, 0);
        Self { toks: [none; 2], len: 0 }
    }
}

impl PvtBos {
    fn push(&mut self, tok: NmResourceToken) {
        self.toks[self.len] = tok;
        self.len += 1;
    }

    fn as_slice(&self) -> &[NmResourceToken] {
        &self.toks[..self.len]
    }
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_bind_render_pipeline_full_ext2(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPipelineDesc,
    mrt_ext: *const NmV2RenderPipelineMrtExt,
    linkage_ext: *const NmV2RenderPipelineLinkageExt,
    ext2: *const NmV2RenderPipelineExt2,
    vs_pvt_id: u64,
    vs_pvt_gen: u32,
    vs_pvt_kind: u16,
    vs_pvt_flags: u16,
    fs_pvt_id: u64,
    fs_pvt_gen: u32,
    fs_pvt_kind: u16,
    fs_pvt_flags: u16,
    fill_mode: u32,
) -> i32 {
    nm_v2_batch_bind_render_pipeline_full_ext2_sds(
        batch,
        desc,
        mrt_ext,
        linkage_ext,
        ext2,
        vs_pvt_id,
        vs_pvt_gen,
        vs_pvt_kind,
        vs_pvt_flags,
        fs_pvt_id,
        fs_pvt_gen,
        fs_pvt_kind,
        fs_pvt_flags,
        fill_mode,
        0,
        0,
        0,
        0,
        0,
        0,
    )
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_bind_render_pipeline_full_ext2_sds(
    batch: *mut NmV2CommandBatch,
    desc: *const NmV2RenderPipelineDesc,
    mrt_ext: *const NmV2RenderPipelineMrtExt,
    linkage_ext: *const NmV2RenderPipelineLinkageExt,
    ext2: *const NmV2RenderPipelineExt2,
    vs_pvt_id: u64,
    vs_pvt_gen: u32,
    vs_pvt_kind: u16,
    vs_pvt_flags: u16,
    fs_pvt_id: u64,
    fs_pvt_gen: u32,
    fs_pvt_kind: u16,
    fs_pvt_flags: u16,
    fill_mode: u32,
    sds_va: u64,
    sds_dwords: u32,
    sds_bo_id: u64,
    sds_bo_gen: u32,
    sds_bo_kind: u16,
    sds_bo_flags: u16,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let (pso, ext, link, ext2_opt, ext2_bos) = match build_render_pipeline_args(
            desc,
            mrt_ext,
            linkage_ext,
            ext2,
            vs_pvt_id,
            vs_pvt_gen,
            vs_pvt_kind,
            vs_pvt_flags,
            fs_pvt_id,
            fs_pvt_gen,
            fs_pvt_kind,
            fs_pvt_flags,
        ) {
            Ok(v) => v,
            Err(rc) => return rc,
        };
        let sds_bo = if sds_bo_id != 0 {
            Some(token_from_raw(sds_bo_id, sds_bo_gen, sds_bo_kind, sds_bo_flags))
        } else {
            None
        };
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.bind_render_pipeline_sds_slice(
            pso,
            ext,
            link,
            ext2_opt,
            ext2_bos.as_slice(),
            fill_mode,
            sds_va,
            sds_dwords,
            sds_bo,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

pub const NM_V2_DRAW_BUNDLE_BIND_PIPELINE: u32 = 1 << 0;
pub const NM_V2_DRAW_BUNDLE_FS_PREFETCH: u32 = 1 << 1;
pub const NM_V2_DRAW_BUNDLE_VIEWPORTS: u32 = 1 << 2;
pub const NM_V2_DRAW_BUNDLE_BLEND_COLOR: u32 = 1 << 3;
pub const NM_V2_DRAW_BUNDLE_DEPTH_BIAS: u32 = 1 << 4;
pub const NM_V2_DRAW_BUNDLE_DEPTH_STENCIL: u32 = 1 << 5;
pub const NM_V2_DRAW_BUNDLE_BINDLESS_0: u32 = 1 << 6;
pub const NM_V2_DRAW_BUNDLE_BINDLESS_1: u32 = 1 << 7;
pub const NM_V2_DRAW_BUNDLE_VS_UBO: u32 = 1 << 8;
pub const NM_V2_DRAW_BUNDLE_FS_UBO: u32 = 1 << 9;
pub const NM_V2_DRAW_BUNDLE_VS_CONSTS: u32 = 1 << 10;
pub const NM_V2_DRAW_BUNDLE_FS_CONSTS: u32 = 1 << 11;
pub const NM_V2_DRAW_BUNDLE_VERTEX_BUFFERS: u32 = 1 << 12;
pub const NM_V2_DRAW_BUNDLE_FB_FETCH_BARRIER: u32 = 1 << 13;
pub const NM_V2_DRAW_BUNDLE_DRAW_DIRECT: u32 = 1 << 14;
pub const NM_V2_DRAW_BUNDLE_DRAW_INDEXED: u32 = 1 << 15;

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NmV2BindlessBundleSlot {
    pub slot: u32,
    pub ref_count: u32,
    pub pool_id: u64,
    pub pool_gen: u32,
    pub pool_kind: u16,
    pub pool_flags: u16,
    pub pool_offset: u64,
    pub pool_slice_bytes: u64,
    pub ref_ids: *const u64,
    pub ref_gens: *const u32,
    pub ref_kinds: *const u16,
    pub ref_flags: *const u16,
    pub ref_is_write: *const u8,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct NmV2DrawBundle {
    pub flags: u32,
    pub fill_mode: u32,
    // Pipeline + optional SDS
    pub pipe_desc: *const NmV2RenderPipelineDesc,
    pub mrt_ext: *const NmV2RenderPipelineMrtExt,
    pub linkage_ext: *const NmV2RenderPipelineLinkageExt,
    pub ext2: *const NmV2RenderPipelineExt2,
    pub vs_pvt_id: u64,
    pub vs_pvt_gen: u32,
    pub vs_pvt_kind: u16,
    pub vs_pvt_flags: u16,
    pub fs_pvt_id: u64,
    pub fs_pvt_gen: u32,
    pub fs_pvt_kind: u16,
    pub fs_pvt_flags: u16,
    pub sds_va: u64,
    pub sds_dwords: u32,
    pub _pad_sds: u32,
    pub sds_bo_id: u64,
    pub sds_bo_gen: u32,
    pub sds_bo_kind: u16,
    pub sds_bo_flags: u16,
    // FS prefetch
    pub fs_prefetch: *const NmV2FsPrefetchDesc,
    // Viewports & scissors (1..16)
    pub viewports: *const NmV2ViewportScissorEntry,
    pub viewport_count: u32,
    // Depth bias
    pub depth_clip_clamp: u32,
    pub depth_bias: f32,
    pub depth_slope_scale: f32,
    pub depth_bias_clamp: f32,
    pub depth_bias_flags: u32,
    // Blend color
    pub blend_color: [f32; 4],
    // Depth-stencil
    pub depth_test_enable: u32,
    pub depth_write_enable: u32,
    pub depth_compare_func: u32,
    pub stencil_enable: u32,
    pub stencil_front_word: u32,
    pub stencil_back_word: u32,
    pub stencil_front_read_mask: u8,
    pub stencil_back_read_mask: u8,
    pub stencil_front_write_mask: u8,
    pub stencil_back_write_mask: u8,
    pub stencil_front_ref: u8,
    pub stencil_back_ref: u8,
    pub _pad_ds: [u8; 2],
    // Graphics bindless slots (up to 2: set 0 + set 1)
    pub bindless: [NmV2BindlessBundleSlot; 2],
    // Embedded VS / FS constant UBOs
    pub vs_ubo_idx: u32,
    pub fs_ubo_idx: u32,
    pub vs_ubo_id: u64,
    pub vs_ubo_gen: u32,
    pub vs_ubo_kind: u16,
    pub vs_ubo_flags: u16,
    pub vs_ubo_offset: u64,
    pub vs_ubo_size: u64,
    pub fs_ubo_id: u64,
    pub fs_ubo_gen: u32,
    pub fs_ubo_kind: u16,
    pub fs_ubo_flags: u16,
    pub fs_ubo_offset: u64,
    pub fs_ubo_size: u64,
    // Immediate VS / FS constants
    pub vs_consts_dst_off_vec4s: u32,
    pub vs_consts_byte_len: u32,
    pub vs_consts_data: *const u8,
    pub fs_consts_dst_off_vec4s: u32,
    pub fs_consts_byte_len: u32,
    pub fs_consts_data: *const u8,
    // Vertex buffers
    pub vertex_bindings: *const NmV2VertexBindingDesc,
    pub vertex_binding_sizes: *const u64,
    pub vertex_attrs: *const NmV2VertexAttrDesc,
    pub vertex_binding_count: u32,
    pub vertex_attr_count: u32,
    // Optional direct or indexed draw
    pub draw_prim_type: u32,
    pub draw_vertex_start: u32,
    pub draw_count: u32,
    pub draw_instance_count: u32,
    pub draw_base_instance: u32,
    pub draw_vertex_offset: i32,
    pub draw_index_type: u32,
    pub draw_idx_id: u64,
    pub draw_idx_gen: u32,
    pub draw_idx_kind: u16,
    pub draw_idx_flags: u16,
    pub draw_idx_offset: u64,
    pub draw_prim_restart_flags: u32,
    pub draw_prim_restart_index: u32,
}

/// Bindless table references passed across the FFI as parallel arrays (validated, borrowed for
/// the duration of the call).
#[derive(Clone, Copy)]
struct BindlessRefs<'a> {
    ids: &'a [u64],
    gens: &'a [u32],
    kinds: &'a [u16],
    flags: &'a [u16],
    writes: Option<&'a [u8]>,
}

impl<'a> BindlessRefs<'a> {
    /// Validates the arrays (`count <= MAX_BINDLESS_REFS`, non-null when `count > 0`).
    fn from_raw(
        ids: *const u64,
        gens: *const u32,
        kinds: *const u16,
        flags: *const u16,
        is_write: *const u8,
        count: u32,
    ) -> Result<Self, i32> {
        if count > MAX_BINDLESS_REFS {
            return Err(NM_V2_ERR_INVALID_ARG);
        }
        if count == 0 {
            return Ok(Self { ids: &[], gens: &[], kinds: &[], flags: &[], writes: None });
        }
        if ids.is_null() || gens.is_null() || kinds.is_null() || flags.is_null() {
            return Err(NM_V2_ERR_INVALID_ARG);
        }
        let n = count as usize;
        Ok(unsafe {
            Self {
                ids: std::slice::from_raw_parts(ids, n),
                gens: std::slice::from_raw_parts(gens, n),
                kinds: std::slice::from_raw_parts(kinds, n),
                flags: std::slice::from_raw_parts(flags, n),
                writes: if is_write.is_null() {
                    None
                } else {
                    Some(std::slice::from_raw_parts(is_write, n))
                },
            }
        })
    }

    /// The referenced resources with their access masks, skipping null (id 0) entries.
    fn iter(self) -> impl Iterator<Item = (NmResourceToken, u32)> + 'a {
        (0..self.ids.len()).filter(move |&i| self.ids[i] != 0).map(move |i| {
            let access = if self.writes.is_some_and(|w| w[i] != 0) {
                ACCESS_READ | ACCESS_WRITE
            } else {
                ACCESS_READ
            };
            (
                token_from_raw(self.ids[i], self.gens[i], self.kinds[i], self.flags[i]),
                access,
            )
        })
    }
}

fn parse_bindless_slot(
    slot: &NmV2BindlessBundleSlot,
) -> Result<(u32, NmResourceToken, u64, u64, BindlessRefs<'_>), i32> {
    if slot.pool_id == 0 {
        return Err(NM_V2_ERR_INVALID_ARG);
    }
    let refs = BindlessRefs::from_raw(
        slot.ref_ids,
        slot.ref_gens,
        slot.ref_kinds,
        slot.ref_flags,
        slot.ref_is_write,
        slot.ref_count,
    )?;
    Ok((
        slot.slot,
        token_from_raw(slot.pool_id, slot.pool_gen, slot.pool_kind, slot.pool_flags),
        slot.pool_offset,
        slot.pool_slice_bytes,
        refs,
    ))
}

/// Collapses all per-draw state updates + draw call into a single FFI boundary & `CommandPlan`
/// lock acquisition (`nm04a` Pillar 4), producing a byte-identical `CommandBatch` to unbundled calls.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_commit_draw_bundle(
    batch: *mut NmV2CommandBatch,
    bundle: *const NmV2DrawBundle,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || bundle.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let bnd = unsafe { &*bundle };
        let f = bnd.flags;
        if (f & NM_V2_DRAW_BUNDLE_DRAW_DIRECT) != 0 && (f & NM_V2_DRAW_BUNDLE_DRAW_INDEXED) != 0 {
            return NM_V2_ERR_INVALID_ARG;
        }

        // Pre-validate & unpack all optional sections BEFORE acquiring `b.plan` lock.
        let pipe_args = if (f & NM_V2_DRAW_BUNDLE_BIND_PIPELINE) != 0 {
            match build_render_pipeline_args(
                bnd.pipe_desc,
                bnd.mrt_ext,
                bnd.linkage_ext,
                bnd.ext2,
                bnd.vs_pvt_id,
                bnd.vs_pvt_gen,
                bnd.vs_pvt_kind,
                bnd.vs_pvt_flags,
                bnd.fs_pvt_id,
                bnd.fs_pvt_gen,
                bnd.fs_pvt_kind,
                bnd.fs_pvt_flags,
            ) {
                Ok(v) => Some(v),
                Err(rc) => return rc,
            }
        } else {
            None
        };

        let prefetch_pl = if (f & NM_V2_DRAW_BUNDLE_FS_PREFETCH) != 0 {
            if bnd.fs_prefetch.is_null() {
                return NM_V2_ERR_INVALID_ARG;
            }
            let d = unsafe { &*bnd.fs_prefetch };
            if d.count > 4 {
                return NM_V2_ERR_INVALID_ARG;
            }
            let mut pl = NmFsPrefetchPayload {
                count: d.count,
                ij_write_disable: d.ij_write_disable,
                end_of_quad: d.end_of_quad,
                reserved: 0,
                cmds: [NmFsPrefetchCmd::default(); 4],
            };
            for i in 0..d.count as usize {
                let c = d.cmds[i];
                pl.cmds[i] = NmFsPrefetchCmd {
                    samp_bindless_id: c.samp_bindless_id,
                    tex_bindless_id: c.tex_bindless_id,
                    src: c.src,
                    samp_id: c.samp_id,
                    tex_id: c.tex_id,
                    dst: c.dst,
                    wrmask: c.wrmask,
                    half_precision: c.half_precision,
                    bindless: c.bindless,
                    cmd: c.cmd,
                    reserved: 0,
                };
            }
            Some(pl)
        } else {
            None
        };

        let vp_mapped = if (f & NM_V2_DRAW_BUNDLE_VIEWPORTS) != 0 {
            if bnd.viewports.is_null() || bnd.viewport_count == 0 || bnd.viewport_count > 16 {
                return NM_V2_ERR_INVALID_ARG;
            }
            let slice = unsafe { core::slice::from_raw_parts(bnd.viewports, bnd.viewport_count as usize) };
            let mut mapped = [(
                ViewportRect { origin_x: 0.0, origin_y: 0.0, width: 0.0, height: 0.0, znear: 0.0, zfar: 0.0 },
                ScissorRect { x: 0, y: 0, width: 0, height: 0 },
                0u32,
            ); 16];
            for (dst, e) in mapped.iter_mut().zip(slice) {
                if e.viewport_index >= 16 {
                    return NM_V2_ERR_INVALID_ARG;
                }
                *dst = (
                    ViewportRect {
                        origin_x: e.origin_x,
                        origin_y: e.origin_y,
                        width: e.width,
                        height: e.height,
                        znear: e.znear,
                        zfar: e.zfar,
                    },
                    ScissorRect {
                        x: e.scissor_x,
                        y: e.scissor_y,
                        width: e.scissor_w,
                        height: e.scissor_h,
                    },
                    e.viewport_index,
                );
            }
            Some((mapped, slice.len()))
        } else {
            None
        };

        let bl0 = if (f & NM_V2_DRAW_BUNDLE_BINDLESS_0) != 0 {
            match parse_bindless_slot(&bnd.bindless[0]) {
                Ok(v) => Some(v),
                Err(rc) => return rc,
            }
        } else {
            None
        };
        let bl1 = if (f & NM_V2_DRAW_BUNDLE_BINDLESS_1) != 0 {
            match parse_bindless_slot(&bnd.bindless[1]) {
                Ok(v) => Some(v),
                Err(rc) => return rc,
            }
        } else {
            None
        };

        if (f & NM_V2_DRAW_BUNDLE_VS_UBO) != 0 && (bnd.vs_ubo_id == 0 || bnd.vs_ubo_size == 0) {
            return NM_V2_ERR_INVALID_ARG;
        }
        if (f & NM_V2_DRAW_BUNDLE_FS_UBO) != 0 && (bnd.fs_ubo_id == 0 || bnd.fs_ubo_size == 0) {
            return NM_V2_ERR_INVALID_ARG;
        }
        let vs_consts = if (f & NM_V2_DRAW_BUNDLE_VS_CONSTS) != 0 {
            if bnd.vs_consts_byte_len == 0 || bnd.vs_consts_data.is_null() {
                return NM_V2_ERR_INVALID_ARG;
            }
            Some(unsafe {
                core::slice::from_raw_parts(bnd.vs_consts_data, bnd.vs_consts_byte_len as usize)
            })
        } else {
            None
        };
        let fs_consts = if (f & NM_V2_DRAW_BUNDLE_FS_CONSTS) != 0 {
            if bnd.fs_consts_byte_len == 0 || bnd.fs_consts_data.is_null() {
                return NM_V2_ERR_INVALID_ARG;
            }
            Some(unsafe {
                core::slice::from_raw_parts(bnd.fs_consts_data, bnd.fs_consts_byte_len as usize)
            })
        } else {
            None
        };

        let vb_args = if (f & NM_V2_DRAW_BUNDLE_VERTEX_BUFFERS) != 0 {
            if bnd.vertex_binding_count > 16
                || bnd.vertex_attr_count > 16
                || (bnd.vertex_binding_count > 0 && bnd.vertex_bindings.is_null())
                || (bnd.vertex_attr_count > 0 && bnd.vertex_attrs.is_null())
            {
                return NM_V2_ERR_INVALID_ARG;
            }
            match VertexInput::from_raw(
                bnd.vertex_bindings,
                bnd.vertex_binding_sizes,
                bnd.vertex_binding_count,
                bnd.vertex_attrs,
                bnd.vertex_attr_count,
            ) {
                Ok(v) => Some(v),
                Err(rc) => return rc,
            }
        } else {
            None
        };

        let draw_pt = if (f & (NM_V2_DRAW_BUNDLE_DRAW_DIRECT | NM_V2_DRAW_BUNDLE_DRAW_INDEXED)) != 0 {
            let Some(pt) = map_prim_type(bnd.draw_prim_type) else {
                return NM_V2_ERR_INVALID_ARG;
            };
            Some(pt)
        } else {
            None
        };
        let draw_it = if (f & NM_V2_DRAW_BUNDLE_DRAW_INDEXED) != 0 {
            if bnd.draw_idx_id == 0 {
                return NM_V2_ERR_INVALID_ARG;
            }
            match bnd.draw_index_type {
                0 => Some(IndexType::UInt16),
                1 => Some(IndexType::UInt32),
                _ => return NM_V2_ERR_INVALID_ARG,
            }
        } else {
            None
        };

        // Single Mutex lock acquisition + atomic transactional rollback (`#912` P1-5): if any
        // sub-op fails, `CommandPlan::run_transactional` reverts both `ops` and `explicit_leases`.
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };

        let tx_res: Result<(), i32> = p.run_transactional(|p| {
            if let Some((pso, ext, link, ext2_opt, ext2_bos)) = pipe_args {
                let sds_bo = if bnd.sds_bo_id != 0 {
                    Some(token_from_raw(
                        bnd.sds_bo_id,
                        bnd.sds_bo_gen,
                        bnd.sds_bo_kind,
                        bnd.sds_bo_flags,
                    ))
                } else {
                    None
                };
                if p.bind_render_pipeline_sds_slice(
                    pso,
                    ext,
                    link,
                    ext2_opt,
                    ext2_bos.as_slice(),
                    bnd.fill_mode,
                    bnd.sds_va,
                    bnd.sds_dwords,
                    sds_bo,
                )
                .is_err()
                {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some(pf) = prefetch_pl {
                if p.set_fs_prefetch(pf).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some((vps, n)) = vp_mapped {
                let vps = &vps[..n];
                if vps.len() == 1 {
                    let (vp, sc, idx) = vps[0];
                    if p.set_viewport_and_scissor(vp, sc, idx).is_err() {
                        return Err(NM_V2_ERR_PLAN);
                    }
                } else if p.set_viewports_and_scissors_slice(vps).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if (f & NM_V2_DRAW_BUNDLE_BLEND_COLOR) != 0
                && p.set_blend_color(bnd.blend_color).is_err()
            {
                return Err(NM_V2_ERR_PLAN);
            }
            if (f & NM_V2_DRAW_BUNDLE_DEPTH_BIAS) != 0
                && p.set_depth_bias(
                    bnd.depth_bias,
                    bnd.depth_slope_scale,
                    bnd.depth_bias_clamp,
                    bnd.depth_clip_clamp != 0,
                    bnd.depth_bias_flags,
                )
                .is_err()
            {
                return Err(NM_V2_ERR_PLAN);
            }
            if (f & NM_V2_DRAW_BUNDLE_DEPTH_STENCIL) != 0 {
                let ds = DepthStencilState {
                    depth_test_enable: bnd.depth_test_enable != 0,
                    depth_write_enable: bnd.depth_write_enable != 0,
                    depth_compare_func: map_compare_func(bnd.depth_compare_func),
                    stencil_enable: bnd.stencil_enable != 0,
                    stencil_front_word: bnd.stencil_front_word,
                    stencil_back_word: bnd.stencil_back_word,
                    stencil_read_mask: bnd.stencil_front_read_mask,
                    stencil_back_read_mask: bnd.stencil_back_read_mask,
                    stencil_write_mask: bnd.stencil_front_write_mask,
                    stencil_back_write_mask: bnd.stencil_back_write_mask,
                    stencil_ref: bnd.stencil_front_ref,
                    stencil_back_ref: bnd.stencil_back_ref,
                };
                if p.set_depth_stencil_state(ds).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some((slot, pool_tok, off, sz, refs)) = bl0 {
                if p.set_graphics_bindless_at_iter(slot, pool_tok, off, sz, refs.iter()).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some((slot, pool_tok, off, sz, refs)) = bl1 {
                if p.set_graphics_bindless_at_iter(slot, pool_tok, off, sz, refs.iter()).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if (f & NM_V2_DRAW_BUNDLE_VS_UBO) != 0
                && p.set_shader_ubo(
                    0,
                    bnd.vs_ubo_idx,
                    token_from_raw(bnd.vs_ubo_id, bnd.vs_ubo_gen, bnd.vs_ubo_kind, bnd.vs_ubo_flags),
                    bnd.vs_ubo_offset,
                    bnd.vs_ubo_size,
                )
                .is_err()
            {
                return Err(NM_V2_ERR_PLAN);
            }
            if (f & NM_V2_DRAW_BUNDLE_FS_UBO) != 0
                && p.set_shader_ubo(
                    4,
                    bnd.fs_ubo_idx,
                    token_from_raw(bnd.fs_ubo_id, bnd.fs_ubo_gen, bnd.fs_ubo_kind, bnd.fs_ubo_flags),
                    bnd.fs_ubo_offset,
                    bnd.fs_ubo_size,
                )
                .is_err()
            {
                return Err(NM_V2_ERR_PLAN);
            }
            if let Some(data) = vs_consts {
                if p.set_graphics_constants_slice(0, bnd.vs_consts_dst_off_vec4s, data).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some(data) = fs_consts {
                if p.set_graphics_constants_slice(4, bnd.fs_consts_dst_off_vec4s, data).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if let Some(vi) = vb_args {
                if p.set_vertex_buffers_slice(vi.bindings(), vi.sizes(), vi.attrs()).is_err() {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            if (f & NM_V2_DRAW_BUNDLE_FB_FETCH_BARRIER) != 0 {
                p.explicit_barrier_ex(true, true, false);
            }
            if (f & NM_V2_DRAW_BUNDLE_DRAW_DIRECT) != 0 {
                if p.draw_primitives(
                    draw_pt.unwrap(),
                    bnd.draw_vertex_start,
                    bnd.draw_count,
                    bnd.draw_instance_count,
                    bnd.draw_base_instance,
                )
                .is_err()
                {
                    return Err(NM_V2_ERR_PLAN);
                }
            } else if (f & NM_V2_DRAW_BUNDLE_DRAW_INDEXED) != 0 {
                if p.draw_indexed_primitives_ex(
                    draw_pt.unwrap(),
                    token_from_raw(bnd.draw_idx_id, bnd.draw_idx_gen, bnd.draw_idx_kind, bnd.draw_idx_flags),
                    bnd.draw_idx_offset,
                    draw_it.unwrap(),
                    bnd.draw_count,
                    bnd.draw_instance_count,
                    bnd.draw_vertex_offset,
                    bnd.draw_base_instance,
                    bnd.draw_prim_restart_flags,
                    bnd.draw_prim_restart_index,
                )
                .is_err()
                {
                    return Err(NM_V2_ERR_PLAN);
                }
            }
            Ok(())
        });
        match tx_res {
            Ok(()) => NM_V2_OK,
            Err(rc) => rc,
        }
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_set_depth_bias(
    batch: *mut NmV2CommandBatch,
    depth_bias: f32,
    slope_scale: f32,
    clamp: f32,
    depth_clip_clamp: u32,
    flags: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.set_depth_bias(depth_bias, slope_scale, clamp, depth_clip_clamp != 0, flags) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_blit_copy_buffer_to_texture(
    batch: *mut NmV2CommandBatch,
    src_id: u64,
    src_gen: u32,
    src_kind: u16,
    src_flags: u16,
    src_offset: u64,
    src_bpr: u32,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    dst_tex_byte_offset: u64,
    dst_tex_w: u32,
    dst_tex_h: u32,
    dst_tex_stride: u32,
    origin_x: u32,
    origin_y: u32,
    copy_w: u32,
    copy_h: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || src_id == 0 || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.blit_copy_buffer_to_texture(
            token_from_raw(src_id, src_gen, src_kind, src_flags),
            src_offset,
            src_bpr,
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            dst_tex_byte_offset,
            dst_tex_w,
            dst_tex_h,
            dst_tex_stride,
            origin_x,
            origin_y,
            copy_w,
            copy_h,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

#[unsafe(no_mangle)]
#[allow(clippy::too_many_arguments)]
pub extern "C" fn nm_v2_batch_blit_copy_texture_to_buffer(
    batch: *mut NmV2CommandBatch,
    src_id: u64,
    src_gen: u32,
    src_kind: u16,
    src_flags: u16,
    src_tex_byte_offset: u64,
    src_tex_w: u32,
    src_tex_h: u32,
    src_tex_stride: u32,
    origin_x: u32,
    origin_y: u32,
    copy_w: u32,
    copy_h: u32,
    dst_id: u64,
    dst_gen: u32,
    dst_kind: u16,
    dst_flags: u16,
    dst_offset: u64,
    dst_bpr: u32,
) -> i32 {
    guard_ffi(|| {
        if batch.is_null() || src_id == 0 || dst_id == 0 {
            return NM_V2_ERR_INVALID_ARG;
        }
        let b = unsafe { &*batch };
        let Ok(mut p) = b.plan.lock() else {
            return NM_V2_ERR_FAULT;
        };
        match p.blit_copy_texture_to_buffer(
            token_from_raw(src_id, src_gen, src_kind, src_flags),
            src_tex_byte_offset,
            src_tex_w,
            src_tex_h,
            src_tex_stride,
            origin_x,
            origin_y,
            copy_w,
            copy_h,
            token_from_raw(dst_id, dst_gen, dst_kind, dst_flags),
            dst_offset,
            dst_bpr,
        ) {
            Ok(()) => NM_V2_OK,
            Err(_) => NM_V2_ERR_PLAN,
        }
    })
}

/// Freezes the planned batch -> validates -> runs C `csf-mali-v11` emitter directly into the
/// persistent Mali CSF slab ring -> flushes required caches -> submits via `Tb375fcMali`!
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_commit(
    dev: *mut NmV2Device,
    batch: *mut NmV2CommandBatch,
    out_fence_value: *mut u64,
) -> i32 {
    batch_commit_impl(dev, batch, &[], out_fence_value)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_batch_commit_with_seeds(
    dev: *mut NmV2Device,
    batch: *mut NmV2CommandBatch,
    import_seeds: *const NmV2ImportSeed,
    import_seed_count: u32,
    out_fence_value: *mut u64,
) -> i32 {
    guard_ffi(|| {
        if import_seed_count > 0 && import_seeds.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let seeds = if import_seed_count == 0 {
            &[]
        } else {
            unsafe { core::slice::from_raw_parts(import_seeds, import_seed_count as usize) }
        };
        batch_commit_impl(dev, batch, seeds, out_fence_value)
    })
}

fn batch_commit_impl(
    dev: *mut NmV2Device,
    batch: *mut NmV2CommandBatch,
    import_seeds: &[NmV2ImportSeed],
    out_fence_value: *mut u64,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || batch.is_null() || out_fence_value.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            *out_fence_value = 0;
        }
        let d = unsafe { &*dev };
        let b = unsafe { &*batch };
        if b.owner_device_id != d.device_id {
            return NM_V2_ERR_INVALID_ARG;
        }
        let next_id = d.next_batch_id.fetch_add(1, Ordering::Relaxed);
        let mut replacement = CommandPlan::new(
            next_id,
            BackendKind::XnuMali,
            0,
            XNU_BATCH_FLAGS,
        );
        replacement.set_ib_limits(
            MALI_MAX_DWORDS_PER_IB,
            MALI_MAX_BO_REFS_PER_IB,
            MALI_MAX_RELOCS_PER_IB,
        );
        replacement.set_chip_id(d.chip_id);
        let mut taken_plan = {
            let Ok(mut p) = b.plan.lock() else {
                return NM_V2_ERR_FAULT;
            };
            core::mem::replace(&mut *p, replacement)
        };

        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let t_commit_0 = prof_read_cntvct();

        // Phase 1 (locked): drain queued CPU writes, resolve registry/hazards/cache ownership.
        let (as_gen, prepared) = {
            let Ok(mut g) = d.inner.lock() else {
                return NM_V2_ERR_FAULT;
            };
            d.drain_pending_cpu_writes(&mut g);
            // v16: Honor live `IOSurfaceGetSeed()` snapshots passed from ObjC commit so any
            // cross-process CPU modification of a cached IOSurface root marks it `CpuDirty`
            // while unchanged IOSurfaces (and all their `NM_RES_TEXTURE_VIEW` aliases) skip
            // redundant per-frame `dc cvac` cleans!
            for s in import_seeds {
                if s.token_id == 0 {
                    continue;
                }
                match g.iosurface_seeds.get_mut(&s.token_id) {
                    Some(prev) => {
                        if *prev != s.seed {
                            *prev = s.seed;
                            g.cache.mark_cpu_written(NmResourceToken {
                                id: s.token_id,
                                generation: 0,
                                kind: 0,
                                flags: 0,
                            });
                        }
                    }
                    None => {
                        g.iosurface_seeds.insert(s.token_id, s.seed);
                    }
                }
            }
            g.last_error.clear();
            let as_gen = g.backend.address_space_generation();
            let pooled_vecs = g.prepared_vecs_pool.pop().unwrap_or_default();
            let prepared_res = {
                let DeviceInner {
                    ref registry,
                    ref mut cache,
                    ref mut prepare_scratch,
                    ..
                } = *g;
                let _ = metal_plan::take_last_reject_detail();
                taken_plan.prepare_inprocess_in_place_with_scratch(
                    registry,
                    cache,
                    as_gen,
                    prepare_scratch,
                    pooled_vecs,
                )
            };
            g.checkin_plan(taken_plan);
            let prepared = match prepared_res {
                Ok(p) => p,
                Err(e) => {
                    g.last_error = match metal_plan::take_last_reject_detail() {
                        Some(detail) => format!("prepare_inprocess failed: {:?} ({})", e, detail),
                        None => format!("prepare_inprocess failed: {:?}", e),
                    };
                    return NM_V2_ERR_PLAN;
                }
            };
            (as_gen, prepared)
        };
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let t_commit_1 = prof_read_cntvct();

        // Phase 2 (unlocked): serialize wire CommandBatch bytes and return output vecs for pooling.
        let (mut frozen, returned_vecs) = match prepared.serialize_inprocess_returning_vecs() {
            Ok(pair) => pair,
            Err(e) => {
                if let Ok(mut g) = d.inner.lock() {
                    g.last_error = format!("serialize_inprocess failed: {:?}", e);
                }
                return NM_V2_ERR_PLAN;
            }
        };
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let t_commit_2 = prof_read_cntvct();

        // Phase 3 (locked): cache maintenance, lease verification, CSF v11 emission into the
        // persistent slab ring, static_bo flush (if new blend/preload shaders compiled), submit.
        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        if g.prepared_vecs_pool.len() < MAX_POOLED_PLANS && returned_vecs.is_poolable() {
            g.prepared_vecs_pool.push(returned_vecs);
        }
        d.drain_pending_cpu_writes(&mut g);

        let mut clean_roots: Vec<NmResourceToken> = Vec::new();
        for action in &frozen.required_cache_actions {
            if let CacheAction::MakeGpuVisible(tok) = *action {
                let root_tok = g.root_bo_token(tok);
                if !clean_roots.iter().any(|r| r.id == root_tok.id) {
                    clean_roots.push(root_tok);
                }
            }
        }
        let mut extra_clean_calls = 0u64;
        let mut extra_clean_bytes = 0u64;
        let mut root_extra_leases: Vec<(NmResourceToken, u32)> = Vec::new();
        for (tok, access) in frozen.leases.iter() {
            let root_tok = g.root_bo_token(tok);
            if root_tok != tok {
                if g.registry.get_live(root_tok).is_ok() {
                    root_extra_leases.push((root_tok, access));
                }
                let root_desc = g.registry.get_live(root_tok).ok().map(|m| m.descriptor);
                let root_action = root_desc
                    .as_ref()
                    .map(|desc| g.cache.prepare_for_gpu(desc, access));
                match root_action {
                    Some(CacheAction::MakeGpuVisible(r)) => {
                        if !clean_roots.iter().any(|x| x.id == r.id) {
                            clean_roots.push(r);
                            extra_clean_calls = extra_clean_calls.saturating_add(1);
                            extra_clean_bytes = extra_clean_bytes.saturating_add(
                                root_desc.map_or(0, |desc| desc.gpu_addr.size_bytes),
                            );
                        }
                    }
                    None if (access & metal_plan::ACCESS_WRITE) != 0 => {
                        g.cache.mark_gpu_written(root_tok);
                    }
                    _ => {}
                }
            }
        }
        for (root_tok, access) in root_extra_leases {
            frozen.leases.add(root_tok, access);
        }

        let mut total_clean_bytes = 0u64;
        let mut max_clean_bytes = 0u64;
        let mut clean_cnt = 0u16;
        for root_tok in clean_roots {
            if let Ok(m) = g.registry.get_live(root_tok) {
                let sz = m.descriptor.gpu_addr.size_bytes;
                total_clean_bytes = total_clean_bytes.saturating_add(sz);
                if sz > max_clean_bytes {
                    max_clean_bytes = sz;
                }
                clean_cnt = clean_cnt.saturating_add(1);
            }
            if let Err(e) = g.backend.make_gpu_visible(root_tok) {
                g.last_error = format!("make_gpu_visible(tok={}) failed: {:?}", root_tok.id, e);
                return NM_V2_ERR_BACKEND;
            }
        }
        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let t_commit_3 = prof_read_cntvct();
        #[cfg(not(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock"))))]
        let _ = (total_clean_bytes, max_clean_bytes, clean_cnt);
        g.telemetry.cache_clean_calls = g
            .telemetry
            .cache_clean_calls
            .saturating_add(extra_clean_calls);
        g.telemetry.cache_clean_bytes = g
            .telemetry
            .cache_clean_bytes
            .saturating_add(extra_clean_bytes);

        let prepared_submit = {
            let DeviceInner {
                ref lifecycle,
                ref registry,
                ref mut lease_expand_scratch,
                ..
            } = *g;
            match lifecycle.prepare_submit_in_place_with_scratch(
                registry,
                frozen.batch_id,
                frozen.leases,
                lease_expand_scratch,
            ) {
                Ok(p) => p,
                Err(e) => {
                    g.last_error = format!("lifecycle.prepare_submit_in_place failed: {:?}", e);
                    return NM_V2_ERR_PLAN;
                }
            }
        };

        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        let fence = {
            if g.mali_ctx.is_null() {
                g.last_error = String::from("mali_ctx is null");
                return NM_V2_ERR_EMIT;
            }
            g.drain_completed_prof_slots();
            let prev_commit_vct = g.prof_last_commit_cntvct;
            g.prof_last_commit_cntvct = t_commit_0;
            let commit_gap_us = if prev_commit_vct > 0 {
                prof_ticks_to_us(t_commit_0.saturating_sub(prev_commit_vct))
            } else {
                0
            };
            // v20m: Gate [ws-prof] strictly behind env NATIVE_METAL_WS_PROF=1 (default OFF).
            // Keeping prof_slot_idx active during live interaction injects 50-line synchronous
            // MALI_SEL_DEBUG_LOG -> IOLog stalls on backboardd's render commit thread!
            let ws_prof_enabled = {
                static WS_PROF_ENV: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
                *WS_PROF_ENV.get_or_init(|| {
                    std::env::var("NATIVE_METAL_WS_PROF")
                        .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
                        .unwrap_or(false)
                })
            };
            let prof_slot_idx: Option<usize> = if ws_prof_enabled
                && g.backend.csg_slot() == 0
                && g.prof_slow_dumps < 32
                && (g.last_submitted_fence >= 200 || g.prof_base_dumps < 1)
                && !g.backend.static_bo_cpu_ptr().is_null()
            {
                if g.prof_slots[0].is_none() {
                    Some(0)
                } else if g.prof_slots[1].is_none() {
                    Some(1)
                } else {
                    None
                }
            } else {
                None
            };
            if prof_slot_idx.is_some() {
                g.prof_traced_frames = g.prof_traced_frames.saturating_add(1);
            }
            let mut prof_trace = NmMaliProfTrace::default();
            if let Some(si) = prof_slot_idx {
                prof_trace.ts_gpu_va = g.backend.static_bo_iova() + 0x12400u64 + (si as u64) * 0x500u64;
                prof_trace.ts_capacity_u64 = 160;
            }
            let submit_res = if frozen.command_count == 0 {
                let t4 = prof_read_cntvct();
                let r = match g.backend.reserve_csf_slab(64, 64) {
                    Ok(slice) => {
                        unsafe {
                            *(slice.cpu_ptr as *mut u64) = 0x2F00_0000_0000_0000u64;
                        }
                        g.backend.submit_csf_slab(slice, 64, slice.gpu_va, 8)
                    }
                    Err(e) => Err(e),
                };
                (r, t4, prof_read_cntvct())
            } else {
                let est = ((frozen.command_count as usize).saturating_mul(1024))
                    .clamp(65_536, 2 * 1024 * 1024);
                let try_caps = [est, (est * 4).clamp(512 * 1024, 4 * 1024 * 1024), 6 * 1024 * 1024];
                let mut emitted: Option<(backend_xnu_mali::CsfSlabSlice, NmCsfMaliEmitResult)> = None;
                let mut last_emit_rc = 0i32;
                let mut last_req_tls = 0u64;
                let mut last_slab_cap = 0usize;

                for (attempt, &cap) in try_caps.iter().enumerate() {
                    let min_req = if attempt == 0 {
                        cap.min(256 * 1024)
                    } else {
                        cap
                    };
                    let slice = match g.backend.reserve_csf_slab(min_req, cap) {
                        Ok(s) => s,
                        Err(_) => {
                            if g.last_submitted_fence > 0 {
                                let drain_f = NmFenceToken::new(
                                    BackendKind::XnuMali as u32,
                                    g.backend.group_handle(),
                                    as_gen,
                                    g.last_submitted_fence,
                                );
                                let _ = g.backend.wait(drain_f, 2_000_000_000);
                            }
                            match g.backend.reserve_csf_slab(min_req, cap) {
                                Ok(s) => s,
                                Err(e) => {
                                    g.last_error = format!("reserve_csf_slab({}) failed: {:?}", cap, e);
                                    return NM_V2_ERR_BACKEND;
                                }
                            }
                        }
                    };
                    last_slab_cap = slice.capacity_bytes;
                    let mut eres = NmCsfMaliEmitResult::default();
                    let pt_ptr = if prof_slot_idx.is_some() {
                        &mut prof_trace as *mut NmMaliProfTrace
                    } else {
                        core::ptr::null_mut()
                    };
                    let mut rc = unsafe {
                        nm_mali_v11_ctx_set_prof_trace(g.mali_ctx, pt_ptr);
                        let r = nm_csf_mali_v11_emit_batch(
                            g.mali_ctx,
                            frozen.batch_bytes.as_ptr(),
                            frozen.batch_bytes.len(),
                            as_gen,
                            0,
                            slice.cpu_ptr,
                            slice.gpu_va,
                            slice.capacity_bytes,
                            &mut eres,
                        );
                        nm_mali_v11_ctx_set_prof_trace(g.mali_ctx, core::ptr::null_mut());
                        r
                    };
                    for _tls_grow in 0..4 {
                        if rc != NM_EMIT_ERR_OUT_OF_CAPACITY
                            || eres.required_tls_bytes <= g.backend.tls_scratch_size()
                        {
                            break;
                        }
                        match g.backend.ensure_tls_scratch_bytes(eres.required_tls_bytes) {
                            Ok((new_va, new_sz)) => {
                                unsafe {
                                    nm_mali_v11_ctx_update_tls(g.mali_ctx, new_va, new_sz);
                                }
                                g.backend.debug_log(&format!(
                                    "[nm-mali-tls] grew TLS -> {} MiB (need={} B) va=0x{:x}",
                                    new_sz >> 20, eres.required_tls_bytes, new_va
                                ));
                                eres = NmCsfMaliEmitResult::default();
                                rc = unsafe {
                                    nm_mali_v11_ctx_set_prof_trace(g.mali_ctx, pt_ptr);
                                    let r = nm_csf_mali_v11_emit_batch(
                                        g.mali_ctx,
                                        frozen.batch_bytes.as_ptr(),
                                        frozen.batch_bytes.len(),
                                        as_gen,
                                        0,
                                        slice.cpu_ptr,
                                        slice.gpu_va,
                                        slice.capacity_bytes,
                                        &mut eres,
                                    );
                                    nm_mali_v11_ctx_set_prof_trace(g.mali_ctx, core::ptr::null_mut());
                                    r
                                };
                            }
                            Err(e) => {
                                g.last_error = format!(
                                    "ensure_tls_scratch_bytes({}) failed: {:?}",
                                    eres.required_tls_bytes, e
                                );
                                return NM_V2_ERR_BACKEND;
                            }
                        }
                    }
                    if rc == 0 {
                        emitted = Some((slice, eres));
                        break;
                    }
                    last_emit_rc = rc;
                    last_req_tls = eres.required_tls_bytes;
                    if rc != NM_EMIT_ERR_OUT_OF_CAPACITY {
                        break;
                    }
                }

                let Some((slice, eres)) = emitted else {
                    let detail = mali_emit_failure_detail();
                    g.last_error = format!(
                        "emit rc={} cmds={} cap={} tlsReq={}{}",
                        last_emit_rc,
                        frozen.command_count,
                        last_slab_cap,
                        last_req_tls,
                        detail
                    );
                    return NM_V2_ERR_EMIT;
                };

                let cur_static_used = unsafe { nm_mali_v11_ctx_static_bo_used(g.mali_ctx) };
                if cur_static_used > g.static_bo_flushed_bytes {
                    let off = g.static_bo_flushed_bytes as usize;
                    let delta = (cur_static_used - g.static_bo_flushed_bytes) as usize;
                    g.backend.flush_static_bo(off, delta);
                    g.static_bo_flushed_bytes = cur_static_used;
                }
                let t_commit_4 = prof_read_cntvct();

                let sres = g.backend.submit_csf_slab(
                    slice,
                    eres.slab_used_bytes as usize,
                    eres.stream_gpu_va,
                    eres.stream_size_bytes,
                );
                let t_commit_5 = prof_read_cntvct();
                (sres, t_commit_4, t_commit_5)
            };

            match submit_res {
                (Ok(f), t_commit_4, t_commit_5) => {
                    if frozen.command_count > 0 {
                        if let Some(si) = prof_slot_idx {
                            let cpu_m = ProfCpuMeta {
                                prep_us: prof_ticks_to_us(t_commit_1.saturating_sub(t_commit_0)),
                                ser_us: prof_ticks_to_us(t_commit_2.saturating_sub(t_commit_1)),
                                clean_us: prof_ticks_to_us(t_commit_3.saturating_sub(t_commit_2)),
                                emit_us: prof_ticks_to_us(t_commit_4.saturating_sub(t_commit_3)),
                                sub_us: prof_ticks_to_us(t_commit_5.saturating_sub(t_commit_4)),
                                gap_us: commit_gap_us,
                                clean_kb: (total_clean_bytes >> 10).min(u32::MAX as u64) as u32,
                                clean_top_kb: (max_clean_bytes >> 10).min(u32::MAX as u64) as u32,
                                clean_cnt,
                            };
                            g.prof_slots[si] = Some((f.value, prof_trace, cpu_m));
                        }
                    }
                    f
                }
                (Err(e), _, _) => {
                    g.last_error = format!("submit_csf_slab failed: {:?}", e);
                    return NM_V2_ERR_BACKEND;
                }
            }
        };

        #[cfg(any(not(any(target_os = "ios", target_os = "macos")), test, feature = "host-mock"))]
        let fence = {
            #[cfg(any(test, feature = "host-mock"))]
            {
                g.last_frozen_batch_bytes.clear();
                g.last_frozen_batch_bytes
                    .extend_from_slice(&frozen.batch_bytes);
                g.last_frozen_as_gen = as_gen;
            }
            let slice = match g.backend.reserve_csf_slab(64, 64) {
                Ok(s) => s,
                Err(e) => {
                    g.last_error = format!("mock reserve_csf_slab failed: {:?}", e);
                    return NM_V2_ERR_BACKEND;
                }
            };
            unsafe {
                *(slice.cpu_ptr as *mut u64) = 0x2F00_0000_0000_0000u64;
            }
            match g.backend.submit_csf_slab(slice, 64, slice.gpu_va, 8) {
                Ok(f) => f,
                Err(e) => {
                    g.last_error = format!("mock submit_csf_slab failed: {:?}", e);
                    return NM_V2_ERR_BACKEND;
                }
            }
        };

        {
            let DeviceInner {
                ref mut registry,
                ref mut lifecycle,
                ..
            } = *g;
            lifecycle.commit_prepared(registry, prepared_submit, fence);
        }
        g.submitted_fences.insert(fence.value, fence);
        g.last_submitted_fence = g.last_submitted_fence.max(fence.value);
        unsafe {
            *out_fence_value = fence.value;
        }
        g.telemetry.gmem_pass_count = g
            .telemetry
            .gmem_pass_count
            .saturating_add(frozen.telemetry.gmem_pass_count);
        g.telemetry.gmem_fused_pass_count = g
            .telemetry
            .gmem_fused_pass_count
            .saturating_add(frozen.telemetry.gmem_fused_pass_count);
        g.telemetry.sysmem_pass_count = g
            .telemetry
            .sysmem_pass_count
            .saturating_add(frozen.telemetry.sysmem_pass_count);
        g.telemetry.ubwc_pass_count = g
            .telemetry
            .ubwc_pass_count
            .saturating_add(frozen.telemetry.ubwc_pass_count);
        g.telemetry.cache_clean_calls = g
            .telemetry
            .cache_clean_calls
            .saturating_add(frozen.telemetry.cache_clean_calls);
        g.telemetry.cache_clean_bytes = g
            .telemetry
            .cache_clean_bytes
            .saturating_add(frozen.telemetry.cache_clean_bytes);
        g.telemetry.submit_count = g.telemetry.submit_count.saturating_add(1);
        g.telemetry.last_submit_ns = g.start_time.elapsed().as_nanos() as u64;
        NM_V2_OK
    })
}

#[cfg(any(test, feature = "host-mock"))]
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_host_test_copy_last_frozen_batch(
    dev: *mut NmV2Device,
    out_buf: *mut u8,
    buf_cap: usize,
    out_len: *mut usize,
    out_as_gen: *mut u64,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() || out_len.is_null() || out_as_gen.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        let d = unsafe { &*dev };
        let Ok(g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let n = g.last_frozen_batch_bytes.len();
        unsafe {
            *out_len = n;
            *out_as_gen = g.last_frozen_as_gen;
        }
        if n == 0 {
            return NM_V2_OK;
        }
        if out_buf.is_null() || buf_cap < n {
            return NM_V2_ERR_INVALID_ARG;
        }
        unsafe {
            core::ptr::copy_nonoverlapping(g.last_frozen_batch_bytes.as_ptr(), out_buf, n);
        }
        NM_V2_OK
    })
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_wait_fence(
    dev: *mut NmV2Device,
    fence_value: u64,
    timeout_ns: u64,
) -> i32 {
    guard_ffi(|| {
        if dev.is_null() {
            return NM_V2_ERR_INVALID_ARG;
        }
        if fence_value == 0 {
            return NM_V2_OK;
        }
        let d = unsafe { &*dev };

        if d.retired_fence.load(Ordering::Acquire) >= fence_value {
            return NM_V2_OK;
        }

        #[cfg(all(any(target_os = "ios", target_os = "macos"), not(test), not(feature = "host-mock")))]
        {
            if d.raw_connect != 0 {
                let (signaled, current_seq) = match backend_xnu_mali::transport::iokit::wait_fence_raw(
                    d.raw_connect,
                    d.group_handle,
                    fence_value,
                    timeout_ns,
                ) {
                    Ok(res) => res,
                    Err(backend_xnu_mali::XnuMaliError::IoKitError { status, .. })
                        if status == K_IORETURN_TIMEOUT =>
                    {
                        return NM_V2_ERR_TIMEOUT;
                    }
                    Err(_) => return NM_V2_ERR_FAULT,
                };
                if !signaled {
                    return NM_V2_ERR_TIMEOUT;
                }
                let Ok(mut g) = d.inner.lock() else {
                    return NM_V2_ERR_FAULT;
                };
                let health_err = g.backend.check_group_health().is_err();
                let as_gen = g.backend.address_space_generation();
                let retire_to = current_seq.min(g.last_submitted_fence).max(fence_value);
                let fence = NmFenceToken::new(
                    BackendKind::XnuMali as u32,
                    d.group_handle,
                    as_gen,
                    retire_to,
                );
                g.retire_completed_fences_up_to(retire_to, fence);
                g.last_completed_fence = g.last_completed_fence.max(retire_to);
                d.retired_fence.store(g.last_completed_fence, Ordering::Release);
                if health_err {
                    g.sync_registry_generation();
                    return NM_V2_ERR_FAULT;
                }
                g.telemetry.completed_count = g.telemetry.completed_count.saturating_add(1);
                g.telemetry.last_complete_ns = g.start_time.elapsed().as_nanos() as u64;
                return NM_V2_OK;
            }
        }

        let Ok(mut g) = d.inner.lock() else {
            return NM_V2_ERR_FAULT;
        };
        let fence = NmFenceToken::new(
            BackendKind::XnuMali as u32,
            g.backend.group_handle(),
            g.backend.address_space_generation(),
            fence_value,
        );
        match g.backend.wait(fence, timeout_ns) {
            Ok(true) => {}
            Ok(false) => return NM_V2_ERR_TIMEOUT,
            Err(backend_xnu_mali::XnuMaliError::IoKitError { status, .. })
                if status == K_IORETURN_TIMEOUT =>
            {
                return NM_V2_ERR_TIMEOUT;
            }
            Err(backend_xnu_mali::XnuMaliError::GpuFault { .. }) => {
                g.retire_completed_fences_up_to(fence_value, fence);
                g.last_completed_fence = g.last_completed_fence.max(fence.value);
                return NM_V2_ERR_FAULT;
            }
            Err(_) => return NM_V2_ERR_FAULT,
        }
        g.retire_completed_fences_up_to(fence_value, fence);
        g.last_completed_fence = g.last_completed_fence.max(fence.value);
        d.retired_fence.store(g.last_completed_fence, Ordering::Release);
        g.telemetry.completed_count = g.telemetry.completed_count.saturating_add(1);
        g.telemetry.last_complete_ns = g.start_time.elapsed().as_nanos() as u64;
        NM_V2_OK
    })
}

/// Required linear row alignment for `requiredLinearTextureBytesPerRowForDescriptor:` SPI.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_required_linear_bytes_per_row(
    pixel_format: u16,
    width: u32,
) -> u32 {
    metal_plan::required_linear_bytes_per_row_msaa(pixel_format, width, 1)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_required_linear_bytes_per_row_msaa(
    pixel_format: u16,
    width: u32,
    sample_count: u32,
) -> u32 {
    metal_plan::required_linear_bytes_per_row_msaa(pixel_format, width, sample_count)
}

/// Exact bytes per pixel for a schema `PixelFormat` code (`0` for `None`, multi-plane YCbCr,
/// block-compressed `BC1..BC7`, or unknown formats; use `nm_v2_format_block_info` for block geometry).
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_bytes_per_pixel(pixel_format: u16) -> u32 {
    metal_plan::bytes_per_pixel(pixel_format)
}

/// Queries block geometry `(block_w, block_h, bytes_per_block)` for any known single-plane schema
/// `PixelFormat` (`1x1` + `bpp` for uncompressed; `4x4` + `8`/`16` for desktop `BC1..BC7`).
/// Returns `1` when known, or `0` for `NM_FMT_NONE`, multi-plane YCbCr, or unknown formats.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_format_block_info(
    pixel_format: u16,
    out_block_w: *mut u32,
    out_block_h: *mut u32,
    out_bytes_per_block: *mut u32,
) -> u32 {
    let (bw, bh, bpb) = metal_plan::format_block_info(pixel_format);
    if !out_block_w.is_null() {
        unsafe {
            *out_block_w = bw;
        }
    }
    if !out_block_h.is_null() {
        unsafe {
            *out_block_h = bh;
        }
    }
    if !out_bytes_per_block.is_null() {
        unsafe {
            *out_bytes_per_block = bpb;
        }
    }
    if bpb > 0 { 1 } else { 0 }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_is_bc_format(pixel_format: u16) -> u32 {
    if metal_plan::is_bc_format(pixel_format) { 1 } else { 0 }
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_block_size_bytes(pixel_format: u16) -> u32 {
    metal_plan::block_size_bytes(pixel_format)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_block_width(pixel_format: u16) -> u32 {
    metal_plan::block_width(pixel_format)
}

#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_block_height(pixel_format: u16) -> u32 {
    metal_plan::block_height(pixel_format)
}

/// Maps Apple `MTLPixelFormat` numeric code -> `PixelFormat` schema code.
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_map_mtl_pixel_format(mtl_fmt: u64) -> u16 {
    match mtl_fmt {
        1 => PixelFormat::A8Unorm as u16,               // MTLPixelFormatA8Unorm
        10 => PixelFormat::R8Unorm as u16,              // MTLPixelFormatR8Unorm
        11 => PixelFormat::R8UnormSrgb as u16,          // MTLPixelFormatR8Unorm_sRGB
        12 => PixelFormat::R8Snorm as u16,              // MTLPixelFormatR8Snorm
        13 => PixelFormat::R8Uint as u16,               // MTLPixelFormatR8Uint
        14 => PixelFormat::R8Sint as u16,               // MTLPixelFormatR8Sint
        20 => PixelFormat::R16Unorm as u16,             // MTLPixelFormatR16Unorm (P010 Y plane)
        22 => PixelFormat::R16Snorm as u16,             // MTLPixelFormatR16Snorm
        23 => PixelFormat::R16Uint as u16,              // MTLPixelFormatR16Uint
        24 => PixelFormat::R16Sint as u16,              // MTLPixelFormatR16Sint
        25 => PixelFormat::R16Float as u16,             // MTLPixelFormatR16Float
        30 => PixelFormat::Rg8Unorm as u16,             // MTLPixelFormatRG8Unorm
        31 => PixelFormat::Rg8UnormSrgb as u16,         // MTLPixelFormatRG8Unorm_sRGB
        32 => PixelFormat::Rg8Snorm as u16,             // MTLPixelFormatRG8Snorm
        33 => PixelFormat::Rg8Uint as u16,              // MTLPixelFormatRG8Uint
        34 => PixelFormat::Rg8Sint as u16,              // MTLPixelFormatRG8Sint
        40 => PixelFormat::B5G6R5Unorm as u16,          // MTLPixelFormatB5G6R5Unorm
        41 => PixelFormat::A1Bgr5Unorm as u16,          // MTLPixelFormatA1BGR5Unorm
        42 => PixelFormat::Abgr4Unorm as u16,           // MTLPixelFormatABGR4Unorm
        43 => PixelFormat::Bgr5A1Unorm as u16,          // MTLPixelFormatBGR5A1Unorm
        53 => PixelFormat::R32Uint as u16,              // MTLPixelFormatR32Uint
        54 => PixelFormat::R32Sint as u16,              // MTLPixelFormatR32Sint
        55 => PixelFormat::R32Float as u16,             // MTLPixelFormatR32Float
        60 => PixelFormat::Rg16Unorm as u16,            // MTLPixelFormatRG16Unorm (P010 UV plane)
        62 => PixelFormat::Rg16Snorm as u16,            // MTLPixelFormatRG16Snorm
        63 => PixelFormat::Rg16Uint as u16,             // MTLPixelFormatRG16Uint
        64 => PixelFormat::Rg16Sint as u16,             // MTLPixelFormatRG16Sint
        65 => PixelFormat::Rg16Float as u16,            // MTLPixelFormatRG16Float
        70 => PixelFormat::Rgba8Unorm as u16,           // MTLPixelFormatRGBA8Unorm
        71 => PixelFormat::Rgba8UnormSrgb as u16,       // MTLPixelFormatRGBA8Unorm_sRGB
        72 => PixelFormat::Rgba8Snorm as u16,           // MTLPixelFormatRGBA8Snorm
        73 => PixelFormat::Rgba8Uint as u16,            // MTLPixelFormatRGBA8Uint
        74 => PixelFormat::Rgba8Sint as u16,            // MTLPixelFormatRGBA8Sint
        80 => PixelFormat::Bgra8Unorm as u16,           // MTLPixelFormatBGRA8Unorm
        81 => PixelFormat::Bgra8UnormSrgb as u16,       // MTLPixelFormatBGRA8Unorm_sRGB
        90 => PixelFormat::Rgb10A2Unorm as u16,         // MTLPixelFormatRGB10A2Unorm
        91 => PixelFormat::Rgb10A2Uint as u16,          // MTLPixelFormatRGB10A2Uint
        92 => PixelFormat::Rg11B10Float as u16,         // MTLPixelFormatRG11B10Float
        93 => PixelFormat::Rgb9E5Float as u16,          // MTLPixelFormatRGB9E5Float
        94 => PixelFormat::Bgr10A2Unorm as u16,         // MTLPixelFormatBGR10A2Unorm
        103 => PixelFormat::Rg32Uint as u16,            // MTLPixelFormatRG32Uint
        104 => PixelFormat::Rg32Sint as u16,            // MTLPixelFormatRG32Sint
        105 => PixelFormat::Rg32Float as u16,           // MTLPixelFormatRG32Float
        110 => PixelFormat::Rgba16Unorm as u16,         // MTLPixelFormatRGBA16Unorm
        112 => PixelFormat::Rgba16Snorm as u16,         // MTLPixelFormatRGBA16Snorm
        113 => PixelFormat::Rgba16Uint as u16,          // MTLPixelFormatRGBA16Uint
        114 => PixelFormat::Rgba16Sint as u16,          // MTLPixelFormatRGBA16Sint
        115 => PixelFormat::Rgba16Float as u16,         // MTLPixelFormatRGBA16Float
        123 => PixelFormat::Rgba32Uint as u16,          // MTLPixelFormatRGBA32Uint
        124 => PixelFormat::Rgba32Sint as u16,          // MTLPixelFormatRGBA32Sint
        125 => PixelFormat::Rgba32Float as u16,         // MTLPixelFormatRGBA32Float
        130 => PixelFormat::Bc1Rgba as u16,             // MTLPixelFormatBC1_RGBA
        131 => PixelFormat::Bc1RgbaSrgb as u16,         // MTLPixelFormatBC1_RGBA_sRGB
        132 => PixelFormat::Bc2Rgba as u16,             // MTLPixelFormatBC2_RGBA
        133 => PixelFormat::Bc2RgbaSrgb as u16,         // MTLPixelFormatBC2_RGBA_sRGB
        134 => PixelFormat::Bc3Rgba as u16,             // MTLPixelFormatBC3_RGBA
        135 => PixelFormat::Bc3RgbaSrgb as u16,         // MTLPixelFormatBC3_RGBA_sRGB
        140 => PixelFormat::Bc4RUnorm as u16,           // MTLPixelFormatBC4_RUnorm
        141 => PixelFormat::Bc4RSnorm as u16,           // MTLPixelFormatBC4_RSnorm
        142 => PixelFormat::Bc5RgUnorm as u16,          // MTLPixelFormatBC5_RGUnorm
        143 => PixelFormat::Bc5RgSnorm as u16,          // MTLPixelFormatBC5_RGSnorm
        150 => PixelFormat::Bc6hRgbFloat as u16,        // MTLPixelFormatBC6H_RGBFloat
        151 => PixelFormat::Bc6hRgbUfloat as u16,       // MTLPixelFormatBC6H_RGBUfloat
        152 => PixelFormat::Bc7RgbaUnorm as u16,        // MTLPixelFormatBC7_RGBAUnorm
        153 => PixelFormat::Bc7RgbaUnormSrgb as u16,    // MTLPixelFormatBC7_RGBAUnorm_sRGB
        170 => PixelFormat::EacR11Unorm as u16,         // MTLPixelFormatEAC_R11Unorm
        172 => PixelFormat::EacR11Snorm as u16,         // MTLPixelFormatEAC_R11Snorm
        174 => PixelFormat::EacRg11Unorm as u16,        // MTLPixelFormatEAC_RG11Unorm
        176 => PixelFormat::EacRg11Snorm as u16,        // MTLPixelFormatEAC_RG11Snorm
        178 => PixelFormat::EacRgba8 as u16,            // MTLPixelFormatEAC_RGBA8
        179 => PixelFormat::EacRgba8Srgb as u16,        // MTLPixelFormatEAC_RGBA8_sRGB
        180 => PixelFormat::Etc2Rgb8 as u16,            // MTLPixelFormatETC2_RGB8
        181 => PixelFormat::Etc2Rgb8Srgb as u16,        // MTLPixelFormatETC2_RGB8_sRGB
        182 => PixelFormat::Etc2Rgb8A1 as u16,          // MTLPixelFormatETC2_RGB8A1
        183 => PixelFormat::Etc2Rgb8A1Srgb as u16,      // MTLPixelFormatETC2_RGB8A1_sRGB
        186 => PixelFormat::Astc4x4Srgb as u16,         // MTLPixelFormatASTC_4x4_sRGB
        187 => PixelFormat::Astc5x4Srgb as u16,         // MTLPixelFormatASTC_5x4_sRGB
        188 => PixelFormat::Astc5x5Srgb as u16,         // MTLPixelFormatASTC_5x5_sRGB
        189 => PixelFormat::Astc6x5Srgb as u16,         // MTLPixelFormatASTC_6x5_sRGB
        190 => PixelFormat::Astc6x6Srgb as u16,         // MTLPixelFormatASTC_6x6_sRGB
        192 => PixelFormat::Astc8x5Srgb as u16,         // MTLPixelFormatASTC_8x5_sRGB
        193 => PixelFormat::Astc8x6Srgb as u16,         // MTLPixelFormatASTC_8x6_sRGB
        194 => PixelFormat::Astc8x8Srgb as u16,         // MTLPixelFormatASTC_8x8_sRGB
        195 => PixelFormat::Astc10x5Srgb as u16,        // MTLPixelFormatASTC_10x5_sRGB
        196 => PixelFormat::Astc10x6Srgb as u16,        // MTLPixelFormatASTC_10x6_sRGB
        197 => PixelFormat::Astc10x8Srgb as u16,        // MTLPixelFormatASTC_10x8_sRGB
        198 => PixelFormat::Astc10x10Srgb as u16,       // MTLPixelFormatASTC_10x10_sRGB
        199 => PixelFormat::Astc12x10Srgb as u16,       // MTLPixelFormatASTC_12x10_sRGB
        200 => PixelFormat::Astc12x12Srgb as u16,       // MTLPixelFormatASTC_12x12_sRGB
        204 => PixelFormat::Astc4x4Ldr as u16,          // MTLPixelFormatASTC_4x4_LDR
        205 => PixelFormat::Astc5x4Ldr as u16,          // MTLPixelFormatASTC_5x4_LDR
        206 => PixelFormat::Astc5x5Ldr as u16,          // MTLPixelFormatASTC_5x5_LDR
        207 => PixelFormat::Astc6x5Ldr as u16,          // MTLPixelFormatASTC_6x5_LDR
        208 => PixelFormat::Astc6x6Ldr as u16,          // MTLPixelFormatASTC_6x6_LDR
        210 => PixelFormat::Astc8x5Ldr as u16,          // MTLPixelFormatASTC_8x5_LDR
        211 => PixelFormat::Astc8x6Ldr as u16,          // MTLPixelFormatASTC_8x6_LDR
        212 => PixelFormat::Astc8x8Ldr as u16,          // MTLPixelFormatASTC_8x8_LDR
        213 => PixelFormat::Astc10x5Ldr as u16,         // MTLPixelFormatASTC_10x5_LDR
        214 => PixelFormat::Astc10x6Ldr as u16,         // MTLPixelFormatASTC_10x6_LDR
        215 => PixelFormat::Astc10x8Ldr as u16,         // MTLPixelFormatASTC_10x8_LDR
        216 => PixelFormat::Astc10x10Ldr as u16,        // MTLPixelFormatASTC_10x10_LDR
        217 => PixelFormat::Astc12x10Ldr as u16,        // MTLPixelFormatASTC_12x10_LDR
        218 => PixelFormat::Astc12x12Ldr as u16,        // MTLPixelFormatASTC_12x12_LDR
        222 => PixelFormat::Astc4x4Hdr as u16,          // MTLPixelFormatASTC_4x4_HDR
        223 => PixelFormat::Astc5x4Hdr as u16,          // MTLPixelFormatASTC_5x4_HDR
        224 => PixelFormat::Astc5x5Hdr as u16,          // MTLPixelFormatASTC_5x5_HDR
        225 => PixelFormat::Astc6x5Hdr as u16,          // MTLPixelFormatASTC_6x5_HDR
        226 => PixelFormat::Astc6x6Hdr as u16,          // MTLPixelFormatASTC_6x6_HDR
        228 => PixelFormat::Astc8x5Hdr as u16,          // MTLPixelFormatASTC_8x5_HDR
        229 => PixelFormat::Astc8x6Hdr as u16,          // MTLPixelFormatASTC_8x6_HDR
        230 => PixelFormat::Astc8x8Hdr as u16,          // MTLPixelFormatASTC_8x8_HDR
        231 => PixelFormat::Astc10x5Hdr as u16,         // MTLPixelFormatASTC_10x5_HDR
        232 => PixelFormat::Astc10x6Hdr as u16,         // MTLPixelFormatASTC_10x6_HDR
        233 => PixelFormat::Astc10x8Hdr as u16,         // MTLPixelFormatASTC_10x8_HDR
        234 => PixelFormat::Astc10x10Hdr as u16,        // MTLPixelFormatASTC_10x10_HDR
        235 => PixelFormat::Astc12x10Hdr as u16,        // MTLPixelFormatASTC_12x10_HDR
        236 => PixelFormat::Astc12x12Hdr as u16,        // MTLPixelFormatASTC_12x12_HDR
        240 => PixelFormat::Gbgr422 as u16,             // MTLPixelFormatGBGR422 ('yuvs' / YUYV)
        241 => PixelFormat::Bgrg422 as u16,             // MTLPixelFormatBGRG422 ('2vuy' / UYVY)
        250 => PixelFormat::Depth16Unorm as u16,        // MTLPixelFormatDepth16Unorm
        252 => PixelFormat::Depth32Float as u16,        // MTLPixelFormatDepth32Float
        253 => PixelFormat::Stencil8 as u16,            // MTLPixelFormatStencil8
        260 => PixelFormat::Depth32FloatStencil8 as u16,// MTLPixelFormatDepth32Float_Stencil8
        300 => PixelFormat::Rgba8Unorm as u16,          // MTLPixelFormatRGBX8Unorm (SPI, alpha=1 via swizzle)
        301 => PixelFormat::Rgba8UnormSrgb as u16,      // MTLPixelFormatRGBX8Unorm_sRGB (SPI, alpha=1 via swizzle)
        _ => PixelFormat::None as u16,
    }
}

#[cfg(test)]
mod mali_ffi_tests {
    use super::*;

    #[test]
    fn mali_ffi_device_render_pass_with_linear_d32s8_and_load_roundtrip() {
        let mut dev: *mut NmV2Device = core::ptr::null_mut();
        assert_eq!(nm_v2_device_create(0, &mut dev), NM_V2_OK);
        assert!(!dev.is_null());

        let mut info = NmV2DeviceInfo::default();
        assert_eq!(nm_v2_device_get_info(dev, &mut info), NM_V2_OK);
        assert_eq!(info.chip_id, MALI_G615_CHIP_ID);
        assert_eq!(info.gpu_core_count, 5);
        assert_eq!(info.gmem_bytes, 0);

        // Allocate shader binaries, color target (non-64B stride 48B to verify Mali linear rules!),
        // and linear Depth32Float_Stencil8 attachment!
        let mut vs = NmV2ResourceInfo::default();
        let mut fs = NmV2ResourceInfo::default();
        let mut rt = NmV2ResourceInfo::default();
        let mut ds = NmV2ResourceInfo::default();
        assert_eq!(
            nm_v2_resource_alloc(dev, ResourceKind::ShaderBinary as u16, 4096, 4096, 0, 4096, 1, 4096, 0, &mut vs),
            NM_V2_OK
        );
        assert_eq!(
            nm_v2_resource_alloc(dev, ResourceKind::ShaderBinary as u16, 4096, 4096, 0, 4096, 1, 4096, 0, &mut fs),
            NM_V2_OK
        );
        // Same 4 GiB VA window for VS/FS shaders!
        assert_eq!(vs.gpu_va >> 32, fs.gpu_va >> 32);

        // 12x12 BGRA8 linear texture (stride = 48B — legal on Mali, would fail Adreno 64B guard!)
        assert_eq!(
            nm_v2_resource_alloc(
                dev, ResourceKind::Texture2D as u16, 4096, 4096,
                PixelFormat::Bgra8Unorm as u16, 12, 12, 48, 0, &mut rt
            ),
            NM_V2_OK
        );
        // Linear Depth32Float_Stencil8 (legal on Mali TBDR, would fail Adreno Tiled6_3 guard!)
        assert_eq!(
            nm_v2_resource_alloc(
                dev, ResourceKind::Texture2D as u16, 8192, 4096,
                PixelFormat::Depth32FloatStencil8 as u16, 12, 12, 48, 0, &mut ds
            ),
            NM_V2_OK
        );

        let mut batch: *mut NmV2CommandBatch = core::ptr::null_mut();
        assert_eq!(nm_v2_batch_create(dev, &mut batch), NM_V2_OK);

        let mut rp = NmV2RenderPassDesc {
            colors: [NmV2RenderAttachmentDesc {
                token_id: 0, token_generation: 0, token_kind: 0, token_flags: 0,
                load_action: 0, store_action: 0, clear_value: [0; 4],
            }; 8],
            depth_stencil: NmV2RenderAttachmentDesc {
                token_id: ds.token_id,
                token_generation: ds.token_generation,
                token_kind: ds.token_kind,
                token_flags: ds.token_flags,
                load_action: LoadAction::Clear as u32,
                store_action: StoreAction::Store as u32,
                clear_value: [0x3F80_0000, 0, 0, 0],
            },
            color_count: 1,
            has_depth_stencil: 1,
            render_width: 12,
            render_height: 12,
            sample_count: 1,
            render_mode: RenderMode::Sysmem as u32,
            stencil_clear_value: 0,
            stencil_flags: native_metal_schema::attachment_flags::HAS_STENCIL_ACTIONS
                | ((LoadAction::Clear as u32) << native_metal_schema::attachment_flags::STENCIL_LOAD_SHIFT)
                | ((StoreAction::Store as u32) << native_metal_schema::attachment_flags::STENCIL_STORE_SHIFT),
        };
        rp.colors[0] = NmV2RenderAttachmentDesc {
            token_id: rt.token_id,
            token_generation: rt.token_generation,
            token_kind: rt.token_kind,
            token_flags: rt.token_flags,
            load_action: LoadAction::Load as u32,
            store_action: StoreAction::Store as u32,
            clear_value: [0; 4],
        };
        assert_eq!(nm_v2_batch_begin_render_pass(batch, &rp), NM_V2_OK);
        assert_eq!(nm_v2_batch_end_render_pass(batch), NM_V2_OK);

        let mut fence = 0u64;
        assert_eq!(nm_v2_batch_commit(dev, batch, &mut fence), NM_V2_OK);
        assert!(fence >= 1);
        assert_eq!(nm_v2_wait_fence(dev, fence, 1_000_000_000), NM_V2_OK);

        nm_v2_batch_destroy(batch);
        assert_eq!(nm_v2_resource_destroy(dev, ds.token_id, ds.token_generation, ds.token_kind, ds.token_flags), NM_V2_OK);
        assert_eq!(nm_v2_resource_destroy(dev, rt.token_id, rt.token_generation, rt.token_kind, rt.token_flags), NM_V2_OK);
        assert_eq!(nm_v2_resource_destroy(dev, fs.token_id, fs.token_generation, fs.token_kind, fs.token_flags), NM_V2_OK);
        assert_eq!(nm_v2_resource_destroy(dev, vs.token_id, vs.token_generation, vs.token_kind, vs.token_flags), NM_V2_OK);
        nm_v2_device_destroy(dev);
    }
}


