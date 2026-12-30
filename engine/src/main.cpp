#include "sandbox.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <pqxx/pqxx>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Ubuntu's libpqxx-7.10.so exports these 15 pqxx::type_name<T> instantiations
// as GLOBAL symbols without _ZGVN guard variables, whereas GCC 15 emits them
// as STB_GNU_UNIQUE with local guard variables. Without extern template here,
// main.cpp re-constructs the shared std::string objects (leaking the first
// allocation) and registers a second __cxa_atexit destructor, triggering
// "free(): double free detected in tcache 2" during __cxa_finalize on any exit.
#if defined(PQXX_VERSION_MAJOR) && PQXX_VERSION_MAJOR == 7 && PQXX_VERSION_MINOR == 10
namespace pqxx {
extern template std::string const type_name<bool>;
extern template std::string const type_name<short>;
extern template std::string const type_name<unsigned short>;
extern template std::string const type_name<int>;
extern template std::string const type_name<unsigned int>;
extern template std::string const type_name<long>;
extern template std::string const type_name<unsigned long>;
extern template std::string const type_name<long long>;
extern template std::string const type_name<unsigned long long>;
extern template std::string const type_name<float>;
extern template std::string const type_name<double>;
extern template std::string const type_name<long double>;
extern template std::string const type_name<std::string>;
extern template std::string const type_name<std::string_view>;
extern template std::string const type_name<std::shared_ptr<std::string>>;
}  // namespace pqxx
#endif

namespace {

std::atomic<bool> g_stop{false};
static_assert(std::atomic<bool>::is_always_lock_free, "g_stop must be lock-free");

extern "C" void handle_signal(int) {
    g_stop.store(true, std::memory_order_relaxed);
}

std::string get_conninfo() {
    const char* env_url = std::getenv("DATABASE_URL");
    if (env_url && env_url[0] != '\0') {
        return std::string(env_url);
    }
    return {};
}

std::string read_file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool write_file_text(const std::string& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    return out.good();
}

bool truncate_file(const std::string& path) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return out.good();
}

struct TestCase {
    std::string input_data;
    std::string expected_output;
};

void mark_internal_error(pqxx::connection& conn, long long submission_id, const std::string& message) {
    try {
        pqxx::work tx(conn);
        tx.exec(
            "UPDATE submissions SET status = 'IE', execution_time_ms = 0, memory_used_kb = 0, "
            "compiler_output = " + tx.quote(message) +
            " WHERE id = " + tx.quote(submission_id));
        tx.commit();
    } catch (const std::exception& e) {
        std::cerr << "failed to record IE for submission " << submission_id << ": " << e.what() << std::endl;
    }
}

void cleanup_workdir(const std::string& workdir) {
    std::error_code ec;
    std::filesystem::remove_all(workdir, ec);
}

