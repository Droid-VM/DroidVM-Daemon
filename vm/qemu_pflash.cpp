// SPDX-License-Identifier: GPL-3.0-or-later
#include "qemu_pflash.h"
#include "common/fd.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace droidvm::vm {
namespace {
std::atomic<unsigned> staging_counter{0};
std::string errno_text() { return std::strerror(errno); }

// FNV-1a over a source path: names a staged image after the file it was made
// from, so different sources never share (and overwrite) one copy.
std::string source_key(const std::string& path) {
    uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char byte : path) { hash ^= byte; hash *= 1099511628211ULL; }
    static constexpr char hex[] = "0123456789abcdef";
    std::string key(16, '0');
    for (int index = 15; index >= 0; --index) { key[static_cast<size_t>(index)] = hex[hash & 15]; hash >>= 4; }
    return key;
}

bool safe_vm_id(const std::string& vm_id) {
    return !vm_id.empty() && vm_id != "." && vm_id != ".." &&
        vm_id.find('/') == std::string::npos && vm_id.find('\0') == std::string::npos;
}

// Regular file size, or -1 when the path is missing or not a regular file.
int64_t regular_size(const std::string& path) {
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) return -1;
    return static_cast<int64_t>(info.st_size);
}

bool write_all(int fd, const char* data, size_t size) {
    while (size > 0) {
        const auto written = ::write(fd, data, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        data += written;
        size -= static_cast<size_t>(written);
    }
    return true;
}

// Whether the first `length` bytes of `target` equal `source`.
bool prefix_matches(const std::string& source, const std::string& target, int64_t length) {
    Fd a(open(source.c_str(), O_RDONLY | O_CLOEXEC));
    Fd b(open(target.c_str(), O_RDONLY | O_CLOEXEC));
    if (a.get() < 0 || b.get() < 0) return false;
    char left[65536], right[65536];
    int64_t offset = 0;
    while (offset < length) {
        const auto want = static_cast<size_t>(std::min<int64_t>(length - offset, sizeof(left)));
        ssize_t got_a;
        do { got_a = ::read(a.get(), left, want); } while (got_a < 0 && errno == EINTR);
        if (got_a <= 0) return false;
        ssize_t got_b;
        do { got_b = ::read(b.get(), right, static_cast<size_t>(got_a)); } while (got_b < 0 && errno == EINTR);
        if (got_b != got_a || std::memcmp(left, right, static_cast<size_t>(got_a)) != 0) return false;
        offset += got_a;
    }
    return true;
}

// Create `path` if missing and make sure the app uid owns it. droidvmd may
// run as root; a root-owned 0700 directory would keep the app from
// traversing or cleaning up the staged images inside it.
bool ensure_directory(const std::string& path, uid_t owner, std::string& error) {
    if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
        error = "cannot create " + path + ": " + errno_text();
        return false;
    }
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        error = path + " is not a directory";
        return false;
    }
    if (geteuid() == 0 && info.st_uid != owner && chown(path.c_str(), owner, owner) != 0) {
        error = "cannot own " + path + ": " + errno_text();
        return false;
    }
    return true;
}

