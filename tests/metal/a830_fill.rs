// SPDX-License-Identifier: BSD-2-Clause-Patent
use metal_plan::{CacheOwnershipTracker, CommandPlan, MemoryLimits, ResourceRegistry, ACCESS_WRITE};
use native_metal_schema::*;
use std::{env, fs, mem::offset_of, path::PathBuf, process::Command};

fn freeze(words: u32, base: u64, offset: u32, value: u32) -> Vec<u8> {
    let mut registry = ResourceRegistry::new(1, MemoryLimits::default());
    let size = offset + words * 4;
    let desc = NmResourceDescriptor {
        token: NmResourceToken { id: 1, generation: 1, kind: ResourceKind::Buffer as u16, flags: 0 },
        gpu_addr: NmGpuAddress {
            va: base, address_space_generation: 1, size_bytes: size.into(), align_bytes: 4096, flags: 0,
        },
        visibility: ResourceRegistry::default_visibility_for(CoherencyMode::NonCoherent, false),
        layout: ImageLayout::Linear as u16, pixel_format: PixelFormat::None as u16,
        width: size, height: 1, stride_bytes: size,
    };
    let token = registry.register_resource(desc, None, None).unwrap();
    let mut plan = CommandPlan::new(1, BackendKind::XnuAdreno, 0, batch_flags::RELEASE_NO_SAMPLING);
    plan.blit_fill_buffer(token, offset.into(), (words * 4).into(), value);
    plan.freeze_to_batch(&registry, &mut CacheOwnershipTracker::default(), 1).unwrap().batch_bytes
}

fn transfers() -> Vec<u8> {
    let mut registry = ResourceRegistry::new(1, MemoryLimits::default());
    let mut buffer = |id: u64| registry.register_resource(NmResourceDescriptor {
        token: NmResourceToken { id, generation: 1, kind: ResourceKind::Buffer as u16, flags: 0 },
        gpu_addr: NmGpuAddress {
            va: id << 32, address_space_generation: 1, size_bytes: 4096, align_bytes: 4096, flags: 0,
        },
        visibility: ResourceRegistry::default_visibility_for(CoherencyMode::NonCoherent, false),
        layout: ImageLayout::Linear as u16, pixel_format: PixelFormat::None as u16,
        width: 4096, height: 1, stride_bytes: 4096,
    }, None, None).unwrap();
    let (src, dst) = (buffer(8), buffer(9));
    let mut plan = CommandPlan::new(1, BackendKind::XnuAdreno, 0, batch_flags::RELEASE_NO_SAMPLING);
    plan.blit_fill_buffer(src, 64, 64, 0x8765_4321);
    plan.blit_copy_buffer(src, 64, dst, 128, 64);
    plan.signal_event(Some(dst), 512, 7).unwrap();
    plan.wait_event(Some(dst), 512, 7, true).unwrap();
    plan.write_timestamp(dst, 520);
    plan.freeze_to_batch(&registry, &mut CacheOwnershipTracker::default(), 1).unwrap().batch_bytes
}

fn main() {
    let out = PathBuf::from(env::var_os("OUT").unwrap());
    let batch = out.join("fill.bin");
    let ib = out.join("fill.ib");
    let run = |bytes: &[u8]| {
        fs::write(&batch, bytes).unwrap();
        Command::new(out.join("erhai-a830-fill")).arg(&batch).output().unwrap()
    };
    // 1021 full writes, one four-dword write and a wait exactly fill a 20-bit IB.
    let max = 1021 * 1024 + 4;
    for (words, base, offset, value) in [
        (1, 0x2_1000_0000, 12, 0), (1024, 0x2000_0000, 0, u32::MAX),
        (1025, 0xffff_e000, 4096, 0x1234_abcd), (max, 0x1_0000_0000, 4, 0xdead_beef),
    ] {
        let result = run(&freeze(words, base, offset, value));
        assert!(result.status.success(), "{}", String::from_utf8_lossy(&result.stderr));
        fs::write(&ib, result.stdout).unwrap();
        assert!(Command::new(out.join("decode")).arg(words.to_string()).arg(&ib)
            .arg((base + u64::from(offset)).to_string()).arg(value.to_string()).status().unwrap().success());
    }
    let reject = |bytes: &[u8], status: &str| {
        let result = run(bytes);
        assert_eq!(result.status.code(), Some(1));
        assert!(result.stdout.is_empty());
        assert!(String::from_utf8_lossy(&result.stderr).contains(status), "{:?}", result);
    };
    reject(&freeze(max + 1, 0x2000_0000, 0, 1), "NmEmitStatus -11)");
    let valid = freeze(1025, 0xffff_e000, 4096, 0x1234_abcd);
    let hdr = validate_command_batch(&valid, 1).unwrap();
    let args = hdr.commands_offset as usize + offset_of!(NmCommandRecord, inline_args);
    let access = hdr.relocs_offset as usize + offset_of!(NmRelocEntry, access_flags);
    let mask = hdr.resources_offset as usize + offset_of!(NmResourceDescriptor, visibility)
        + offset_of!(NmVisibilityContract, gpu_access_mask);
    let crc = offset_of!(NmCommandBatchHeader, checksum);
    let mut corrupt = valid.clone();
    corrupt[args] ^= 4;
    reject(&corrupt, "NmEmitStatus -5)");
    for (at, change, status) in [
        (args, 4, -1), (args + 8, 8, -4), (args + 8, 1, -10),
        (access, ACCESS_WRITE as u8, -1), (mask, ACCESS_WRITE as u8, -1), (hdr.commands_offset as usize, 1, -12),
    ] {
        let mut bytes = valid.clone();
        bytes[at] ^= change;
        bytes[crc..crc + 4].fill(0);
        let sum = crc32_update(0, &bytes);
        bytes[crc..crc + 4].copy_from_slice(&sum.to_le_bytes());
        validate_command_batch(&bytes, 1).unwrap();
        reject(&bytes, &format!("NmEmitStatus {status})"));
    }
    fs::write(&batch, valid).unwrap();
    fs::write(out.join("transfers.bin"), transfers()).unwrap();
    println!("A830 fill: 4 producer-to-decoder cases and 8 rejected inputs passed");
}
