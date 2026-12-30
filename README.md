<div align="center">
  <img src="assets/logo.png" alt="Online Judge logo" width="400" />
</div>

# Online Judge

A runnable C++20 Online Judge using Linux primitives (`cgroup v2`, namespaces,
`pivot_root`, seccomp-BPF), PostgreSQL, and a TypeScript/Express web client.
Compiles and executes untrusted C++ submissions in isolated sandboxes with
per-run memory, CPU, and PIDs limits — the same core mechanism used by
Codeforces, LeetCode, etc.

---

## Prerequisites

- **Ubuntu 22.04+** (tested on 24.04 and 26.04), **x86_64**
- **Kernel ≥ 6.1** with cgroup v2 (`memory`, `cpu`, `pids` controllers enabled)
- **`g++ ≥ 13`** (C++20), **`cmake ≥ 3.20`**
- **`libseccomp-dev`**, **`libpqxx-dev`**, **`libpq-dev`**
- **PostgreSQL 15+**
- **Node.js 20+** (tested on 22)
- **Root access** — required *only* by the worker (`clone`, `mount`,
  `pivot_root`, cgroup v2); the web server runs as your normal user

---

## Architecture

```mermaid
flowchart TB
    subgraph Client["🌐 Browser (client)"]
        UI["index.html + app.js<br/>prefilled C++ template"]
    end

    subgraph WebNode["🟢 Web server — Node.js (uid 1000)"]
        API["Express server.js<br/>GET /api/problems<br/>POST /api/submissions<br/>GET /api/submissions/:id"]
    end

    subgraph DBNode["🐘 PostgreSQL 18"]
        Tables[("problems<br/>test_cases<br/>submissions<br/>(verdict_status enum)")]
    end

    subgraph WorkerNode["⚙️ oj_engine — C++20 worker pool (root, 10 × jthread)"]
        Claim["claim job<br/>FOR UPDATE SKIP LOCKED"]
        Comp["g++ -O2 -std=c++20<br/>timeout 10s (host, outside sandbox)"]
        Run["run_in_sandbox()<br/>one sandbox per test case"]
    end

    subgraph SB["🔒 Sandbox (per submission)"]
        CG["cgroup2<br/>memory.max 32MB · swap 0<br/>pids.max 16 · cpu 1 core"]
        NS["namespaces<br/>PID · MNT · NET · UTS · IPC"]
        FS["tmpfs root + pivot_root<br/>RO bind /lib /lib64 /usr<br/>rw bind /app"]
        SC["seccomp-BPF<br/>allowlist · KILL_PROCESS default"]
    end

    UI -->|"GET /api/problems"| API
    UI -->|"POST /api/submissions"| API
    API -->|"SELECT problems / test_cases"| Tables
    API -->|"INSERT status=PENDING"| Tables
    Claim -->|"claim → RUNNING<br/>then UPDATE verdict"| Tables
    Claim --> Comp
    Comp --> Run
    Run --> CG
    Run --> NS
    Run --> FS
    Run --> SC
    UI -.->|"poll every 300ms<br/>GET /api/submissions/:id"| API
```
---

## Sandbox Internals

Every test case runs in an isolated environment created by
`engine/src/sandbox.cpp`:

1. A fresh **cgroup v2** slice is created under
   `/sys/fs/cgroup/oj_sandbox_pool/run-<pid>` with
   `memory.max = memory_limit_kb`, `memory.swap.max = 0`,
   `pids.max = 16`, and `cpu.max = 100000 100000` (one full core).
2. The child is spawned with
   `clone(CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWUTS | CLONE_NEWIPC | SIGCHLD)`.
   A `pipe2(O_CLOEXEC)` barrier ensures the parent moves the child into its
   cgroup **before** the child calls `execve`.
3. Inside the new mount namespace: `/` is set `MS_REC | MS_PRIVATE`, a tmpfs is
   mounted as a fresh rootfs, `/lib /lib64 /usr` are bound in **read-only**
   (two-step: `MS_BIND` then `MS_REMOUNT | MS_BIND | MS_RDONLY | MS_REC` — a
   single combined call returns `EINVAL`), and the submission directory is bound
   into `/app`. Then `pivot_root(rootfs, old_root)` followed by
   `umount2("/old_root", MNT_DETACH)` and `chdir("/app")`.
4. Privileges are dropped via `setgroups(0, NULL)`, `setgid(65534)`, and
   `setuid(65534)`. Then `prctl(PR_SET_NO_NEW_PRIVS, 1)` is set — required
   before `seccomp_load()` succeeds without `CAP_SYS_ADMIN`.
