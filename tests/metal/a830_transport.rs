// SPDX-License-Identifier: BSD-2-Clause-Patent
use backend_xnu_adreno::{abi::*, transport::{MockXnuTransport, XnuAdrenoTransport}, XnuAdrenoBackend, XnuAdrenoError};
use metal_plan::{GpuBackendPrimitives, ResourceAllocRequest, ResourceRegistry};
use native_metal_schema::{ADRENO830_CHIP_ID_KGSL, CoherencyMode, ImageLayout, ResourceKind};
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Client {
    wire: MockXnuTransport,
    calls: Arc<Mutex<Vec<u32>>>,
    info: NativeAdrenoAbiDeviceInfo,
}

impl Client {
    fn new() -> Self {
        let mut c = Self::default();
        c.wire.params_flags = params_flags::HOST_IMPORT | 4; // NativeAdrenoParamsGpuPrivate
        c.info = NativeAdrenoAbiDeviceInfo {
            chip_id: ADRENO830_CHIP_ID_KGSL, flags: device_flags::CLIENT_IOVA,
            va_start: 1 << 35, va_size: 8192, ..Default::default()
        };
        c
    }
}

impl XnuAdrenoTransport for Client {
    fn call_tunnel(&mut self, op: u32, input: &[u8], output: &mut [u8]) -> Result<usize, XnuAdrenoError> {
        self.calls.lock().unwrap().push(op);
        if op == method::GET_DEVICE_INFO {
            output.copy_from_slice(as_bytes(&self.info));
            return Ok(output.len());
        }
        self.wire.call_tunnel(op, input, output)
    }
    fn map_cpu_view(&mut self, token: u32) -> Result<(*mut u8, usize), XnuAdrenoError> {
        self.wire.map_cpu_view(token)
    }
    fn unmap_cpu_view(&mut self, token: u32, ptr: *mut u8) -> Result<(), XnuAdrenoError> {
        self.wire.unmap_cpu_view(token, ptr)
    }
}

#[test]
fn distinct_owned_and_imported_buffers_use_the_connection_window() {
    let c = Client::new();
    let calls = c.calls.clone();
    let mut gpu = XnuAdrenoBackend::new(c, 1).unwrap();
    assert!(!gpu.has_memory_pressure().unwrap());
    assert!(!gpu.owned_is_coherent());
    let req = ResourceAllocRequest {
        kind: ResourceKind::Buffer as u16, size_bytes: 4096, align_bytes: 4096,
        layout: ImageLayout::Linear as u16, pixel_format: 0, width: 4096, height: 1, stride_bytes: 4096,
        visibility: ResourceRegistry::default_visibility_for(CoherencyMode::NonCoherent, false),
        external_handle: None,
    };
    let first = gpu.allocate_or_import(&req).unwrap();
    assert_eq!(first.gpu_addr.va, 1 << 35);
    gpu.write_bo(first.token, 4092, b"Gen8").unwrap();
    assert_eq!(gpu.read_bo(first.token, 4092, 4).unwrap(), b"Gen8");
    #[repr(align(4096))]
    struct Page([u8; 4096]);
    let mut page = Page([0; 4096]);
    let second = gpu.allocate_or_import(&ResourceAllocRequest {
        kind: ResourceKind::ExternalIoSurface as u16,
        external_handle: Some(page.0.as_mut_ptr() as u64), ..req
    }).unwrap();
    assert_eq!(second.gpu_addr.va, first.gpu_addr.va + 4096);
    assert!(gpu.bo_is_imported(second.token));
    assert!(gpu.allocate_or_import(&req).is_err());
    gpu.free_bo(second.token).unwrap();
    gpu.free_bo(first.token).unwrap();
    assert_eq!(gpu.free_iova_bytes(), 8192);
    assert_eq!(gpu.transport().wire.live_bo_count(), 0);
    drop(gpu);
    assert_eq!(calls.lock().unwrap().last(), Some(&method::CLOSE_QUEUE));
}

