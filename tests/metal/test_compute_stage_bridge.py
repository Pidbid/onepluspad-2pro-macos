# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the compute bridge and its region and size decoders without a GPU."""
import os
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between

out = Path(sys.argv[1])
bridge = (NATIVE_METAL / 'bridge/NativeMetalObjects.rs').read_text()
functions = [
    "fn get<'a, T>(", "fn get_mut<'a, T>(", 'fn e<E:', 'fn size(', 'fn triple(', 'fn region(',
    'pub extern "C" fn nmb_compute_set_stage_in_region(',
    'pub extern "C" fn nmb_compute_set_stage_in_region_indirect(',
    'pub extern "C" fn nmb_compute_set_imageblock_size(',
    'pub extern "C" fn nmb_compute_pipeline_imageblock_memory_length(',
    'pub extern "C" fn nmb_icb_compute_set_stage_in_region(',
    'pub extern "C" fn nmb_icb_compute_set_imageblock_size(',
]
source = out / 'compute_stage_bridge.rs'
source.write_text(''.join(between(bridge, start, '\n}') + '\n}\n' for start in functions))
exe = out / 'compute-stage-bridge'
subprocess.run(['rustc', '--edition=2021', '--test', 'tests/metal/test_compute_stage.rs', '-o', exe],
               env={**os.environ, 'STAGE_BRIDGE': str(source.resolve())}, check=True)
subprocess.run([exe], check=True)
