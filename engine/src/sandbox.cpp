#include "sandbox.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <seccomp.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr const char* CGROUP_ROOT = "/sys/fs/cgroup";
constexpr const char* CGROUP_POOL = "/sys/fs/cgroup/oj_sandbox_pool";
constexpr const char* CGROUP_HOST_LEAF = "/sys/fs/cgroup/host_leaf";
constexpr const char* RUN_ROOT = "/run/oj";
constexpr uid_t SANDBOX_UID = 65534;
constexpr gid_t SANDBOX_GID = 65534;
constexpr size_t CHILD_STACK_SIZE = 1024 * 1024;
constexpr rlim_t MAX_OUTPUT_BYTES = 16ULL * 1024 * 1024;

bool g_has_memory_controller = true;
bool g_cgroup_pool_ready = false;
bool g_has_memory_peak = false;
bool g_has_memory_events = false;
bool g_has_cgroup_kill = false;
bool g_has_memory_current = false;
bool g_has_memory_max = false;

struct ChildArgs {
    int sync_rd;
    int sync_wr;
    const char* workdir;
    int time_limit_ms;
};

std::string read_file_string(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool contains_token(const std::string& text, const std::string& token) {
    std::istringstream iss(text);
    std::string word;
    while (iss >> word) {
        if (word == token) {
            return true;
        }
    }
    return false;
}

bool write_all(int fd, const char* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t n = write(fd, data + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

bool read_exact(int fd, char* data, size_t len) {
    size_t offset = 0;
    while (offset < len) {
        ssize_t n = read(fd, data + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<size_t>(n);
    }
    return true;
}

bool write_file_errno(const std::string& path, const std::string& value, int& out_errno) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        out_errno = errno;
        return false;
    }
    bool ok = write_all(fd, value.data(), value.size());
    int write_err = ok ? 0 : errno;
    if (close(fd) != 0 && ok) {
        ok = false;
        write_err = errno;
    }
    out_errno = write_err;
    return ok;
}

bool write_file_log(const std::string& path, const std::string& value) {
    int err = 0;
    if (!write_file_errno(path, value, err)) {
        errno = err;
        perror(path.c_str());
        return false;
    }
    return true;
}

bool ensure_dir(const std::string& path, mode_t mode) {
    if (mkdir(path.c_str(), mode) != 0 && errno != EEXIST) {
        perror(path.c_str());
        return false;
    }
    if (chmod(path.c_str(), mode) != 0) {
        perror(path.c_str());
        return false;
    }
    return true;
}

bool parse_uint64_file(const std::string& path, uint64_t& out) {
    std::string content = read_file_string(path);
    if (content.empty()) {
        return false;
    }
    std::istringstream iss(content);
    std::string token;
    if (!(iss >> token) || token == "max") {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    unsigned long long val = std::strtoull(token.c_str(), &end, 10);
    if (errno != 0 || end == token.c_str() || *end != '\0') {
        return false;
    }
    out = static_cast<uint64_t>(val);
    return true;
}

bool parse_oom_kill(const std::string& events_content) {
    std::istringstream iss(events_content);
    std::string key;
    uint64_t value = 0;
    while (iss >> key >> value) {
        if (key == "oom_kill" && value > 0) {
            return true;
        }
    }
    return false;
}

std::string trim_and_normalize(const std::string& input) {
    std::string normalized;
    normalized.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\r' && i + 1 < input.size() && input[i + 1] == '\n') {
            normalized.push_back('\n');
            ++i;
        } else {
            normalized.push_back(input[i]);
        }
    }
    size_t start = 0;
    while (start < normalized.size() &&
           std::isspace(static_cast<unsigned char>(normalized[start]))) {
        ++start;
    }
    size_t end = normalized.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(normalized[end - 1]))) {
        --end;
    }
    return normalized.substr(start, end - start);
}

std::string ie_reason_for_exit(int code) {
    switch (code) {
        case 122:
            return "sandbox IE (122): failed chdir(/), rootfs mkdir, or MS_PRIVATE mount";
        case 123:
            return "sandbox IE (123): failed tmpfs or bind-mount setup";
        case 124:
            return "sandbox IE (124): failed stdio open, pivot_root, dup2, or setrlimit";
        case 125:
            return "sandbox IE (125): failed dropping privileges or PR_SET_NO_NEW_PRIVS";
        case 126:
            return "sandbox IE (126): failed installing libseccomp filter";
        case 127:
            return "sandbox IE (127): failed execve(/app/solution)";
        default:
            return "sandbox IE: unexpected exit code " + std::to_string(code);
    }
}

