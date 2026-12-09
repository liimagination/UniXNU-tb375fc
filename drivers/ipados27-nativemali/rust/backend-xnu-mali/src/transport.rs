//! XNU `Tb375fcMali` IOUserClient transport (live IOKit for macOS/iOS + full in-memory Mock for host tests).

use std::collections::BTreeMap;
use std::mem::size_of;

use native_metal_schema::{MALI_G615_CHIP_ID, MALI_G615_PAGE_BYTES};

use crate::abi::{
    as_bytes, as_bytes_mut, group_state, selector, vm_bind_op, Tb375fcMaliBoCreateIn,
    Tb375fcMaliBoCreateOut, Tb375fcMaliBoImportHostIn, Tb375fcMaliDebugLogIn, Tb375fcMaliDevInfo,
    Tb375fcMaliFenceWaitIn, Tb375fcMaliFenceWaitOut, Tb375fcMaliGroupCreateIn,
    Tb375fcMaliGroupCreateOut, Tb375fcMaliGroupStateOut, Tb375fcMaliGroupSubmitIn,
    Tb375fcMaliGroupSubmitOut, Tb375fcMaliHandleIn, Tb375fcMaliTilerHeapCreateIn,
    Tb375fcMaliTilerHeapCreateOut, Tb375fcMaliVmBindIn, Tb375fcMaliVmCreateIn,
    Tb375fcMaliVmCreateOut, TB375FC_MALI_ABI_VERSION,
};
use crate::XnuMaliError;

pub trait XnuMaliTransport: Send {
    /// Invoke a `Tb375fcMali` IOUserClient selector via `IOConnectCallStructMethod`.
    fn call_struct(
        &mut self,
        sel: u32,
        input: &[u8],
        output: &mut [u8],
    ) -> Result<usize, XnuMaliError>;

    /// Map an owned BO into CPU virtual memory (`IOConnectMapMemory64(connect, bo_handle, ...)`).
    fn map_bo_memory(&mut self, bo_handle: u32) -> Result<(*mut u8, usize), XnuMaliError>;

    /// Unmap a previously mapped BO (`IOConnectUnmapMemory64`).
    fn unmap_bo_memory(&mut self, bo_handle: u32, addr: *mut u8) -> Result<(), XnuMaliError>;

    /// Return raw `io_connect_t` for unlocked `MALI_SEL_FENCE_WAIT` calls (0 for mock).
    fn raw_connect(&self) -> u32 {
        0
    }
}

// ============================================================================
// Real XNU IOKit Transport (`Tb375fcMali` IOUserClient on iPadOS 27 & macOS)
// ============================================================================
#[cfg(any(target_os = "macos", target_os = "ios"))]
pub mod iokit {
    use core::ffi::c_char;
    use super::*;

    pub type KernReturn = i32;
    pub type MachPort = u32;
    pub type IoService = MachPort;
    pub type IoConnect = MachPort;
    pub type MachVmAddress = u64;
    pub type MachVmSize = u64;

    const KERN_SUCCESS: KernReturn = 0;
    const K_IO_MAP_ANYWHERE: u32 = 1;

    #[link(name = "IOKit", kind = "framework")]
    unsafe extern "C" {
        fn mach_task_self() -> MachPort;
        fn IOServiceMatching(name: *const c_char) -> *mut core::ffi::c_void;
        fn IOServiceGetMatchingService(
            main_port: MachPort,
            matching: *mut core::ffi::c_void,
        ) -> IoService;
        fn IOObjectRelease(object: MachPort) -> KernReturn;
        fn IOServiceOpen(
            service: IoService,
            owning_task: MachPort,
            open_type: u32,
            connect: *mut IoConnect,
        ) -> KernReturn;
        fn IOServiceClose(connect: IoConnect) -> KernReturn;
        fn IOConnectCallStructMethod(
            connection: IoConnect,
            selector: u32,
            input_struct: *const u8,
            input_struct_cnt: usize,
            output_struct: *mut u8,
            output_struct_cnt: *mut usize,
        ) -> KernReturn;
        fn IOConnectMapMemory64(
            connect: IoConnect,
            memory_type: u32,
            into_task: MachPort,
            at_address: *mut MachVmAddress,
            of_size: *mut MachVmSize,
            options: u32,
        ) -> KernReturn;
        fn IOConnectUnmapMemory64(
            connect: IoConnect,
            memory_type: u32,
            from_task: MachPort,
            at_address: MachVmAddress,
        ) -> KernReturn;
    }

