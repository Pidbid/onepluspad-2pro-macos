# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the deferred frontend setter through the real Rust bridge on the host."""
import os
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between, frontend_source

out = Path(sys.argv[1])
bridge = (NATIVE_METAL / 'bridge/NativeMetalObjects.rs').read_text()
export = out / 'amplification.rs'
export.write_text(between(bridge, '#[unsafe(no_mangle)]\npub extern "C" fn nmb_render_set_vertex_amplification_count(', '\n}') + '\n}')

# Translate only Objective-C message sends; run the captured command after overwriting the caller's mappings.
method = between(frontend_source(), '- (void)setVertexAmplificationCount:', '\n}')
body = method.split('{', 1)[1].replace('[self.commandBuffer refuse:@"invalid view mappings"]', 'self.refused=true')
body = body.replace('[self check:', 'assert(').replace(' what:"setVertexAmplificationCount"]', ')')
source = out / 'amplification.cpp'
source.write_text('''
#include "NativeMetalObjects.h"
#include <array>
#include <cassert>
#include <functional>
using NSUInteger = size_t;
struct MTLVertexAmplificationViewMapping { uint32_t viewportArrayIndexOffset, renderTargetArrayIndexOffset; };
struct Encoder {
    NmbEncoder *handle;
    bool refused = false;
    std::function<void()> pending;
    void set(NSUInteger count, const MTLVertexAmplificationViewMapping *mappings) {
        auto &self = *this;
        #define ENCODE(...) pending = [=]{__VA_ARGS__;}
''' + body + '''
    }
};
extern "C" void encode(NmbEncoder *encoder) {
    Encoder e{encoder};
    MTLVertexAmplificationViewMapping views[] = {{3, 7}, {5, 1}};
    e.set(2, views);
    views[0] = views[1] = {};
    e.pending();
    e.set(2, nullptr);
    e.pending();
    e.pending = nullptr;
    e.set(9, views);
    assert(e.refused && !e.pending);
}
''')
obj = out / 'amplification.o'
subprocess.run(['c++', '-std=c++17', '-I', NATIVE_METAL / 'bridge', '-c', source, '-o', obj], check=True)
exe = out / 'vertex-amplification'
subprocess.run(['rustc', '--edition=2021', '--test', 'tests/metal/test_vertex_amplification.rs',
                '-C', f'link-arg={obj}', '-C', 'link-arg=-lc++' if sys.platform == 'darwin' else 'link-arg=-lstdc++', '-o', exe],
               env={**os.environ, 'AMPLIFICATION_BRIDGE': str(export.resolve())}, check=True)
subprocess.run([exe], check=True)
