// SPDX-License-Identifier: BSD-2-Clause-Patent
//! Runtime endpoints record the values before Metal's clamping, rounding or truncation.
use std::cell::Cell;

include!(env!("STAGE_BRIDGE"));

fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    body().unwrap_or(fallback)
}

#[derive(Debug, PartialEq, Clone, Copy)]
struct Region([u64; 6]);
impl Region {
    fn new_3d(x: u64, y: u64, z: u64, w: u64, h: u64, d: u64) -> Self {
        Self([x, y, z, w, h, d])
    }
}

#[derive(Debug, PartialEq, Clone, Copy)]
struct Size(u64, u64, u64);
impl Size {
    fn new(w: u64, h: u64, d: u64) -> Self { Self(w, h, d) }
}

pub struct NmbComputePipeline(Pipeline);
struct Pipeline(Cell<Option<Size>>);
impl Pipeline {
    fn imageblock_memory_length_for_dimensions(&self, dimensions: Size) -> u64 {
        self.0.set(Some(dimensions));
        0x1_0000_0120
    }
}

pub struct NmbBuffer(Storage);
struct Storage(u32);
impl Storage {
    fn live(&self) -> Result<&u32, String> { Ok(&self.0) }
}

#[derive(Default)]
pub struct NmbEncoder {
    region: Cell<Option<Region>>,
    indirect: Cell<Option<(u32, u64)>>,
    imageblock: Cell<Option<(u64, u64)>>,
}
impl NmbEncoder {
    fn set_stage_in_region(&self, region: Region) -> Result<(), ()> {
        self.region.set(Some(region));
        Ok(())
    }
    fn set_stage_in_region_indirect(&self, buffer: &u32, offset: u64) -> Result<(), ()> {
        self.indirect.set(Some((*buffer, offset)));
        Ok(())
    }
    fn set_imageblock_size(&self, width: u64, height: u64) -> Result<(), ()> {
        if width > 65536 || height > 65536 { return Err(()); }
        self.imageblock.set(Some((width, height)));
        Ok(())
    }
}
fn compute<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut NmbEncoder, String> {
    get_mut(encoder)
}

pub struct NmbIndirectCommandBuffer([NmbEncoder; 3]);
fn compute_command<'a>(icb: *const NmbIndirectCommandBuffer, index: u64) -> Result<&'a NmbEncoder, String> {
    get(icb)?.0.get(index as usize).ok_or_else(|| "bad command index".into())
}

#[test]
fn direct_and_buffer_regions_preserve_all_words() {
    let mut encoder = NmbEncoder::default();
    let words = [0x1_0000_0003, 5, 7, 11, 13, 17];
    assert!(nmb_compute_set_stage_in_region(&mut encoder, words.as_ptr()));
    assert_eq!(encoder.region.get(), Some(Region(words)));
    let mut buffer = NmbBuffer(Storage(53));
    assert!(nmb_compute_set_stage_in_region_indirect(&mut encoder, &mut buffer, 0x1_0000_0020));
    assert_eq!(encoder.indirect.get(), Some((53, 0x1_0000_0020)));
    assert!(!nmb_compute_set_stage_in_region_indirect(&mut encoder, std::ptr::null_mut(), 0));
}

#[test]
fn imageblock_size_and_memory_preserve_axes_and_result() {
    let mut encoder = NmbEncoder::default();
    assert!(nmb_compute_set_imageblock_size(&mut encoder, 32, 8));
    assert!(!nmb_compute_set_imageblock_size(&mut encoder, 0x1_0000_0001, 4));
    assert_eq!(encoder.imageblock.get(), Some((32, 8)));
    let pipeline = NmbComputePipeline(Pipeline(Cell::new(None)));
    assert_eq!(nmb_compute_pipeline_imageblock_memory_length(&pipeline, [16, 8, 2].as_ptr()), 0x1_0000_0120);
    assert_eq!(pipeline.0.0.get(), Some(Size(16, 8, 2)));
}

#[test]
fn indirect_commands_update_only_the_addressed_slot() {
    let icb = NmbIndirectCommandBuffer(Default::default());
    let words = [11, 7, 3, 9, 5, 1];
    assert!(nmb_icb_compute_set_stage_in_region(&icb, 2, words.as_ptr()));
    assert!(nmb_icb_compute_set_imageblock_size(&icb, 1, 4, 16));
    assert!(!nmb_icb_compute_set_imageblock_size(&icb, 1, 4, 0x1_0000_0001));
    assert_eq!(icb.0[2].region.get(), Some(Region(words)));
    assert_eq!(icb.0[1].imageblock.get(), Some((4, 16)));
    assert_eq!(icb.0[1].region.get(), None);
    assert_eq!(icb.0[2].imageblock.get(), None);
}