    pub struct IoKitMaliTransport {
        connect: IoConnect,
    }

    // SAFETY: Exclusively owned behind `&mut self` (or `Mutex` in device wrapper).
    unsafe impl Send for IoKitMaliTransport {}

    /// Unlocked fence wait directly on the `Tb375fcMali` `io_connect_t`, allowing other threads
    /// to allocate/submit concurrently while this thread sleeps in the kernel waiting for GPU seq.
    pub fn wait_fence_raw(
        connect: IoConnect,
        group_handle: u32,
        fence_seq: u64,
        timeout_ns: u64,
    ) -> Result<(bool, u64), XnuMaliError> {
        if connect == 0 {
            return Err(XnuMaliError::InvalidArgument("null io_connect_t"));
        }
        let req = Tb375fcMaliFenceWaitIn {
            group_handle,
            pad: 0,
            fence_seq,
            timeout_ns,
        };
        let mut rep = Tb375fcMaliFenceWaitOut::default();
        let mut out_sz = size_of::<Tb375fcMaliFenceWaitOut>();
        let kr = unsafe {
            IOConnectCallStructMethod(
                connect,
                selector::FENCE_WAIT,
                as_bytes(&req).as_ptr(),
                size_of::<Tb375fcMaliFenceWaitIn>(),
                as_bytes_mut(&mut rep).as_mut_ptr(),
                &mut out_sz,
            )
        };
        if kr != KERN_SUCCESS {
            return Err(XnuMaliError::IoKitError {
                selector: selector::FENCE_WAIT,
                status: kr,
            });
        }
        Ok((rep.signaled != 0, rep.current_seq))
    }

    /// Unlocked `MALI_SEL_BO_IMPORT_HOST` directly on `io_connect_t` so pinning large IOSurfaces
    /// never blocks concurrent `backboardd` commits on `DeviceInner` mutex.
    pub fn import_host_bo_raw(
        connect: IoConnect,
        vm_id: u32,
        host_ptr: u64,
        size: u64,
        flags: u32,
    ) -> Result<Tb375fcMaliBoCreateOut, XnuMaliError> {
        if connect == 0 {
            return Err(XnuMaliError::InvalidArgument("null io_connect_t"));
        }
        let imp_in = Tb375fcMaliBoImportHostIn {
            host_ptr,
            size,
            flags,
            exclusive_vm_id: vm_id,
        };
        let mut imp_out = Tb375fcMaliBoCreateOut::default();
        let mut out_sz = size_of::<Tb375fcMaliBoCreateOut>();
        let kr = unsafe {
            IOConnectCallStructMethod(
                connect,
                selector::BO_IMPORT_HOST,
                as_bytes(&imp_in).as_ptr(),
                size_of::<Tb375fcMaliBoImportHostIn>(),
                as_bytes_mut(&mut imp_out).as_mut_ptr(),
                &mut out_sz,
            )
        };
        if kr != KERN_SUCCESS {
            return Err(XnuMaliError::IoKitError {
                selector: selector::BO_IMPORT_HOST,
                status: kr,
            });
        }
        Ok(imp_out)
    }