// Write a sparse 64 MiB image at `target`: the first `source_size` bytes are
// copied from `source`, the remainder reads as zeros without taking blocks.
bool stage(const std::string& source, const std::string& target, int64_t source_size, uid_t owner, std::string& error) {
    Fd in(open(source.c_str(), O_RDONLY | O_CLOEXEC));
    if (in.get() < 0) { error = "cannot open " + source + ": " + errno_text(); return false; }
    const auto temporary = target + "." + std::to_string(getpid()) + "." + std::to_string(++staging_counter) + ".tmp";
    Fd out(open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
    if (out.get() < 0) { error = "cannot create " + temporary + ": " + errno_text(); return false; }
    char buffer[65536];
    int64_t copied = 0;
    while (copied < source_size) {
        const auto want = static_cast<size_t>(std::min<int64_t>(source_size - copied, sizeof(buffer)));
        ssize_t got;
        do { got = ::read(in.get(), buffer, want); } while (got < 0 && errno == EINTR);
        if (got <= 0) { ::unlink(temporary.c_str()); error = "cannot read " + source + ": " + errno_text(); return false; }
        if (!write_all(out.get(), buffer, static_cast<size_t>(got))) {
            ::unlink(temporary.c_str());
            error = "cannot write " + temporary + ": " + errno_text();
            return false;
        }
        copied += got;
    }
    // Pad to the bank with zeros. The flash beyond the image is erased (0xff)
    // in a real chip, but nothing reads it; a sparse tail costs no blocks.
    if (ftruncate(out.get(), static_cast<off_t>(qemu_pflash_bank_size)) != 0) {
        ::unlink(temporary.c_str());
        error = "cannot size " + temporary + ": " + errno_text();
        return false;
    }
    if ((geteuid() == 0 && fchown(out.get(), owner, owner) != 0) || fchmod(out.get(), 0600) != 0 || fsync(out.get()) != 0) {
        ::unlink(temporary.c_str());
        error = "cannot finish " + temporary + ": " + errno_text();
        return false;
    }
    out = Fd();
    if (rename(temporary.c_str(), target.c_str()) != 0) {
        ::unlink(temporary.c_str());
        error = "cannot install " + target + ": " + errno_text();
        return false;
    }
    return true;
}

// Make `target` a 64 MiB image seeded from `source`. With `keep_existing` an
// already valid target is left alone (it holds guest-written variables);
// otherwise it is refreshed when its leading bytes no longer match `source`.
bool ensure(const std::string& source, const std::string& target, bool keep_existing, uid_t owner, std::string& error) {
    const auto source_size = regular_size(source);
    if (source_size <= 0) { error = "cannot read " + source; return false; }
    if (source_size > qemu_pflash_bank_size) { error = source + " is larger than one 64 MiB flash bank"; return false; }
    if (regular_size(target) == qemu_pflash_bank_size && (keep_existing || prefix_matches(source, target, source_size)))
        return true;
    return stage(source, target, source_size, owner, error);
}
}

std::optional<QemuPflashImages> prepare_qemu_pflash(const std::string& cache_dir, const std::string& data_dir,
    const std::string& vm_id, const std::string& firmware, const std::string& vars, uid_t owner, std::string& error) {
    const auto firmware_size = regular_size(firmware);
    if (firmware_size <= 0) { error = "cannot read " + firmware; return std::nullopt; }
    const auto vars_size = regular_size(vars);
    if (vars_size <= 0) { error = "cannot read " + vars; return std::nullopt; }
    // Already one bank each: use them as they are.
    if (firmware_size == qemu_pflash_bank_size && vars_size == qemu_pflash_bank_size)
        return QemuPflashImages{firmware, vars};
    QemuPflashImages images;
    if (firmware_size == qemu_pflash_bank_size) {
        images.firmware = firmware;
    } else {
        if (cache_dir.empty()) { error = "cache directory unavailable"; return std::nullopt; }
        const auto directory = cache_dir + "/qemu-pflash";
        if (!ensure_directory(directory, owner, error)) return std::nullopt;
        images.firmware = directory + "/firmware-" + source_key(firmware) + ".fd";
        if (!ensure(firmware, images.firmware, false, owner, error)) return std::nullopt;
    }
    if (vars_size == qemu_pflash_bank_size) {
        images.vars = vars;
    } else {
        if (data_dir.empty()) { error = "data directory unavailable"; return std::nullopt; }
        if (!safe_vm_id(vm_id)) { error = "invalid VM id for the UEFI vars image"; return std::nullopt; }
        if (!ensure_directory(data_dir + "/files", owner, error)) return std::nullopt;
        const auto directory = data_dir + "/files/qemu-pflash";
        if (!ensure_directory(directory, owner, error)) return std::nullopt;
        images.vars = directory + "/vars-" + vm_id + "-" + source_key(vars) + ".fd";
        if (!ensure(vars, images.vars, true, owner, error)) return std::nullopt;
    }
    return images;
}

void remove_qemu_pflash_vars(const std::string& data_dir, const std::string& vm_id) {
    if (data_dir.empty() || !safe_vm_id(vm_id)) return;
    const auto directory = data_dir + "/files/qemu-pflash";
    DIR* listing = opendir(directory.c_str());
    if (!listing) return;
    const auto prefix = "vars-" + vm_id + "-";
    while (const auto* entry = readdir(listing)) {
        const std::string_view name(entry->d_name);
        if (!name.starts_with(prefix) || !name.ends_with(".fd")) continue;
        unlink((directory + "/" + std::string(name)).c_str());
    }
    closedir(listing);
}
}