5. A **seccomp-BPF** allowlist is installed with `SCMP_ACT_KILL_PROCESS` as the
   default action. The allowlist covers `read/write/openat/close/mmap/mprotect/
   munmap/brk/execve/exit_group/...` — nothing else. The child cannot `fork`,
   `exec` a second binary, or touch the network.
6. `RLIMIT_CPU` and `RLIMIT_FSIZE` (16 MB) cap CPU time and file writes.

Verdicts are resolved by reading `memory.events` (OOM), `memory.peak` (peak
RSS), and the child's exit status. Sandbox setup failures exit with codes
122–127 and are mapped to `IE`.

**Graceful degradation.** At startup the worker probes each cgroup knob with
`access()`. If `memory.peak`, `memory.events`, or `cgroup.kill` are missing on a
given kernel, the worker logs `cgroup feature unavailable` and falls back:
memory accounting reports `0` and OOM is inferred from `SIGKILL` exit status.
The worker never aborts on a missing knob.

---

## Verdicts

| Verdict | Meaning | How it's produced |
|---------|---------|-------------------|
| `AC`  | Accepted | stdout matches expected (whitespace-trimmed) |
| `WA`  | Wrong answer | stdout mismatch |
| `TLE` | Time limit exceeded | `SIGXCPU` from `RLIMIT_CPU` or `cgroup.kill` on wall-clock timeout |
| `MLE` | Memory limit exceeded | `memory.events` reports `oom_kill > 0` |
| `RE`  | Runtime error | non-zero exit, `SIGSYS` (seccomp), `SIGSEGV`, `SIGILL` |
| `CE`  | Compile error | `g++` stderr captured in `compiler_output` |
| `IE`  | Internal error | sandbox setup failure (exit codes 122–127) |

### Try it yourself

Submit each of these through the web UI to see the corresponding verdict:

```cpp
// AC — prefilled A+B template
#include <iostream>
int main(){ long long a,b; std::cin>>a>>b; std::cout<<a+b<<"\n"; }
```

```cpp
// WA — prints a+b+1
#include <iostream>
int main(){ long long a,b; std::cin>>a>>b; std::cout<<a+b+1<<"\n"; }
```

```cpp
// TLE — infinite loop
int main(){ while(1){} }
```

```cpp
// RE — illegal instruction
int main(){ __builtin_trap(); }
```

```cpp
// CE — undeclared symbol
int main(){ this_function_does_not_exist(); }
```

```cpp
// MLE — must TOUCH every page, not just allocate
// A bare `new int[N]` under -O2 is dead-store-eliminated and gives WA, not MLE.
#include <iostream>
int main(){
    int* p = new int[100000000];
    for (int i = 0; i < 100000000; i++) p[i] = 1;
    std::cout << p[0];
}
```
---

## API

| Method | Path                    | Body / Query                            | Response |
|--------|-------------------------|-----------------------------------------|----------|
| `GET`  | `/api/problems`         | —                                       | `[{id, title, time_limit_ms, memory_limit_kb}]` |
| `POST` | `/api/submissions`      | `{problem_id, source_code, language?}`  | `201 {id}` |
| `GET`  | `/api/submissions/:id`  | —                                       | `{id, problem_id, language, status, execution_time_ms, memory_used_kb, compiler_output, created_at}` |

Server listens on `PORT` (default `3000`). Database connection is read from
`DATABASE_URL`.

---

## Project Structure

```
online-judge/
├── database/
│   └── schema.sql              # enum, tables, partial index, seed data
├── engine/
│   ├── CMakeLists.txt
│   └── src/
│       ├── sandbox.hpp         # RunVerdict, RunResult, sandbox API
│       ├── sandbox.cpp         # clone / pivot_root / seccomp / cgroup2
│       └── main.cpp            # worker pool, compilation, DB claims
├── web/
│   ├── package.json
│   ├── tsconfig.json
│   ├── server.ts               # Express REST API
│   └── public/
│       ├── index.html          # UI + prefilled C++ template
│       └── app.ts              # submit + 300ms polling loop
├── assets/
│   ├── logo.png                # to give oj a personality
├── README.md
```

---

## Setup

### 1. Install Dependencies

`g++`, `cmake`, Node.js (via `nvm`), and PostgreSQL 18 are usually already
installed. Install the missing development packages:

```bash
sudo apt update
sudo apt install -y pkg-config libseccomp-dev libpqxx-dev libpq-dev \
                    postgresql postgresql-client
```

### 2. Start PostgreSQL and Apply Schema