#[test]
fn writable_surface_maintenance_follows_device_info_across_pressure_queries() {
    #[repr(align(4096))]
    struct Page([u8; 4096]);
    let mut page = Page([0; 4096]);
    for (coherent, explicit) in [(false, false), (true, false), (true, true)] {
        let mut client = Client::new();
        if coherent { client.info.flags |= device_flags::CACHED_COHERENT; }
        let mut gpu = XnuAdrenoBackend::new(client, 1).unwrap();
        assert!(!gpu.has_memory_pressure().unwrap());
        assert_eq!(gpu.owned_is_coherent(), coherent);
        let mut visibility = ResourceRegistry::default_visibility_for(CoherencyMode::HostImportExplicitMaint, false);
        visibility.gpu_access_mask = map_perm::READ | map_perm::WRITE;
        // nm_v2_resource_alloc_ex leaves the policy to the backend. An explicit
        // caller requirement must still survive on fully coherent devices.
        if !explicit { visibility.capability_flags = 0; }
        let desc = gpu.allocate_or_import(&ResourceAllocRequest {
            kind: ResourceKind::ExternalIoSurface as u16, size_bytes: 4096, align_bytes: 4096,
            layout: ImageLayout::Linear as u16, pixel_format: native_metal_schema::PixelFormat::Bgra8Unorm as u16,
            width: 32, height: 32, stride_bytes: 128, visibility,
            external_handle: Some(page.0.as_mut_ptr() as u64),
        }).unwrap();
        assert_ne!(desc.visibility.capability_flags & native_metal_schema::visibility_flags::EXTERNAL_SHARED, 0);
        assert_ne!(desc.visibility.capability_flags & native_metal_schema::visibility_flags::GMEM_APPROVED_BY_BACKEND, 0);
        gpu.make_gpu_visible(desc.token).unwrap();
        gpu.make_cpu_visible(desc.token).unwrap();
        assert_eq!(gpu.cpu_clean_count, u64::from(!coherent || explicit));
        assert_eq!(gpu.cpu_invalidate_count, u64::from(!coherent || explicit));
        gpu.free_bo(desc.token).unwrap();
    }
}

#[test]
fn replay_preserves_mappings_but_context_loss_invalidates_them() {
    let mut c = Client::new();
    c.info.va_size = 4 * 4096;
    let mut gpu = XnuAdrenoBackend::new(c, 1).unwrap();
    let request = ResourceAllocRequest {
        kind: ResourceKind::ShaderBinary as u16, size_bytes: 4096, align_bytes: 4096,
        layout: ImageLayout::Linear as u16, pixel_format: 0, width: 4096, height: 1, stride_bytes: 4096,
        visibility: ResourceRegistry::default_visibility_for(CoherencyMode::NonCoherent, false),
        external_handle: None,
    };
    let mut registry = ResourceRegistry::new(gpu.address_space_generation(), Default::default());
    let shader = gpu.allocate_or_import(&request).unwrap();
    registry.register_resource(shader, None, None).unwrap();
    gpu.write_bo(shader.token, 0, b"saved").unwrap();
    let job = gpu.submit_ibs(&[&[0x70100001, 0]], None, 0).unwrap();
    gpu.transport_mut().wire.suspends += 1;
    assert!(matches!(gpu.wait(job, 1000000), Err(XnuAdrenoError::GpuSuspended { .. })));
    gpu.retire(job).unwrap();
    assert_eq!(gpu.map_gpu_va(shader.token).unwrap().va, shader.gpu_addr.va);
    assert_eq!(gpu.read_bo(shader.token, 0, 5).unwrap(), b"saved");
    let next = gpu.allocate_or_import(&request).unwrap();
    registry.register_resource(next, None, None).unwrap();
    let job = gpu.submit_ibs(&[&[0x70100001, 0]], None, 0).unwrap();
    assert!(gpu.wait(job, 1000000).unwrap());
    gpu.retire(job).unwrap();
    gpu.transport_mut().wire.faults += 1;
    gpu.transport_mut().wire.suspends += 1;
    assert!(matches!(gpu.poll_status(), Err(XnuAdrenoError::GpuFault { .. })));
    assert!(gpu.map_gpu_va(shader.token).is_err());
    assert!(gpu.map_gpu_va(next.token).is_err());
    assert!(gpu.poll_status().is_ok());
    gpu.free_bo(next.token).unwrap();
    gpu.free_bo(shader.token).unwrap();
}

#[test]
fn reject_incompatible_device_before_queue_creation() {
    for (chip, start, size, flags) in [(0, 4096, 4096, 1), (ADRENO830_CHIP_ID_KGSL, 0, 4096, 1),
        (ADRENO830_CHIP_ID_KGSL, 4096, 4096, 0), (ADRENO830_CHIP_ID_KGSL, 4096, 4095, 1),
        (ADRENO830_CHIP_ID_KGSL, u64::MAX - 4095, 4096, 1)] {
        let mut c = Client::new();
        let calls = c.calls.clone();
        c.info.chip_id = chip;
        c.info.va_start = start;
        c.info.va_size = size;
        c.info.flags = flags;
        assert!(XnuAdrenoBackend::new(c, 1).is_err());
        assert!(!calls.lock().unwrap().contains(&method::CREATE_QUEUE));
    }
}

#[test]
fn failed_status_after_open_releases_queue_once() {
    let mut c = Client::new();
    let calls = c.calls.clone();
    c.wire.fail_method = Some(method::GET_STATUS);
    assert!(XnuAdrenoBackend::new(c, 1).is_err());
    assert_eq!(*calls.lock().unwrap(), [method::QUERY, method::GET_DEVICE_INFO,
        method::CREATE_QUEUE, method::GET_STATUS, method::CLOSE_QUEUE]);
}
