// ceyx_decode_tests -- the decode-library cases (caller-owned-buffer decode,
// diagnostics freshness, generic-RAW end to end, hardening, scaled decode,
// LibRaw adapter) as cases of one process that loads dng_decoder_native and
// initialises its GPU device once per run. Command line: test_case_driver.h.
#include <cstdlib>

#include "raw_ffi_api.h"
#include "test_case_driver.h"

int test_ceyx_decode_into_main(int argc, char** argv);
int test_raw_diagnostics_freshness_main(int argc, char** argv);
int test_raw_end_to_end_main(int argc, char** argv);
int test_raw_hardening_main(int argc, char** argv);
int test_raw_sized_decode_main(int argc, char** argv);
int test_libraw_adapter_main(int argc, char** argv);

int main(int argc, char** argv) {
    // Halide #8497: release the GPU while the driver is alive, not in the DLL-unload destructor.
    std::atexit(ceyx_native_release_gpu);
    static const TestCase cases[] = {
        {"test_raw_diagnostics_freshness", test_raw_diagnostics_freshness_main},
        {"test_ceyx_decode_into", test_ceyx_decode_into_main},
        {"test_raw_end_to_end", test_raw_end_to_end_main},
        {"test_raw_hardening", test_raw_hardening_main},
        {"test_raw_sized_decode", test_raw_sized_decode_main},
        {"test_libraw_adapter", test_libraw_adapter_main},
    };
    return runTestCases("ceyx_decode_tests", "one process, dng_decoder_native loaded and its GPU device initialised once",
                        cases, sizeof(cases) / sizeof(cases[0]), argc, argv);
}