void worker_loop(int worker_id, const std::string& conninfo) {
    std::unique_ptr<pqxx::connection> conn;

    while (!g_stop.load(std::memory_order_relaxed)) {
        long long claimed_id = -1;
        std::string workdir;

        try {
            if (!conn || !conn->is_open()) {
                conn = std::make_unique<pqxx::connection>(conninfo);
            }

            // (1) - (3) Claim one pending submission using SKIP LOCKED.
            long long problem_id = -1;
            std::string language;
            std::string source_code;
            {
                pqxx::work tx(*conn);
                pqxx::result claimed = tx.exec(
                    "WITH cte AS ("
                    "  SELECT id FROM submissions WHERE status = 'PENDING' "
                    "  ORDER BY created_at ASC LIMIT 1 FOR UPDATE SKIP LOCKED"
                    ") "
                    "UPDATE submissions SET status = 'RUNNING' "
                    "WHERE id IN (SELECT id FROM cte) "
                    "RETURNING id, problem_id, language, source_code");
                tx.commit();

                if (claimed.empty()) {
                    usleep(200000);
                    continue;
                }

                claimed_id = claimed[0]["id"].as<long long>();
                problem_id = claimed[0]["problem_id"].as<long long>();
                language = claimed[0]["language"].as<std::string>();
                source_code = claimed[0]["source_code"].as<std::string>();
            }

            // (4) Fetch problem limits and test cases.
            int time_limit_ms = 1000;
            int memory_limit_kb = 65536;
            std::vector<TestCase> test_cases;
            {
                pqxx::work tx(*conn);
                pqxx::result prob = tx.exec(
                    "SELECT time_limit_ms, memory_limit_kb FROM problems WHERE id = " +
                    tx.quote(problem_id));
                if (prob.empty()) {
                    tx.exec(
                        "UPDATE submissions SET status = 'IE', execution_time_ms = 0, memory_used_kb = 0, "
                        "compiler_output = " + tx.quote("problem not found") +
                        " WHERE id = " + tx.quote(claimed_id));
                    tx.commit();
                    continue;
                }
                time_limit_ms = prob[0]["time_limit_ms"].as<int>();
                memory_limit_kb = prob[0]["memory_limit_kb"].as<int>();

                pqxx::result tc_rows = tx.exec(
                    "SELECT input_data, expected_output FROM test_cases "
                    "WHERE problem_id = " + tx.quote(problem_id) +
                    " ORDER BY id ASC");
                tx.commit();

                if (tc_rows.empty()) {
                    mark_internal_error(*conn, claimed_id, "no test cases for problem");
                    continue;
                }

                test_cases.reserve(tc_rows.size());
                for (const auto& row : tc_rows) {
                    test_cases.push_back({
                        row["input_data"].as<std::string>(),
                        row["expected_output"].as<std::string>()
                    });
                }
            }

            if (language != "cpp") {
                pqxx::work tx(*conn);
                tx.exec(
                    "UPDATE submissions SET status = 'CE', execution_time_ms = 0, memory_used_kb = 0, "
                    "compiler_output = " + tx.quote("unsupported language: " + language) +
                    " WHERE id = " + tx.quote(claimed_id));
                tx.commit();
                continue;
            }

            // (5) Prepare submission workdir and write source file.
            workdir = "/run/oj/sub-" + std::to_string(claimed_id) + "-" + std::to_string(getpid());
            cleanup_workdir(workdir);
            mkdir("/run/oj", 0755);
            chmod("/run/oj", 0755);
            if (mkdir(workdir.c_str(), 0755) != 0) {
                perror(workdir.c_str());
                mark_internal_error(*conn, claimed_id, "failed to create submission workdir");
                continue;
            }
            chmod(workdir.c_str(), 0755);

            const std::string src_path = workdir + "/solution.cpp";
            const std::string bin_path = workdir + "/solution";
            const std::string log_path = workdir + "/compile.log";

            if (!write_file_text(src_path, source_code)) {
                mark_internal_error(*conn, claimed_id, "failed to write solution.cpp");
                cleanup_workdir(workdir);
                continue;
            }
            chmod(src_path.c_str(), 0644);

            // (6) Compile outside the sandbox with a hard timeout.
            const std::string cmd =
                "timeout -s KILL 10s g++ -O2 -std=c++20 -o " + bin_path + " " +
                src_path + " 2> " + log_path;
            int compile_rc = std::system(cmd.c_str());
            if (compile_rc != 0) {
                std::string compile_log = read_file_text(log_path);
                if (compile_log.empty() &&
                    ((WIFEXITED(compile_rc) && WEXITSTATUS(compile_rc) == 137) || WIFSIGNALED(compile_rc))) {
                    compile_log = "compilation timed out (10s limit)";
                }
                pqxx::work tx(*conn);
                tx.exec(
                    "UPDATE submissions SET status = 'CE', execution_time_ms = 0, memory_used_kb = 0, "
                    "compiler_output = " + tx.quote(compile_log) +
                    " WHERE id = " + tx.quote(claimed_id));
                tx.commit();
                std::cout << "[worker " << worker_id << "] submission " << claimed_id << " -> CE" << std::endl;
                cleanup_workdir(workdir);
                continue;
            }

            // Ensure sandbox user (uid 65534) can read/execute /app and /app/solution.
            chmod(workdir.c_str(), 0755);
            chmod(bin_path.c_str(), 0755);

            // (7) Execute against each test case in order.
            RunVerdict final_verdict = RunVerdict::AC;
            int max_time_ms = 0;
            int max_memory_kb = 0;
            std::string ie_diagnostic;

            const std::string input_path = workdir + "/input";
            const std::string output_path = workdir + "/output";
            const std::string stderr_path = workdir + "/stderr";

            for (const auto& tc : test_cases) {
                if (!write_file_text(input_path, tc.input_data) ||
                    !truncate_file(output_path) ||
                    !truncate_file(stderr_path)) {
                    final_verdict = RunVerdict::IE;
                    ie_diagnostic = "failed to prepare test case I/O files";
                    break;
                }

                std::string diag;
                RunResult res = run_in_sandbox(workdir, time_limit_ms, memory_limit_kb, tc.expected_output, &diag);
                max_time_ms = std::max(max_time_ms, res.time_ms);
                max_memory_kb = std::max(max_memory_kb, res.memory_kb);

                if (res.verdict != RunVerdict::AC) {
                    final_verdict = res.verdict;
                    ie_diagnostic = diag;
                    break;
                }
            }

            // (8) Persist final verdict and metrics.
            const std::string verdict_str = verdict_to_string(final_verdict);
            {
                pqxx::work tx(*conn);
                if (final_verdict == RunVerdict::IE) {
                    std::string stderr_text = read_file_text(stderr_path);
                    std::string combined = ie_diagnostic;
                    if (!stderr_text.empty()) {
                        if (!combined.empty()) combined += "\n";
                        combined += stderr_text;
                    }
                    tx.exec(
                        "UPDATE submissions SET status = " + tx.quote(verdict_str) +
                        ", execution_time_ms = " + tx.quote(max_time_ms) +
                        ", memory_used_kb = " + tx.quote(max_memory_kb) +
                        ", compiler_output = " + tx.quote(combined) +
                        " WHERE id = " + tx.quote(claimed_id));
                } else {
                    std::string compiler_out_sql = ie_diagnostic.empty() ? "NULL" : tx.quote(ie_diagnostic);
                    tx.exec(
                        "UPDATE submissions SET status = " + tx.quote(verdict_str) +
                        ", execution_time_ms = " + tx.quote(max_time_ms) +
                        ", memory_used_kb = " + tx.quote(max_memory_kb) +
                        ", compiler_output = " + compiler_out_sql +
                        " WHERE id = " + tx.quote(claimed_id));
                }
                tx.commit();
            }

            std::cout << "[worker " << worker_id << "] submission " << claimed_id
                      << " -> " << verdict_str
                      << " (" << max_time_ms << " ms, " << max_memory_kb << " KB)" << std::endl;

            // (9) Remove submission workdir.
            cleanup_workdir(workdir);
        } catch (const pqxx::broken_connection& e) {
            std::cerr << "[worker " << worker_id << "] database connection lost: " << e.what() << std::endl;
            conn.reset();
            if (!workdir.empty()) cleanup_workdir(workdir);
            usleep(500000);
        } catch (const std::exception& e) {
            std::cerr << "[worker " << worker_id << "] error: " << e.what() << std::endl;
            if (claimed_id > 0 && conn && conn->is_open()) {
                mark_internal_error(*conn, claimed_id, e.what());
            }
            if (!workdir.empty()) cleanup_workdir(workdir);
            usleep(200000);
        }
    }
}

}  // namespace

