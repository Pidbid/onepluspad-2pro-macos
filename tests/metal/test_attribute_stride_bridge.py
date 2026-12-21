# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the production layout conversion and encoder exports without a Vulkan device."""
import os
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between

out = Path(sys.argv[1])
bridge = (NATIVE_METAL / 'bridge/NativeMetalObjects.rs').read_text()
source = out / 'stride_bridge.rs'
source.write_text(
    between(bridge, "fn get<'a, T>", 'fn release<T>')
    + between(bridge, 'fn e<E:', '/// Typed classification')
    + between(bridge, "fn optional<'a, T>", '#[unsafe(no_mangle)]\npub extern "C" fn nmb_encoder_set_texture')
    + between(bridge, 'pub struct NmbVertexLayout {', '#[repr(C)]')
    + 'fn layout_stride(l: &NmbVertexLayout) -> Option<u32> {\n'
    + between(bridge, 'VertexBufferLayoutDescriptor::new(', ';')
    + '.0\n}\n'
)
exe = out / 'attribute-stride-bridge'
subprocess.run(
    ['rustc', '--edition=2021', '--test', 'tests/metal/test_attribute_stride.rs', '-o', exe],
    env={**os.environ, 'STRIDE_BRIDGE': str(source.resolve())},
    check=True,
)
subprocess.run([exe], check=True)
