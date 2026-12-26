// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <sys/types.h>
#include <cstdint>
#include <optional>
#include <string>

namespace droidvm::vm {
// QEMU's virt machine maps two flash banks of a fixed 64 MiB each, and
// pflash_cfi01 refuses a drive whose size is not exactly one bank. The
// shipped ArmVirtQemu edk2-qemu.fd (3 MiB) and the UEFI vars template
// (768 KiB) are smaller than one bank, so they cannot be attached as pflash
// drives as they are: QEMU would have to fall back to -bios, which drops the
// variable store (boot entries, BootOrder) on every launch.
inline constexpr int64_t qemu_pflash_bank_size = 64LL * 1024 * 1024;

// The two flash images a QEMU UEFI launch boots from: the originals when
// both are already one bank, or padded 64 MiB copies of them.
struct QemuPflashImages {
    std::string firmware, vars;
};

// Prepare the pflash images for a QEMU UEFI launch. `firmware` and `vars` are
// the configured paths (or the shipped defaults); `cache_dir` and `data_dir`
// are the daemon's cache and data roots.
//
// An image that is already exactly one bank is used as it is. A smaller image
// is copied into a sparse 64 MiB file padded with zeros (QEMU only reads the
// leading bytes; the rest is erased flash):
//  - the firmware copy lives in <cache_dir>/qemu-pflash/ and is named after a
//    digest of its source path, so different firmware images never share a
//    file. The cache is volatile; the copy is rebuilt whenever its leading
//    bytes no longer match the source;
//  - the vars copy lives in <data_dir>/files/qemu-pflash/ (persistent app
//    storage, next to vms.json), named by VM id and source digest. It is
//    created from the vars template once and then kept, because the guest's
//    UEFI variables are written into it and must survive cache eviction.
//
// Returns nullopt and sets `error` when an image is missing or larger than a
// bank, or the copy cannot be written.
std::optional<QemuPflashImages> prepare_qemu_pflash(const std::string& cache_dir, const std::string& data_dir,
    const std::string& vm_id, const std::string& firmware, const std::string& vars, uid_t owner, std::string& error);

// Delete the staged vars images of a VM that has been removed from the
// inventory. Best effort: never throws, and leaves other VMs untouched.
void remove_qemu_pflash_vars(const std::string& data_dir, const std::string& vm_id);
}