int main() {
    struct sigaction sa{};
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    const std::string conninfo = get_conninfo();

    init_cgroup_pool();

    mkdir("/run/oj", 0755);
    chmod("/run/oj", 0755);

    try {
        pqxx::connection conn(conninfo);
        pqxx::work tx(conn);
        pqxx::result recovered = tx.exec("UPDATE submissions SET status = 'PENDING' WHERE status = 'RUNNING'");
        tx.commit();
        std::cout << "recovered " << recovered.affected_rows() << " stale RUNNING submission(s)" << std::endl;
    } catch (const std::exception& e) {
        std::cerr << "fatal: failed startup database recovery: " << e.what() << std::endl;
        return 1;
    }

    const unsigned int hw_threads = std::thread::hardware_concurrency();
    const int num_workers = std::max(1, std::min<int>(static_cast<int>(hw_threads / 2), 12));

    std::vector<std::jthread> workers;
    workers.reserve(static_cast<size_t>(num_workers));
    for (int i = 0; i < num_workers; ++i) {
        workers.emplace_back(worker_loop, i, conninfo);
    }

    std::cout << "worker pool started with " << num_workers << " workers" << std::endl;

    while (!g_stop.load(std::memory_order_relaxed)) {
        usleep(200000);
    }

    std::cout << "shutting down worker pool..." << std::endl;
    return 0;
}