    /// Unlocked BO unmap + `VM_BIND(UNMAP)` + `BO_DESTROY` directly on `io_connect_t` so
    /// background IOSurface eviction never stalls `backboardd` commits on `DeviceInner` mutex.
    pub fn destroy_bo_raw(
        connect: IoConnect,
        vm_id: u32,
        bo_handle: u32,
        iova: u64,
        size: u64,
        cpu_ptr: Option<*mut u8>,
        is_imported: bool,
        owned_anon_mmap: bool,
    ) {
        if connect == 0 || bo_handle == 0 {
            return;
        }
        if !is_imported {
            if let Some(p) = cpu_ptr {
                if !p.is_null() {
                    unsafe {
                        let _ = IOConnectUnmapMemory64(
                            connect,
                            bo_handle,
                            mach_task_self(),
                            p as MachVmAddress,
                        );
                    }
                }
            }
        }
        if iova != 0 && size != 0 {
            let unbind = Tb375fcMaliVmBindIn {
                vm_id,
                op: vm_bind_op::UNMAP,
                bo_handle,
                flags: 0,
                bo_offset: 0,
                va: iova,
                size,
            };
            unsafe {
                let _ = IOConnectCallStructMethod(
                    connect,
                    selector::VM_BIND,
                    as_bytes(&unbind).as_ptr(),
                    size_of::<Tb375fcMaliVmBindIn>(),
                    core::ptr::null_mut(),
                    core::ptr::null_mut(),
                );
            }
        }
        let h_in = Tb375fcMaliHandleIn {
            handle: bo_handle,
            pad: 0,
        };
        unsafe {
            let _ = IOConnectCallStructMethod(
                connect,
                selector::BO_DESTROY,
                as_bytes(&h_in).as_ptr(),
                size_of::<Tb375fcMaliHandleIn>(),
                core::ptr::null_mut(),
                core::ptr::null_mut(),
            );
        }
        if owned_anon_mmap {
            if let Some(p) = cpu_ptr {
                crate::free_anon_mmap(p, size as usize);
            }
        }
    }

    impl IoKitMaliTransport {
        /// Open `Tb375fcMali` IOService directly by service name (`NativeSandboxGrantAll = true`).
        pub fn open_default() -> Result<Self, XnuMaliError> {
            let matching = unsafe { IOServiceMatching(c"Tb375fcMali".as_ptr()) };
            if matching.is_null() {
                return Err(XnuMaliError::ServiceNotFound);
            }
            let svc = unsafe { IOServiceGetMatchingService(0, matching) };
            if svc == 0 {
                return Err(XnuMaliError::ServiceNotFound);
            }
            let res = Self::open_service(svc);
            unsafe {
                let _ = IOObjectRelease(svc);
            }
            res
        }

        /// Open a caller-provided `io_service_t` (falls back to `"Tb375fcMali"` if `service == 0`).
        pub fn open_service(service: IoService) -> Result<Self, XnuMaliError> {
            if service == 0 {
                return Self::open_default();
            }
            let mut connect: IoConnect = 0;
            let kr = unsafe { IOServiceOpen(service, mach_task_self(), 0, &mut connect) };
            if kr != KERN_SUCCESS || connect == 0 {
                return Err(XnuMaliError::IoKitError {
                    selector: 0,
                    status: kr,
                });
            }
            Ok(Self { connect })
        }
    }

    impl Drop for IoKitMaliTransport {
        fn drop(&mut self) {
            if self.connect != 0 {
                unsafe {
                    let _ = IOServiceClose(self.connect);
                }
                self.connect = 0;
            }
        }
    }

