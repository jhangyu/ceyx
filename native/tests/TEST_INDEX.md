# 測試資源索引（Test Resources Index）

測試清單不再手寫維護：測試執行檔以 `native/cmake/tests*.cmake` 的 `add_executable` 為準，每個執行檔的執行方式與 setup 群組列於 `native/tests/gates.py`；測試入口為 `native/tests/run_tests.py`。多案例執行檔（`ceyx_kernel_tests`、`ceyx_decode_tests`）的命令列見 `native/tests/test_case_driver.h`。

## Halide AOT 產出（halide_generated/ 目錄）

### Active AOT

| 檔案 | 用途 |
|------|------|
| `dng_demosaic_warp.a/h` | Stage3 fused（fused demosaic + warp） |
| `dng_render_stage4.a/h` | Stage4（Camera→sRGB + tone mapping） |
| `rectilinear_warp.a/h` | Standalone WarpRectilinear for the unfused OpcodeList3 route |
| `dng_demosaic_bilinear.a/h` | Stage3 bilinear demosaic on the device (OpcodeList3 not a sole WarpRectilinear) |

### Legacy / Reference AOT

| 檔案 | 用途 |
|------|------|
| `dng_pipeline.a/h` | Phase 5 legacy pipeline |
