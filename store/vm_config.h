// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <json/json.h>
#include <functional>
#include <string>
#include <vector>

namespace droidvm::config {
// Options through which a VM configuration reaches the host beyond its own
// disks: host directories shared with the guest, the VM process environment
// (e.g. LD_PRELOAD), raw crosvm/QEMU arguments, serial ports backed by a host
// file, socket or PTY path and, when `trusted_boot_file` is given, boot files
// (UEFI firmware/vars, kernel, initrd) at paths it does not trust. The VM
// process runs as root, so each of these is host access. Configurations from
// VM packages and configuration backups carry them only when the user accepts.
// Each finding is {"kind", "option", "value"[, "root_access"]}: kind is
// shared_dir, environment_variable, extra_option, serial_port or boot_file;
// option names the configuration key (e.g. "shared_dirs[0]",
// "boot.uefi.vars"); value is display text (UTF-8, at most ~512 bytes); a
// shared_dir carries root_access, true when the host side runs as root.
using TrustedPath = std::function<bool(const std::string& path)>;
Json::Value vm_host_access(const Json::Value& vm, const TrustedPath& trusted_boot_file = {});
// The configuration without every option vm_host_access reports.
Json::Value strip_vm_host_access(Json::Value vm, const TrustedPath& trusted_boot_file = {});
// Port of the VMConfig(JSONObject) load-time folds: EDK2 kernel, flat boot
// keys, VM-level port forwards, legacy display/geometry/GPU, serial defaults
// and the xHCI controller. Deterministic and in memory only: the app owns
// vms.json and the daemon never writes the result back.
Json::Value migrate_vm(Json::Value original);
// Enums.optEnum: strict string, Java toUpperCase, unknown names fall back.
std::string java_enum(const Json::Value& object, const char* key, const char* fallback, const std::vector<const char*>& names);
// Console stream names a backend instance registers for this config.
Json::Value vm_streams(const Json::Value& config);
}
