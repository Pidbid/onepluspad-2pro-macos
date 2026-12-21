// SPDX-License-Identifier: BSD-2-Clause-Patent
//! Record the arguments at the metal2vulkan RenderCommandEncoder boundary.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
struct VertexAmplificationViewMapping(u32, u32);

impl VertexAmplificationViewMapping {
    fn new(viewport: u32, layer: u32) -> Self { Self(viewport, layer) }
}

#[derive(Default)]
pub struct NmbEncoder {
    calls: Vec<(u64, Option<Vec<VertexAmplificationViewMapping>>)>,
}

impl NmbEncoder {
    fn set_vertex_amplification_count(&mut self, count: u64, mappings: Option<&[VertexAmplificationViewMapping]>) -> Result<(), String> {
        self.calls.push((count, mappings.map(<[_]>::to_vec)));
        Ok(())
    }
}

fn render<'a>(encoder: *mut NmbEncoder) -> Result<&'a mut NmbEncoder, String> {
    unsafe { encoder.as_mut() }.ok_or_else(|| "null encoder".into())
}

fn guard<T>(fallback: T, body: impl FnOnce() -> Result<T, String>) -> T { body().unwrap_or(fallback) }
fn e(_: &str) -> fn(String) -> String { std::convert::identity }

include!(env!("AMPLIFICATION_BRIDGE"));

#[test]
fn deferred_mappings_and_reset() {
    extern "C" { fn encode(encoder: *mut std::ffi::c_void); }
    let mut encoder = NmbEncoder::default();
    unsafe { encode(std::ptr::from_mut(&mut encoder).cast()) };
    assert_eq!(encoder.calls, [(2, Some(vec![VertexAmplificationViewMapping(3, 7), VertexAmplificationViewMapping(5, 1)])), (2, None)]);
}

#[test]
fn oversized_array_is_refused_before_dispatch() {
    let mut encoder = NmbEncoder::default();
    assert!(!nmb_render_set_vertex_amplification_count(&mut encoder, 9, [0; 18].as_ptr()));
    assert!(encoder.calls.is_empty());
}