    impl XnuMaliTransport for IoKitMaliTransport {
        fn call_struct(
            &mut self,
            sel: u32,
            input: &[u8],
            output: &mut [u8],
        ) -> Result<usize, XnuMaliError> {
            let mut out_sz = output.len();
            let in_ptr = if input.is_empty() {
                core::ptr::null()
            } else {
                input.as_ptr()
            };
            let out_ptr = if output.is_empty() {
                core::ptr::null_mut()
            } else {
                output.as_mut_ptr()
            };
            let out_sz_ptr = if output.is_empty() {
                core::ptr::null_mut()
            } else {
                &mut out_sz as *mut usize
            };
            let kr = unsafe {
                IOConnectCallStructMethod(
                    self.connect,
                    sel,
                    in_ptr,
                    input.len(),
                    out_ptr,
                    out_sz_ptr,
                )
            };
            if kr != KERN_SUCCESS {
                return Err(XnuMaliError::IoKitError {
                    selector: sel,
                    status: kr,
                });
            }
            Ok(out_sz)
        }

        fn map_bo_memory(&mut self, bo_handle: u32) -> Result<(*mut u8, usize), XnuMaliError> {
            let mut addr: MachVmAddress = 0;
            let mut size: MachVmSize = 0;
            let kr = unsafe {
                IOConnectMapMemory64(
                    self.connect,
                    bo_handle,
                    mach_task_self(),
                    &mut addr,
                    &mut size,
                    K_IO_MAP_ANYWHERE,
                )
            };
            if kr != KERN_SUCCESS || addr == 0 || size == 0 {
                return Err(XnuMaliError::IoKitError {
                    selector: selector::BO_CREATE,
                    status: kr,
                });
            }
            Ok((addr as *mut u8, size as usize))
        }

        fn unmap_bo_memory(&mut self, bo_handle: u32, addr: *mut u8) -> Result<(), XnuMaliError> {
            if addr.is_null() {
                return Ok(());
            }
            let kr = unsafe {
                IOConnectUnmapMemory64(
                    self.connect,
                    bo_handle,
                    mach_task_self(),
                    addr as MachVmAddress,
                )
            };
            if kr != KERN_SUCCESS {
                return Err(XnuMaliError::IoKitError {
                    selector: selector::BO_DESTROY,
                    status: kr,
                });
            }
            Ok(())
        }

        fn raw_connect(&self) -> u32 {
            self.connect
        }
    }
}

// ============================================================================
// Behavioral In-Memory Mock Transport for Host Unit & Integration Tests
// ============================================================================
struct MockBo {
    backing: Vec<u8>,
    imported_ptr: Option<*mut u8>,
    size: usize,
    mapped_va: Option<u64>,
}

unsafe impl Send for MockBo {}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MockSubmittedStream {
    pub group_handle: u32,
    pub queue_index: u32,
    pub stream_addr: u64,
    pub stream_size: u32,
    pub fence_seq: u64,
}

pub struct MockMaliTransport {
    pub dev_info: Tb375fcMaliDevInfo,
    next_vm_id: u32,
    next_bo_handle: u32,
    next_tiler_handle: u32,
    next_group_handle: u32,
    next_fence_seq: u64,
    pub completed_seq: u64,
    pub auto_complete_on_submit: bool,
    pub inject_group_fatal: bool,
    vms: BTreeMap<u32, (u64, u64)>,
    bos: BTreeMap<u32, MockBo>,
    tiler_heaps: BTreeMap<u32, (u64, u64)>,
    groups: BTreeMap<u32, u32>,
    pub submitted_streams: Vec<MockSubmittedStream>,
    pub debug_logs: Vec<String>,
}

impl Default for MockMaliTransport {
    fn default() -> Self {
        Self::new_tb375fc()
    }
}