```bash
# Idempotent — safe to re-run
sudo systemctl enable --now postgresql
sudo -u postgres createuser --superuser oj 2>/dev/null || true
sudo -u postgres createdb -O oj oj 2>/dev/null || true
sudo -u postgres psql -c "ALTER USER oj WITH PASSWORD 'oj';"

# Apply schema (seeds one problem + two test cases)
psql -h 127.0.0.1 -U oj -d oj -f database/schema.sql
```

Export the connection string — every command below assumes it's set:

```bash
export DATABASE_URL='postgresql://oj:oj@127.0.0.1:5432/oj'
```

### 3. Build the C++20 Sandbox Worker Engine

```bash
cmake -S engine -B engine/build
cmake --build engine/build -j
```

### 4. Run the Worker (as root)

The worker needs `CAP_SYS_ADMIN` for `clone`, `mount`, `pivot_root`, and cgroup
v2 management. `sudo -E` **does not work on stock Ubuntu** (its `env_reset`
policy ignores `-E`), so pass `DATABASE_URL` explicitly as a sudo argument:

```bash
sudo DATABASE_URL='postgresql://oj:oj@127.0.0.1:5432/oj' ./engine/build/oj_engine
```

Expected startup output:

```
cgroup features: memory_controller=1 memory.max=1 memory.current=1 memory.peak=1 memory.events=1 cgroup.kill=1
recovered 0 stale RUNNING submission(s)
worker pool started with 10 workers
```

Leave this terminal running.

### 5. Run the Web Server (as your normal user)

Node is installed via `nvm` — **never** run `npm` with `sudo`. Open a second
terminal:

```bash
cd web
export DATABASE_URL='postgresql://oj:oj@127.0.0.1:5432/oj'
npm install
npm start
```

Then open **http://localhost:3000** in your browser.

---

## Verification

Quick smoke test once both processes are running:

```bash
# Should return the seeded A+B problem as a JSON array
curl -s http://localhost:3000/api/problems

# Submit the prefilled A+B template
curl -s -X POST http://localhost:3000/api/submissions \
  -H 'Content-Type: application/json' \
  -d '{"problem_id":1,"language":"cpp","source_code":"#include <iostream>\nint main(){ long long a,b; std::cin>>a>>b; std::cout<<a+b<<\"\\n\"; }"}'

# Poll — expect {"status":"AC", "execution_time_ms":~4, "memory_used_kb":~768}
curl -s http://localhost:3000/api/submissions/1
```

The worker terminal will log:

```
[worker N] submission 1 -> AC (4 ms, 768 KB)
```

Shutdown: `Ctrl+C` on the worker prints `shutting down worker pool...` and
exits with status 0.

---

## Notes

- The worker (`oj_engine`) must be running for submissions to leave `PENDING`.
- All other processes (PostgreSQL, web server) do not need root.
- PostgreSQL is enabled via `systemctl enable --now postgresql`, so it survives
  reboots — the worker and web server do not; start them manually after reboot.
- The web server also needs `DATABASE_URL` exported, otherwise `/api/problems`
  will return an empty response.

---

## Known Issues

### GCC 15 + libpqxx 7.10 double-free on process exit

On Ubuntu 26.04 with GCC 15.2 and libpqxx 7.10, `libpqxx-7.10.so` exports
`pqxx::type_name<T>` instantiations as `GLOBAL DEFAULT` symbols, while GCC 15
instantiates the same templates in your binary as `STB_GNU_UNIQUE` with
separate local `_ZGVN` guard variables. At load time both libraries construct
their own copies, and at exit both destructors free the same heap buffers:

```
free(): double free detected in tcache 2
Aborted (core dumped)
```

The fix is in `engine/src/main.cpp` — an `extern template` block (lines 21–45,
guarded by `PQXX_VERSION_MAJOR == 7 && PQXX_VERSION_MINOR == 10`) that tells
the compiler to rely on `libpqxx-7.10.so`'s definitions and not re-instantiate.
This makes `libpqxx-7.10.so` the sole owner of construction and destruction of
those `type_name<T>` objects.

Minimal reproduction (crashes even without the Online Judge):

```cpp
#include <pqxx/pqxx>
int main() { return 0; }
```

Compile with `g++ -std=c++20 repro.cpp -lpqxx -lpq` and run — you'll see the
double-free on exit unless the `extern template` declarations are present.

When upgrading libpqxx (e.g. to 7.10.1 or 7.11), review the version guard in
`main.cpp` — it may need widening to `>= 10` or removal once the upstream
library stops exporting conflicting `type_name` symbols.

---