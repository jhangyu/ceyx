// ceyx_kernel_tests -- the synthetic GPU kernel checks (CFA phase + the three
// generic-RAW demosaic/normalize kernels) as cases of one process, so the GPU
// device is initialised once per run. Command line: test_case_driver.h.
#include "test_case_driver.h"

int test_cfa_phase_main(int argc, char** argv);
int test_raw_bayer_kernel_main(int argc, char** argv);
int test_raw_xtrans_kernel_main(int argc, char** argv);
int test_raw_linear_rgb_kernel_main(int argc, char** argv);

int main(int argc, char** argv) {
    static const TestCase cases[] = {
        {"test_cfa_phase", test_cfa_phase_main},
        {"test_raw_bayer_kernel", test_raw_bayer_kernel_main},
        {"test_raw_xtrans_kernel", test_raw_xtrans_kernel_main},
        {"test_raw_linear_rgb_kernel", test_raw_linear_rgb_kernel_main},
    };
    return runTestCases("ceyx_kernel_tests", "one process, one GPU device for every kernel case",
                        cases, sizeof(cases) / sizeof(cases[0]), argc, argv);
}