impl MockMaliTransport {
    pub fn new_tb375fc() -> Self {
        let dev_info = Tb375fcMaliDevInfo {
            abi_version: TB375FC_MALI_ABI_VERSION,
            pad0: 0,
            gpu_id: MALI_G615_CHIP_ID,
            gpu_rev: 0,
            csf_id: 0x1010_0806,
            l2_features: 0x0713_0206,
            tiler_features: 0x0000_0809,
            mem_features: 0x0000_0001,
            mmu_features: 0x0000_2830,
            thread_features: 0x0A04_0400,
            max_threads: 1024,
            thread_max_workgroup_size: 1024,
            thread_max_barrier_size: 1024,
            coherency_features: 0x1,
            texture_features: [0xFFFF_FFFF, 0xFFFF_FFFF, 0xFFFF_FFFF, 0],
            as_present: 0xFF,
            selected_coherency: 0x1, // ACE-Lite coherent
            shader_present: 0x0013_0011, // exact TB375FC Mali-G615 MC5 mask
            tiler_present: 0x1,
            l2_present: 0x1,
            csg_slot_count: 8,
            cs_slot_count: 8,
            cs_reg_count: 96,
            scoreboard_slot_count: 8,
            unpreserved_cs_reg_count: 4,
            csif_pad: 0,
            timestamp_frequency: 13_000_000,
            current_timestamp: 1000,
            timestamp_offset: 0,
            fw_iface_ver: 0x0205_0000,
            mcu_alive: 1,
        };
        Self {
            dev_info,
            next_vm_id: 1,
            next_bo_handle: 1,
            next_tiler_handle: 1,
            next_group_handle: 1,
            next_fence_seq: 0,
            completed_seq: 0,
            auto_complete_on_submit: true,
            inject_group_fatal: false,
            vms: BTreeMap::new(),
            bos: BTreeMap::new(),
            tiler_heaps: BTreeMap::new(),
            groups: BTreeMap::new(),
            submitted_streams: Vec::new(),
            debug_logs: Vec::new(),
        }
    }

    pub fn live_bo_count(&self) -> usize {
        self.bos.len()
    }

    pub fn live_vm_count(&self) -> usize {
        self.vms.len()
    }

    pub fn live_group_count(&self) -> usize {
        self.groups.len()
    }

    pub fn live_tiler_heap_count(&self) -> usize {
        self.tiler_heaps.len()
    }

    /// Look up host-memory slice for any mapped GPU VA in the mock (useful for pandecode!).
    pub fn read_gpu_va(&self, va: u64, len: usize) -> Option<&[u8]> {
        for bo in self.bos.values() {
            if let Some(base) = bo.mapped_va {
                if va >= base && va + (len as u64) <= base + (bo.size as u64) {
                    let off = (va - base) as usize;
                    if bo.imported_ptr.is_none() {
                        return Some(&bo.backing[off..off + len]);
                    }
                }
            }
        }
        None
    }
}

fn read_struct<T: Copy + Default>(bytes: &[u8]) -> Result<T, XnuMaliError> {
    if bytes.len() < size_of::<T>() {
        return Err(XnuMaliError::InvalidArgument("short struct input"));
    }
    let mut out = T::default();
    as_bytes_mut(&mut out).copy_from_slice(&bytes[..size_of::<T>()]);
    Ok(out)
}

fn write_struct<T: Copy>(v: &T, out: &mut [u8]) -> Result<usize, XnuMaliError> {
    if out.len() < size_of::<T>() {
        return Err(XnuMaliError::InvalidArgument("short struct output"));
    }
    out[..size_of::<T>()].copy_from_slice(as_bytes(v));
    Ok(size_of::<T>())
}

