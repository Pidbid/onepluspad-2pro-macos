// SPDX-License-Identifier: BSD-2-Clause-Patent
//! Run the real encoder FFI against a small binding table standing in for the GPU runtime.
use std::ffi::c_void;

include!(env!("STRIDE_BRIDGE"));

fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T {
    body().unwrap_or(fallback)
}

struct VertexBufferLayoutDescriptor(Option<u32>);
impl VertexBufferLayoutDescriptor {
    fn new(stride: Option<u32>) -> Self { Self(stride) }
}

struct Buffer(Vec<u8>);
impl Buffer {
    fn live(&self) -> Result<&Self, String> { Ok(self) }
}
pub struct NmbBuffer(Buffer);
pub enum NmbEncoder {
    Compute(Bindings),
    Render(Bindings),
}

#[derive(Default, Debug, PartialEq)]
struct Binding {
    bytes: Vec<u8>,
    offset: u64,
    stride: Option<u64>,
}

#[derive(Default)]
pub struct Bindings([Binding; 8]);

macro_rules! plain {
    ($buffer:ident, $offset:ident, $bytes:ident) => {
        fn $buffer(&mut self, b: Option<&Buffer>, offset: u64, index: u32) -> Result<(), ()> {
            let bytes = b.map(|b| b.0.clone()).unwrap_or_default();
            self.0[index as usize] = Binding { bytes, offset, stride: None };
            Ok(())
        }
        fn $offset(&mut self, offset: u64, index: u32) -> Result<(), ()> {
            let binding = &mut self.0[index as usize];
            binding.offset = offset;
            binding.stride = None;
            Ok(())
        }
        fn $bytes(&mut self, bytes: &[u8], index: u32) -> Result<(), ()> {
            self.0[index as usize] = Binding { bytes: bytes.to_vec(), ..Binding::default() };
            Ok(())
        }
    };
}

macro_rules! strided {
    ($buffer:ident, $offset:ident, $bytes:ident) => {
        fn $buffer(&mut self, b: Option<&Buffer>, offset: u64, stride: u64, index: u32) -> Result<(), ()> {
            self.set_buffer(b, offset, index)?;
            self.0[index as usize].stride = Some(stride);
            Ok(())
        }
        fn $offset(&mut self, offset: u64, stride: u64, index: u32) -> Result<(), ()> {
            self.set_buffer_offset(offset, index)?;
            self.0[index as usize].stride = Some(stride);
            Ok(())
        }
        fn $bytes(&mut self, bytes: &[u8], stride: u64, index: u32) -> Result<(), ()> {
            self.set_bytes(bytes, index)?;
            self.0[index as usize].stride = Some(stride);
            Ok(())
        }
    };
}

impl Bindings {
    plain!(set_buffer, set_buffer_offset, set_bytes);
    plain!(set_vertex_buffer, set_vertex_buffer_offset, set_vertex_bytes);
    plain!(set_fragment_buffer, set_fragment_buffer_offset, set_fragment_bytes);
    plain!(set_tile_buffer, set_tile_buffer_offset, set_tile_bytes);
    strided!(set_buffer_with_stride, set_buffer_offset_with_stride, set_bytes_with_stride);
    strided!(set_vertex_buffer_with_stride, set_vertex_buffer_offset_with_stride, set_vertex_bytes_with_stride);
}

#[test]
fn dynamic_layout_is_not_a_fixed_four_gib_stride() {
    let mut layout = NmbVertexLayout { stride: u64::MAX, step_function: 1, step_rate: 1 };
    assert_eq!(layout_stride(&layout), None);
    layout.stride = 16;
    assert_eq!(layout_stride(&layout), Some(16));
}

#[test]
fn buffer_offset_and_inline_bytes_replace_the_selected_binding() {
    let mut buffer = NmbBuffer(Buffer(vec![0x5a; 64]));
    let inline = [9u8, 3, 1, 7];
    for (stage, mut encoder) in [(0, NmbEncoder::Compute(Bindings::default())), (1, NmbEncoder::Render(Bindings::default()))] {
        let check = |encoder: &NmbEncoder, offset, stride, bytes: &[u8]| {
            let (NmbEncoder::Compute(b) | NmbEncoder::Render(b)) = encoder;
            assert_eq!(b.0[5], Binding { bytes: bytes.to_vec(), offset, stride });
        };
        for (stride, expected) in [(1 << 32 | 16, Some(1 << 32 | 16)), (u64::MAX, None)] {
            assert!(nmb_encoder_set_buffer(&mut encoder, stage, &mut buffer, 8, stride, 5));
            check(&encoder, 8, expected, &buffer.0.0);
            assert!(nmb_encoder_set_buffer_offset(&mut encoder, stage, 12, 24, 5));
            check(&encoder, 12, Some(24), &buffer.0.0);
            assert!(nmb_encoder_set_buffer_offset(&mut encoder, stage, 4, stride, 5));
            check(&encoder, 4, expected, &buffer.0.0);
            // SAFETY: inline lives through this call and has the given byte length.
            assert!(unsafe { nmb_encoder_set_bytes(&mut encoder, stage, inline.as_ptr().cast(), inline.len(), stride, 5) });
            check(&encoder, 0, expected, &inline);
        }
        assert!(nmb_encoder_set_buffer(&mut encoder, stage, std::ptr::null_mut(), 0, 8, 5));
        check(&encoder, 0, Some(8), &[]);
    }
}