void evacuate_root_cgroup_procs() {
    if (mkdir(CGROUP_HOST_LEAF, 0755) != 0 && errno != EEXIST) {
        perror(CGROUP_HOST_LEAF);
        return;
    }
    std::string procs = read_file_string(std::string(CGROUP_ROOT) + "/cgroup.procs");
    std::istringstream iss(procs);
    std::string pid_str;
    std::string target = std::string(CGROUP_HOST_LEAF) + "/cgroup.procs";
    while (iss >> pid_str) {
        int err = 0;
        write_file_errno(target, pid_str, err);
    }
}

void remove_cgroup_dir_retry(const std::string& path) {
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (rmdir(path.c_str()) == 0 || errno == ENOENT) {
            return;
        }
        if (errno != EBUSY) {
            perror(path.c_str());
            return;
        }
        usleep(1000);
    }
}

void kill_cgroup_or_pid(const std::string& run_cgroup, pid_t child_pid) {
    if (g_has_cgroup_kill) {
        if (write_file_log(run_cgroup + "/cgroup.kill", "1")) {
            return;
        }
    }
    std::string procs_path = run_cgroup + "/cgroup.procs";
    std::string procs = read_file_string(procs_path);
    bool killed_child = false;
    if (!procs.empty()) {
        std::istringstream iss(procs);
        long long pid_val = 0;
        while (iss >> pid_val) {
            if (pid_val > 0) {
                pid_t p = static_cast<pid_t>(pid_val);
                if (p == child_pid) {
                    killed_child = true;
                }
                kill(p, SIGKILL);
            }
        }
    }
    if (!killed_child) {
        kill(child_pid, SIGKILL);
    }
}