impl XnuMaliTransport for MockMaliTransport {
    fn call_struct(
        &mut self,
        sel: u32,
        input: &[u8],
        output: &mut [u8],
    ) -> Result<usize, XnuMaliError> {
        match sel {
            selector::DEV_QUERY => write_struct(&self.dev_info, output),
            selector::VM_CREATE => {
                let _req: Tb375fcMaliVmCreateIn = read_struct(input)?;
                let vm_id = self.next_vm_id;
                self.next_vm_id += 1;
                let va_start = 0x0000_0001_0000_0000u64;
                let va_size = 0x0000_00FF_0000_0000u64; // 1 TiB user VA
                self.vms.insert(vm_id, (va_start, va_size));
                let rep = Tb375fcMaliVmCreateOut {
                    vm_id,
                    as_slot: 1,
                    va_start,
                    va_size,
                };
                write_struct(&rep, output)
            }
            selector::VM_DESTROY => {
                let req: Tb375fcMaliHandleIn = read_struct(input)?;
                self.vms.remove(&req.handle);
                Ok(0)
            }
            selector::BO_CREATE => {
                let req: Tb375fcMaliBoCreateIn = read_struct(input)?;
                let page = u64::from(MALI_G615_PAGE_BYTES);
                let aligned = req.size.max(page).div_ceil(page) * page;
                let handle = self.next_bo_handle;
                self.next_bo_handle += 1;
                self.bos.insert(
                    handle,
                    MockBo {
                        backing: vec![0u8; aligned as usize],
                        imported_ptr: None,
                        size: aligned as usize,
                        mapped_va: None,
                    },
                );
                let rep = Tb375fcMaliBoCreateOut {
                    bo_handle: handle,
                    pad: 0,
                    size: aligned,
                };
                write_struct(&rep, output)
            }
            selector::BO_IMPORT_HOST => {
                let req: Tb375fcMaliBoImportHostIn = read_struct(input)?;
                if req.host_ptr == 0 || req.size == 0 {
                    return Err(XnuMaliError::InvalidArgument("null host import"));
                }
                let page = u64::from(MALI_G615_PAGE_BYTES);
                let aligned = req.size.div_ceil(page) * page;
                let handle = self.next_bo_handle;
                self.next_bo_handle += 1;
                self.bos.insert(
                    handle,
                    MockBo {
                        backing: Vec::new(),
                        imported_ptr: Some(req.host_ptr as *mut u8),
                        size: aligned as usize,
                        mapped_va: None,
                    },
                );
                let rep = Tb375fcMaliBoCreateOut {
                    bo_handle: handle,
                    pad: 0,
                    size: aligned,
                };
                write_struct(&rep, output)
            }
            selector::BO_DESTROY => {
                let req: Tb375fcMaliHandleIn = read_struct(input)?;
                if self.bos.remove(&req.handle).is_none() {
                    return Err(XnuMaliError::InvalidBoHandle);
                }
                Ok(0)
            }
            selector::VM_BIND => {
                let req: Tb375fcMaliVmBindIn = read_struct(input)?;
                if !self.vms.contains_key(&req.vm_id) {
                    return Err(XnuMaliError::InvalidArgument("unknown vm_id"));
                }
                if req.op == vm_bind_op::MAP {
                    let bo = self
                        .bos
                        .get_mut(&req.bo_handle)
                        .ok_or(XnuMaliError::InvalidBoHandle)?;
                    bo.mapped_va = Some(req.va);
                } else if req.op == vm_bind_op::UNMAP {
                    for bo in self.bos.values_mut() {
                        if bo.mapped_va == Some(req.va) {
                            bo.mapped_va = None;
                        }
                    }
                }
                Ok(0)
            }
            selector::TILER_HEAP_CREATE => {
                let req: Tb375fcMaliTilerHeapCreateIn = read_struct(input)?;
                if !self.vms.contains_key(&req.vm_id) {
                    return Err(XnuMaliError::InvalidArgument("unknown vm_id"));
                }
                let handle = self.next_tiler_handle;
                self.next_tiler_handle += 1;
                let ctx_va = 0x0000_0000_2000_0000u64 + (u64::from(handle) << 20);
                let chunk_va = ctx_va + 0x10000;
                self.tiler_heaps.insert(handle, (ctx_va, chunk_va));
                let rep = Tb375fcMaliTilerHeapCreateOut {
                    handle,
                    pad: 0,
                    tiler_heap_ctx_gpu_va: ctx_va,
                    first_heap_chunk_gpu_va: chunk_va,
                };
                write_struct(&rep, output)
            }
            selector::TILER_HEAP_DESTROY => {
                let req: Tb375fcMaliHandleIn = read_struct(input)?;
                self.tiler_heaps.remove(&req.handle);
                Ok(0)
            }
            selector::GROUP_CREATE => {
                let req: Tb375fcMaliGroupCreateIn = read_struct(input)?;
                if !self.vms.contains_key(&req.vm_id) {
                    return Err(XnuMaliError::InvalidArgument("unknown vm_id"));
                }
                let handle = self.next_group_handle;
                self.next_group_handle += 1;
                self.groups.insert(handle, req.vm_id);
                let rep = Tb375fcMaliGroupCreateOut {
                    group_handle: handle,
                    csg_slot: 0,
                };
                write_struct(&rep, output)
            }
            selector::GROUP_DESTROY => {
                let req: Tb375fcMaliHandleIn = read_struct(input)?;
                self.groups.remove(&req.handle);
                Ok(0)
            }
            selector::GROUP_SUBMIT => {
                let req: Tb375fcMaliGroupSubmitIn = read_struct(input)?;
                if !self.groups.contains_key(&req.group_handle) {
                    return Err(XnuMaliError::InvalidArgument("unknown group_handle"));
                }
                self.next_fence_seq += 1;
                let seq = self.next_fence_seq;
                let n = (req.submit_count as usize).min(req.submits.len());
                for s in &req.submits[..n] {
                    if s.stream_size > 0 && s.stream_addr != 0 {
                        self.submitted_streams.push(MockSubmittedStream {
                            group_handle: req.group_handle,
                            queue_index: s.queue_index,
                            stream_addr: s.stream_addr,
                            stream_size: s.stream_size,
                            fence_seq: seq,
                        });
                    }
                }
                if self.auto_complete_on_submit {
                    self.completed_seq = seq;
                }
                let rep = Tb375fcMaliGroupSubmitOut { fence_seq: seq };
                write_struct(&rep, output)
            }
            selector::FENCE_WAIT => {
                let req: Tb375fcMaliFenceWaitIn = read_struct(input)?;
                if self.auto_complete_on_submit && req.fence_seq <= self.next_fence_seq {
                    self.completed_seq = self.completed_seq.max(req.fence_seq);
                }
                let rep = Tb375fcMaliFenceWaitOut {
                    signaled: u32::from(self.completed_seq >= req.fence_seq),
                    pad: 0,
                    current_seq: self.completed_seq,
                };
                write_struct(&rep, output)
            }
            selector::GROUP_GET_STATE => {
                let _req: Tb375fcMaliHandleIn = read_struct(input)?;
                let rep = Tb375fcMaliGroupStateOut {
                    state: if self.inject_group_fatal {
                        group_state::FATAL
                    } else {
                        group_state::HEALTHY
                    },
                    fatal_queues: if self.inject_group_fatal { 1 } else { 0 },
                };
                write_struct(&rep, output)
            }
            selector::DEBUG_LOG => {
                let req: Tb375fcMaliDebugLogIn = read_struct(input)?;
                let nul = req.msg.iter().position(|&b| b == 0).unwrap_or(req.msg.len());
                let s = String::from_utf8_lossy(&req.msg[..nul]).into_owned();
                self.debug_logs.push(s);
                Ok(0)
            }
            _ => Err(XnuMaliError::UnsupportedSelector(sel)),
        }
    }

    fn map_bo_memory(&mut self, bo_handle: u32) -> Result<(*mut u8, usize), XnuMaliError> {
        let bo = self
            .bos
            .get_mut(&bo_handle)
            .ok_or(XnuMaliError::InvalidBoHandle)?;
        if let Some(p) = bo.imported_ptr {
            return Ok((p, bo.size));
        }
        Ok((bo.backing.as_mut_ptr(), bo.size))
    }

    fn unmap_bo_memory(&mut self, _bo_handle: u32, _addr: *mut u8) -> Result<(), XnuMaliError> {
        Ok(())
    }
}
