// test_case_driver.h -- main() of a multi-case test executable. Several former
// test executables that share one setup (one GPU device, one loaded library)
// run as cases of a single process, so that setup happens once per run.
//
// Command line:
//   <binary> [--case <name> [<argument>...]]...
// The arguments after `--case <name>`, up to the next `--case`, are that
// case's argv (exactly what the former executable of that name took). With no
// `--case`, every case runs once with no arguments.
//
// Output: one "[<binary>] setup: <text>" line first, then per case its own
// output followed by "[<name> SUMMARY] executed=<0|1> skipped=<0|1>
// failed=<0|1> rc=<case exit code>", and last
// "[<binary> SUMMARY] executed=<n> skipped=<m> failed=<k>".
// A case exit code of 0 passes, 2 or 77 is a declared skip, anything else fails.
// Binary exit code: 1 if any case failed, else 2 if no case executed, else 0.
#pragma once

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "test_report.h"

struct TestCase {
    const char* name;
    int (*run)(int argc, char** argv);
};

inline int runTestCases(const char* binary, const char* setup, const TestCase* cases,
                        size_t case_count, int argc, char** argv) {
    struct Invocation {
        const TestCase* test_case;
        std::vector<std::string> arguments;
    };
    std::vector<Invocation> invocations;
    if (argc <= 1) {
        for (size_t index = 0; index < case_count; ++index) {
            invocations.push_back({&cases[index], {}});
        }
    }
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--case") == 0) {
            if (index + 1 >= argc) {
                std::printf("[%s] usage error: --case needs a case name\n", binary);
                return 1;
            }
            const char* name = argv[++index];
            const TestCase* found = nullptr;
            for (size_t case_index = 0; case_index < case_count; ++case_index) {
                if (std::strcmp(cases[case_index].name, name) == 0) found = &cases[case_index];
            }
            if (found == nullptr) {
                std::printf("[%s] usage error: unknown case %s\n", binary, name);
                return 1;
            }
            invocations.push_back({found, {}});
        } else if (invocations.empty()) {
            std::printf("[%s] usage error: argument %s before the first --case\n", binary,
                        argv[index]);
            return 1;
        } else {
            invocations.back().arguments.emplace_back(argv[index]);
        }
    }

    std::printf("[%s] setup: %s\n", binary, setup);
    std::fflush(stdout);
    int executed = 0;
    int skipped = 0;
    int failed = 0;
    for (Invocation& invocation : invocations) {
        // Each former executable counted from zero in a fresh process.
        test_report::failures = 0;
        test_report::executed = 0;
        test_report::skipped = 0;
        test_report::skipped_case_names.clear();
        test_report::lastMark = std::chrono::steady_clock::now();  // the previous case's work is not this case's first check

        std::vector<std::string> storage;
        storage.emplace_back(invocation.test_case->name);
        storage.insert(storage.end(), invocation.arguments.begin(), invocation.arguments.end());
        std::vector<char*> case_argv;
        for (std::string& argument : storage) case_argv.push_back(argument.data());
        case_argv.push_back(nullptr);

        const int rc = invocation.test_case->run(static_cast<int>(storage.size()), case_argv.data());
        std::fflush(stderr);
        // A case that never calls CHECK has no finer unit: the whole case is its one check.
        if (test_report::executed + test_report::skipped == 0) {
            test_report::reportDuration(invocation.test_case->name, "whole-case");
        }
        const bool skip = rc == 2 || rc == 77;
        const bool fail = !skip && rc != 0;
        if (skip) {
            ++skipped;
        } else {
            ++executed;
        }
        if (fail) ++failed;
        std::printf("[%s SUMMARY] executed=%d skipped=%d failed=%d rc=%d\n",
                    invocation.test_case->name, skip ? 0 : 1, skip ? 1 : 0, fail ? 1 : 0, rc);
        std::fflush(stdout);
    }
    std::printf("[%s SUMMARY] executed=%d skipped=%d failed=%d\n", binary, executed, skipped, failed);
    std::fflush(stdout);
    if (failed > 0) return 1;
    if (executed == 0) return 2;
    return 0;
}