int sandbox_child(void* raw_args) {
    auto* args = static_cast<ChildArgs*>(raw_args);
    close(args->sync_wr);

    pid_t host_child_pid = 0;
    if (!read_exact(args->sync_rd, reinterpret_cast<char*>(&host_child_pid), sizeof(host_child_pid)) ||
        host_child_pid <= 0) {
        perror("child sync barrier read");
        close(args->sync_rd);
        _exit(122);
    }
    close(args->sync_rd);

    // 1. Move to root directory.
    if (chdir("/") != 0) {
        perror("chdir /");
        _exit(122);
    }

    // 2. Prepare per-run rootfs directory layout.
    const std::string run_dir = std::string(RUN_ROOT) + "/" + std::to_string(host_child_pid);
    const std::string rootfs = run_dir + "/rootfs";
    const bool has_lib64 = (access("/lib64", F_OK) == 0);

    if (!ensure_dir(RUN_ROOT, 0755) || !ensure_dir(run_dir, 0755) || !ensure_dir(rootfs, 0755)) {
        _exit(122);
    }
    if (!ensure_dir(rootfs + "/old_root", 0755) ||
        !ensure_dir(rootfs + "/lib", 0755) ||
        (has_lib64 && !ensure_dir(rootfs + "/lib64", 0755)) ||
        !ensure_dir(rootfs + "/usr", 0755) ||
        !ensure_dir(rootfs + "/app", 0755) ||
        !ensure_dir(rootfs + "/tmp", 01777)) {
        _exit(122);
    }

    // 3. Make mount propagation private.
    if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
        perror("mount MS_PRIVATE");
        _exit(122);
    }

    // 4. Mount tmpfs at rootfs and populate subdirectories on the new mount.
    if (mount("tmpfs", rootfs.c_str(), "tmpfs", 0, "size=64m") != 0) {
        perror("mount tmpfs");
        _exit(123);
    }
    if (!ensure_dir(rootfs + "/old_root", 0755) ||
        !ensure_dir(rootfs + "/lib", 0755) ||
        (has_lib64 && !ensure_dir(rootfs + "/lib64", 0755)) ||
        !ensure_dir(rootfs + "/usr", 0755) ||
        !ensure_dir(rootfs + "/app", 0755) ||
        !ensure_dir(rootfs + "/tmp", 01777)) {
        _exit(123);
    }

    // 5. Bind-mount runtime library trees read-only (separate bind and remount calls).
    const char* ro_dirs[] = { "/lib", "/lib64", "/usr" };
    for (const char* src : ro_dirs) {
        if (access(src, F_OK) == 0) {
            std::string dst = rootfs + src;
            if (mount(src, dst.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) {
                perror(src);
                _exit(123);
            }
            if (mount(nullptr, dst.c_str(), nullptr, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_REC, nullptr) != 0) {
                perror(dst.c_str());
                _exit(123);
            }
        }
    }

    // 6. Bind-mount submission workdir into rootfs/app (read-write).
    const std::string app_dir = rootfs + "/app";
    if (mount(args->workdir, app_dir.c_str(), nullptr, MS_BIND | MS_REC, nullptr) != 0) {
        perror("mount bind workdir");
        _exit(123);
    }

    // 7. Open stdin/stdout/stderr files before pivot_root.
    const std::string workdir_str(args->workdir);
    const std::string in_path = workdir_str + "/input";
    const std::string out_path = workdir_str + "/output";
    const std::string err_path = workdir_str + "/stderr";

    int fd_in = open(in_path.c_str(), O_RDONLY);
    if (fd_in < 0) {
        perror(in_path.c_str());
        _exit(124);
    }
    int fd_out = open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_out < 0) {
        perror(out_path.c_str());
        close(fd_in);
        _exit(124);
    }
    int fd_err = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_err < 0) {
        perror(err_path.c_str());
        close(fd_in);
        close(fd_out);
        _exit(124);
    }

    // 8. Pivot root to the isolated rootfs.
    const std::string old_root = rootfs + "/old_root";
    if (syscall(SYS_pivot_root, rootfs.c_str(), old_root.c_str()) != 0) {
        perror("pivot_root");
        close(fd_in);
        close(fd_out);
        close(fd_err);
        _exit(124);
    }

    // 9. Enter /app and detach host root.
    if (chdir("/app") != 0) {
        perror("chdir /app");
        _exit(124);
    }
    if (umount2("/old_root", MNT_DETACH) != 0) {
        perror("umount2 /old_root");
        _exit(124);
    }

    // 10. Redirect standard file descriptors.
    if (dup2(fd_in, STDIN_FILENO) < 0 ||
        dup2(fd_out, STDOUT_FILENO) < 0 ||
        dup2(fd_err, STDERR_FILENO) < 0) {
        perror("dup2");
        _exit(124);
    }
    if (fd_in > 2) close(fd_in);
    if (fd_out > 2) close(fd_out);
    if (fd_err > 2) close(fd_err);

    // 11. Apply CPU time and output file size limits.
    rlim_t cpu_soft = static_cast<rlim_t>(std::max(1.0, std::ceil(args->time_limit_ms / 1000.0)));
    struct rlimit cpu_lim { cpu_soft, cpu_soft + 1 };
    if (setrlimit(RLIMIT_CPU, &cpu_lim) != 0) {
        perror("setrlimit RLIMIT_CPU");
        _exit(124);
    }
    struct rlimit fsize_lim { MAX_OUTPUT_BYTES, MAX_OUTPUT_BYTES };
    if (setrlimit(RLIMIT_FSIZE, &fsize_lim) != 0) {
        perror("setrlimit RLIMIT_FSIZE");
        _exit(124);
    }

    // 12. Drop privileges to nobody:nogroup (65534:65534).
    if (setgroups(0, nullptr) != 0) {
        perror("setgroups");
        _exit(125);
    }
    if (setgid(SANDBOX_GID) != 0) {
        perror("setgid");
        _exit(125);
    }
    if (setuid(SANDBOX_UID) != 0) {
        perror("setuid");
        _exit(125);
    }

    // 13. Disallow gaining new privileges (required before seccomp_load).
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("prctl PR_SET_NO_NEW_PRIVS");
        _exit(125);
    }

    // 14. Install strict libseccomp allowlist.
    scmp_filter_ctx ctx = seccomp_init(SCMP_ACT_KILL_PROCESS);
    if (!ctx) {
        perror("seccomp_init");
        _exit(126);
    }

    const int allowed_syscalls[] = {
        SCMP_SYS(read),
        SCMP_SYS(write),
        SCMP_SYS(writev),
        SCMP_SYS(openat),
        SCMP_SYS(close),
        SCMP_SYS(fcntl),
        SCMP_SYS(fstat),
        SCMP_SYS(newfstatat),
        SCMP_SYS(lseek),
        SCMP_SYS(mmap),
        SCMP_SYS(mprotect),
        SCMP_SYS(munmap),
        SCMP_SYS(madvise),
        SCMP_SYS(brk),
        SCMP_SYS(rt_sigaction),
        SCMP_SYS(rt_sigprocmask),
        SCMP_SYS(rt_sigreturn),
        SCMP_SYS(pread64),
        SCMP_SYS(access),
#ifdef __NR_faccessat2
        SCMP_SYS(faccessat2),
#endif
        SCMP_SYS(execve),
        SCMP_SYS(arch_prctl),
        SCMP_SYS(set_tid_address),
        SCMP_SYS(set_robust_list),
        SCMP_SYS(rseq),
        SCMP_SYS(prlimit64),
        SCMP_SYS(getrandom),
        SCMP_SYS(clock_gettime),
        SCMP_SYS(futex),
        SCMP_SYS(getpid),
        SCMP_SYS(getuid),
        SCMP_SYS(exit),
        SCMP_SYS(exit_group),
    };

    for (int nr : allowed_syscalls) {
        int rc = seccomp_rule_add(ctx, SCMP_ACT_ALLOW, nr, 0);
        if (rc != 0) {
            errno = -rc;
            perror("seccomp_rule_add");
            seccomp_release(ctx);
            _exit(126);
        }
    }

    int load_rc = seccomp_load(ctx);
    if (load_rc != 0) {
        errno = -load_rc;
        perror("seccomp_load");
        seccomp_release(ctx);
        _exit(126);
    }
    seccomp_release(ctx);

    // 15. Execute compiled submission binary.
    char* const argv[] = { const_cast<char*>("/app/solution"), nullptr };
    char* const envp[] = { nullptr };
    execve("/app/solution", argv, envp);
    perror("execve /app/solution");
    _exit(127);
}

}  // namespace

