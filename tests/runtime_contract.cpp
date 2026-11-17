// SPDX-License-Identifier: GPL-3.0-or-later
#include "contracts.h"
#include "common/identity.h"
#include "runtime/log.h"
#include "runtime/cleanup.h"
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <algorithm>
#include <cerrno>

using namespace droidvm;
using namespace droidvm::test;
namespace {
struct Temporary {
    std::string path = "/data/local/tmp/droidvm-log-" + random_id(false);
    Fd directory;
    Temporary() {
        check(mkdir(path.c_str(), 0700) == 0, "create test directory");
        directory = Fd(open(path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
        check(directory.get() >= 0, "open test directory");
    }
    ~Temporary() {
        unlinkat(directory.get(), "daemon.log", 0);
        rmdir(path.c_str());
    }
};
std::string contents(int fd) {
    struct stat info{};
    check(fstat(fd, &info) == 0, "stat reader");
    check(info.st_size >= 0 && static_cast<uint64_t>(info.st_size) <= RuntimeLog::max_bytes, "bounded log");
    std::string result(static_cast<size_t>(info.st_size), '\0');
    check(pread(fd, result.data(), result.size(), 0) == static_cast<ssize_t>(result.size()), "read log");
    return result;
}
void bounds_and_reader() {
    Temporary temp;
    RuntimeLog log(temp.directory.get(), getuid());
    Fd reader(openat(temp.directory.get(), "daemon.log", O_RDONLY | O_CLOEXEC));
    struct stat original{};
    check(fstat(reader.get(), &original) == 0, "open reader");
    std::string message(RuntimeLog::max_message * 3, 'x');
    log.write("INFO", message);
    check(contents(reader.get()).find("[truncated]") != std::string::npos, "oversized message truncated");
    for (int i = 0; i < 300; ++i) log.write("INFO", message);
    log.write("INFO", "tail\nrecord\rinjection");
    const auto text = contents(reader.get());
    check(text.find("older records discarded") != std::string::npos, "bound resets old records");
    check(text.find("tail record injection\n") != std::string::npos, "line injection removed");
    struct stat current{};
    check(fstatat(temp.directory.get(), "daemon.log", &current, 0) == 0 && original.st_ino == current.st_ino,
          "open viewer keeps current inode");
    check((current.st_mode & 0777) == 0600, "private log");
}
void parallel_and_restart() {
    Temporary temp;
    {
        RuntimeLog log(temp.directory.get(), getuid());
        std::vector<std::thread> writers;
        for (int worker = 0; worker < 4; ++worker) writers.emplace_back([&, worker] {
            for (int i = 0; i < 100; ++i)
                log.write("INFO", "worker=" + std::to_string(worker) + " record=" + std::to_string(i));
        });
        for (auto& thread : writers) thread.join();
    }
    RuntimeLog restarted(temp.directory.get(), getuid());
    restarted.write("INFO", "restart");
    Fd reader(openat(temp.directory.get(), "daemon.log", O_RDONLY | O_CLOEXEC));
    const auto text = contents(reader.get());
    check(std::count(text.begin(), text.end(), '\n') == 401, "concurrent lines and restart retained");
    for (int worker = 0; worker < 4; ++worker)
        for (int i = 0; i < 100; ++i)
            check(text.find("worker=" + std::to_string(worker) + " record=" + std::to_string(i) + '\n') != std::string::npos,
                  "complete concurrent record");
}
void startup_failure_record() {
    // The app's --data-dir: failures before RuntimeLog exists go to cache/daemon.log.
    Temporary data;
    struct RemoveCache {
        int parent;
        ~RemoveCache() {
            Fd cache(openat(parent, "cache", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (cache.get() >= 0) for (const char* name : {"daemon.log", "target"}) unlinkat(cache.get(), name, 0);
            unlinkat(parent, "cache", AT_REMOVEDIR);
        }
    } remove_cache{data.directory.get()};
    struct stat info{};
    append_startup_failure(data.path, "no cache directory");
    check(fstatat(data.directory.get(), "cache", &info, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT, "startup record creates no directory");
    check(mkdirat(data.directory.get(), "cache", 0700) == 0, "create cache directory");
    Fd cache(openat(data.directory.get(), "cache", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    check(cache.get() >= 0, "open cache directory");
    append_startup_failure(data.path, "another daemon owns the runtime lock\ninjected");
    {
        RuntimeLog log(cache.get(), getuid());
        log.write("INFO", "starting");
    }
    append_startup_failure(data.path, "second");
    {
        Fd reader(openat(cache.get(), "daemon.log", O_RDONLY | O_CLOEXEC));
        const auto text = contents(reader.get());
        check(text.find(" ERROR droidvmd: startup failed: another daemon owns the runtime lock injected\n") != std::string::npos
            && text.find(" INFO droidvmd: starting\n") != std::string::npos && text.find(" ERROR droidvmd: startup failed: second\n") != std::string::npos
            && std::count(text.begin(), text.end(), '\n') == 3, "startup failures append single-line records a later daemon keeps");
        check(fstat(reader.get(), &info) == 0 && (info.st_mode & 0777) == 0600 && info.st_uid == getuid(), "startup record keeps the private log mode");
    }
    check(unlinkat(cache.get(), "daemon.log", 0) == 0, "remove log");
    Fd target(openat(cache.get(), "target", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    check(target.get() >= 0 && symlinkat("target", cache.get(), "daemon.log") == 0, "plant log link");
    append_startup_failure(data.path, "through link");
    check(fstat(target.get(), &info) == 0 && info.st_size == 0, "startup record never follows a link");
    check(unlinkat(cache.get(), "daemon.log", 0) == 0, "remove link");
    Fd oversized(openat(cache.get(), "daemon.log", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    const auto size = static_cast<off_t>(RuntimeLog::max_bytes + 1);
    check(oversized.get() >= 0 && ftruncate(oversized.get(), size) == 0, "oversized log");
    append_startup_failure(data.path, "oversized");
    check(fstat(oversized.get(), &info) == 0 && info.st_size == size, "startup record never grows or truncates an oversized log");
}
void cleanup_continues_after_failure() {
    Cleanup cleanup;
    std::vector<std::string> stages;
    auto report = [&](const char* stage, const char*) {
        stages.emplace_back(stage);
        throw std::runtime_error("diagnostic sink failed");
    };
    check(!cleanup.attempt("VMs", [] { throw std::runtime_error("stop failed"); }, report), "failed cleanup reported");
    check(cleanup.attempt("USB", [&] { stages.emplace_back("USB"); }, report), "USB cleanup still runs");
    check(!cleanup.attempt("network", [] { throw 1; }, report), "nonstandard failure contained");
    check(cleanup.attempt("files", [&] { stages.emplace_back("files"); }, report), "final cleanup still runs");
    check(stages == std::vector<std::string>({"VMs", "USB", "network", "files"}), "dependency order retained after failures");
    check(cleanup.failed(), "later success does not erase failure");
}
void write_failure() {
    Temporary temp;
    RuntimeLog log(temp.directory.get(), getuid());
    struct rlimit original{};
    check(getrlimit(RLIMIT_FSIZE, &original) == 0, "get file limit");
    auto old_signal = signal(SIGXFSZ, SIG_IGN);
    auto limited = original;
    limited.rlim_cur = 0;
    check(setrlimit(RLIMIT_FSIZE, &limited) == 0, "inject write failure");
    log.write("ERROR", "cannot write");
    check(setrlimit(RLIMIT_FSIZE, &original) == 0, "restore file limit");
    signal(SIGXFSZ, old_signal);
    log.write("INFO", "sink remains disabled");
    Fd reader(openat(temp.directory.get(), "daemon.log", O_RDONLY | O_CLOEXEC));
    check(contents(reader.get()).empty(), "failed sink disabled without terminating process");
}
}
int main() {
    return run({{"bounded_records_same_reader_inode", bounds_and_reader},
                {"concurrent_lines_and_restart", parallel_and_restart},
                {"write_failure_disables_sink", write_failure},
                {"startup_failure_record", startup_failure_record},
                {"cleanup_continues_after_failure", cleanup_continues_after_failure}});
}
