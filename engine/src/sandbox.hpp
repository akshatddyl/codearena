#pragma once

#include <string>

enum class RunVerdict { AC, WA, TLE, MLE, RE, CE, IE };

struct RunResult {
    RunVerdict verdict;
    int time_ms;
    int memory_kb;
};

void init_cgroup_pool();

RunResult run_in_sandbox(
    const std::string& workdir,
    int time_limit_ms,
    int memory_limit_kb,
    const std::string& expected_output,
    std::string* diagnostic = nullptr);

const char* verdict_to_string(RunVerdict verdict);