const char* verdict_to_string(RunVerdict verdict) {
    switch (verdict) {
        case RunVerdict::AC: return "AC";
        case RunVerdict::WA: return "WA";
        case RunVerdict::TLE: return "TLE";
        case RunVerdict::MLE: return "MLE";
        case RunVerdict::RE: return "RE";
        case RunVerdict::CE: return "CE";
        case RunVerdict::IE: return "IE";
    }
    return "IE";
}

void init_cgroup_pool() {
    ensure_dir(RUN_ROOT, 0755);

    const std::string controllers = read_file_string(std::string(CGROUP_ROOT) + "/cgroup.controllers");
    if (!contains_token(controllers, "memory")) {
        g_has_memory_controller = false;
        std::cerr << "WARNING: cgroup feature unavailable: memory controller missing in "
                  << CGROUP_ROOT << "/cgroup.controllers" << std::endl;
    }

    const std::string root_subtree_path = std::string(CGROUP_ROOT) + "/cgroup.subtree_control";
    const std::string root_subtree = read_file_string(root_subtree_path);
    if (!contains_token(root_subtree, "memory")) {
        int err = 0;
        if (!write_file_errno(root_subtree_path, "+cpu +memory +pids", err)) {
            if (err == EBUSY) {
                evacuate_root_cgroup_procs();
                if (!write_file_errno(root_subtree_path, "+cpu +memory +pids", err)) {
                    errno = err;
                    perror(root_subtree_path.c_str());
                }
            } else {
                errno = err;
                perror(root_subtree_path.c_str());
            }
        }
    }

    if (mkdir(CGROUP_POOL, 0755) != 0 && errno != EEXIST) {
        perror(CGROUP_POOL);
        g_cgroup_pool_ready = false;
        g_has_memory_peak = false;
        g_has_memory_events = false;
        g_has_cgroup_kill = false;
        g_has_memory_current = false;
        g_has_memory_max = false;
        std::cerr << "WARNING: cgroup feature unavailable: could not create "
                  << CGROUP_POOL << "; continuing with degraded accounting" << std::endl;
        return;
    }

    const std::string pool_subtree_path = std::string(CGROUP_POOL) + "/cgroup.subtree_control";
    int pool_err = 0;
    if (!write_file_errno(pool_subtree_path, "+cpu +memory +pids", pool_err)) {
        errno = pool_err;
        perror(pool_subtree_path.c_str());
        const char* knobs[] = { "+cpu", "+memory", "+pids" };
        for (const char* knob : knobs) {
            int knob_err = 0;
            if (!write_file_errno(pool_subtree_path, knob, knob_err)) {
                errno = knob_err;
                perror(knob);
            }
        }
    }

    const std::string probe_dir = std::string(CGROUP_POOL) + "/probe";
    rmdir(probe_dir.c_str());
    if (mkdir(probe_dir.c_str(), 0755) != 0) {
        perror(probe_dir.c_str());
        g_cgroup_pool_ready = false;
        g_has_memory_peak = false;
        g_has_memory_events = false;
        g_has_cgroup_kill = false;
        g_has_memory_current = false;
        g_has_memory_max = false;
        std::cerr << "WARNING: cgroup feature unavailable: could not create probe cgroup; "
                  << "continuing with degraded accounting" << std::endl;
        return;
    }

    g_cgroup_pool_ready = true;
    g_has_memory_peak = (access((probe_dir + "/memory.peak").c_str(), F_OK) == 0);
    g_has_memory_events = (access((probe_dir + "/memory.events").c_str(), F_OK) == 0);
    g_has_cgroup_kill = (access((probe_dir + "/cgroup.kill").c_str(), F_OK) == 0);
    g_has_memory_current = (access((probe_dir + "/memory.current").c_str(), F_OK) == 0);
    g_has_memory_max = (access((probe_dir + "/memory.max").c_str(), F_OK) == 0);

    remove_cgroup_dir_retry(probe_dir);

    auto report = [](const char* name, bool present) {
        if (!present) {
            std::cerr << "WARNING: cgroup feature unavailable: " << name << std::endl;
        }
    };
    report("memory.peak", g_has_memory_peak);
    report("memory.events", g_has_memory_events);
    report("cgroup.kill", g_has_cgroup_kill);
    report("memory.current", g_has_memory_current);
    report("memory.max", g_has_memory_max);

    std::cout << "cgroup features: memory_controller=" << g_has_memory_controller
              << " memory.max=" << g_has_memory_max
              << " memory.current=" << g_has_memory_current
              << " memory.peak=" << g_has_memory_peak
              << " memory.events=" << g_has_memory_events
              << " cgroup.kill=" << g_has_cgroup_kill << std::endl;
}

RunResult run_in_sandbox(
    const std::string& workdir,
    int time_limit_ms,
    int memory_limit_kb,
    const std::string& expected_output,
    std::string* diagnostic) {
    int fds[2] = { -1, -1 };
    if (pipe2(fds, O_CLOEXEC) != 0) {
        perror("pipe2");
        if (diagnostic) *diagnostic = "pipe2 failed";
        return { RunVerdict::IE, 0, 0 };
    }

    void* stack = mmap(nullptr, CHILD_STACK_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED) {
        perror("mmap stack");
        close(fds[0]);
        close(fds[1]);
        if (diagnostic) *diagnostic = "mmap child stack failed";
        return { RunVerdict::IE, 0, 0 };
    }

    ChildArgs args {
        fds[0],
        fds[1],
        workdir.c_str(),
        time_limit_ms
    };

    const int clone_flags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET |
                            CLONE_NEWUTS | CLONE_NEWIPC | SIGCHLD;
    pid_t child_pid = clone(
        sandbox_child,
        static_cast<char*>(stack) + CHILD_STACK_SIZE,
        clone_flags,
        &args);

    close(fds[0]);

    if (child_pid < 0) {
        perror("clone");
        close(fds[1]);
        munmap(stack, CHILD_STACK_SIZE);
        if (diagnostic) *diagnostic = std::string("clone failed: ") + std::strerror(errno);
        return { RunVerdict::IE, 0, 0 };
    }

    const std::string run_cgroup = std::string(CGROUP_POOL) + "/run-" + std::to_string(child_pid);
    bool run_cgroup_created = false;
    if (g_cgroup_pool_ready) {
        if (mkdir(run_cgroup.c_str(), 0755) != 0 && errno != EEXIST) {
            perror(run_cgroup.c_str());
        } else {
            run_cgroup_created = true;
            if (g_has_memory_max) {
                const uint64_t mem_bytes = static_cast<uint64_t>(std::max(1, memory_limit_kb)) * 1024ULL;
                write_file_log(run_cgroup + "/memory.max", std::to_string(mem_bytes));
            }
            write_file_log(run_cgroup + "/memory.swap.max", "0");
            write_file_log(run_cgroup + "/pids.max", "16");
            write_file_log(run_cgroup + "/cpu.max", "100000 100000");
            write_file_log(run_cgroup + "/cgroup.procs", std::to_string(child_pid));
        }
    }

    // Release child sync barrier with the host PID so rootfs paths are unique per run.
    if (!write_all(fds[1], reinterpret_cast<const char*>(&child_pid), sizeof(child_pid))) {
        perror("parent sync barrier write");
    }
    close(fds[1]);

    const auto start = std::chrono::steady_clock::now();
    int status = 0;
    bool reaped = false;
    bool timed_out = false;
    uint64_t max_rss_bytes = 0;

    while (true) {
        pid_t r = waitpid(child_pid, &status, WNOHANG);
        if (r == child_pid) {
            reaped = true;
            break;
        }
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("waitpid");
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();

        if (elapsed_ms > time_limit_ms) {
            timed_out = true;
            kill_cgroup_or_pid(run_cgroup, child_pid);

            const auto reap_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (std::chrono::steady_clock::now() < reap_deadline) {
                pid_t rr = waitpid(child_pid, &status, WNOHANG);
                if (rr == child_pid) {
                    reaped = true;
                    break;
                }
                if (rr < 0 && errno != EINTR) {
                    break;
                }
                usleep(2000);
            }
            if (!reaped) {
                kill(child_pid, SIGKILL);
                pid_t rr = waitpid(child_pid, &status, WNOHANG);
                if (rr == child_pid) {
                    reaped = true;
                }
            }
            break;
        }

        if (g_has_memory_current && run_cgroup_created) {
            uint64_t current_bytes = 0;
            if (parse_uint64_file(run_cgroup + "/memory.current", current_bytes)) {
                max_rss_bytes = std::max(max_rss_bytes, current_bytes);
            }
        }

        usleep(2000);
    }

    const auto finish = std::chrono::steady_clock::now();
    const int time_ms = static_cast<int>(
        std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(finish - start).count()));

    bool oom_killed = false;
    if (g_has_memory_events && run_cgroup_created) {
        const std::string events = read_file_string(run_cgroup + "/memory.events");
        oom_killed = parse_oom_kill(events);
    }

    int memory_kb = 0;
    if (g_has_memory_peak && run_cgroup_created) {
        uint64_t peak_bytes = 0;
        if (parse_uint64_file(run_cgroup + "/memory.peak", peak_bytes)) {
            memory_kb = static_cast<int>(peak_bytes / 1024ULL);
        }
    } else if (g_has_memory_current && run_cgroup_created) {
        memory_kb = static_cast<int>(max_rss_bytes / 1024ULL);
    }

    munmap(stack, CHILD_STACK_SIZE);

    if (run_cgroup_created) {
        remove_cgroup_dir_retry(run_cgroup);
    }

    if (reaped) {
        std::error_code ec;
        std::filesystem::remove_all(std::string(RUN_ROOT) + "/" + std::to_string(child_pid), ec);
    }

    RunVerdict verdict = RunVerdict::IE;
    if (!reaped) {
        verdict = timed_out ? RunVerdict::TLE : RunVerdict::IE;
        if (diagnostic && verdict == RunVerdict::IE) {
            *diagnostic = "failed to reap sandbox child process";
        }
    } else if (oom_killed) {
        verdict = RunVerdict::MLE;
    } else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU) {
        verdict = RunVerdict::TLE;
    } else if (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && !timed_out) {
        verdict = g_has_memory_controller ? RunVerdict::MLE : RunVerdict::RE;
    } else if (timed_out) {
        verdict = RunVerdict::TLE;
    } else if (WIFSIGNALED(status)) {
        const int sig = WTERMSIG(status);
        verdict = RunVerdict::RE;
        if (diagnostic && sig == SIGSYS) {
            *diagnostic = "seccomp violation (SIGSYS)";
        }
    } else if (WIFEXITED(status)) {
        const int code = WEXITSTATUS(status);
        if (code >= 122 && code <= 127) {
            verdict = RunVerdict::IE;
            if (diagnostic) {
                *diagnostic = ie_reason_for_exit(code);
            }
        } else if (code == 0) {
            const std::string actual = trim_and_normalize(read_file_string(workdir + "/output"));
            const std::string expected = trim_and_normalize(expected_output);
            verdict = (actual == expected) ? RunVerdict::AC : RunVerdict::WA;
        } else {
            verdict = RunVerdict::RE;
        }
    } else {
        verdict = RunVerdict::RE;
    }

    return { verdict, time_ms, memory_kb };
}
