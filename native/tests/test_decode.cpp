/**
 * test_decode.cpp - Adobe DNG SDK reference render tool
 *
 * Decodes one DNG file with the Adobe DNG SDK on the CPU (ReadStage1Image,
 * BuildStage2Image, BuildStage3Image, dng_render) and saves every stage to the
 * artifact directory. The saved render is the ground truth every GPU decode is
 * compared against (run_decode_matrix.py: the FFI harness byte-exact compare).
 *
 * Usage: test_decode <dng_path> baseline
 *
 * Output files (prefix "lossless" for a Bayer CFA file, "lossy" otherwise):
 *   <prefix>_stage1.raw, _stage2.raw, _stage3.raw  16-bit interleaved
 *   <prefix>_render.raw                            8-bit interleaved RGB
 *   output_<prefix>.ppm                            the render as PPM
 */

#include "stage_contract_checks.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <vector>

#include <dng_color_space.h>
#include <dng_exceptions.h>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_ifd.h>
#include <dng_image.h>
#include <dng_info.h>
#include <dng_negative.h>
#include <dng_opcodes.h>
#include <dng_pixel_buffer.h>
#include <dng_render.h>

#include "concurrent_dng_host.h"
#include "dng_pipeline_config.h"
#include "test_report.h"

using namespace std;
using namespace std::chrono;
namespace fs = std::filesystem;

fs::path gArtifactDir;

// Every stage below ends with one "[CHECK TIME] Decode <label> / baseline <stage>"
// line (test_report.h), so each stage is its own timed check. <label> is
// DNG_TEST_DECODE_CHECK_LABEL (run_decode_matrix.py passes the case name, which
// keeps the names of one run unique).
constexpr const char kReportPrefix[] = "Decode";
constexpr const char kModeName[] = "baseline";

// Splits Stage3 into two timed checks: the SDK applies OpcodeList3 right after
// it interpolates, so entering that list ends the demosaic check.
class StageTimedHost : public ConcurrentDngHost {
public:
    using ConcurrentDngHost::ConcurrentDngHost;
    string modeLabel;

    void ApplyOpcodeList(dng_opcode_list& list, dng_negative& negative,
                         AutoPtr<dng_image>& image) override {
        if (&list == &negative.OpcodeList3()) {
            test_report::reportDuration(kReportPrefix, (modeLabel + " Stage3 demosaic").c_str());
        }
        ConcurrentDngHost::ApplyOpcodeList(list, negative, image);
    }
};

void reportStage(const string& modeLabel, const char* stage) {
    test_report::reportDuration(kReportPrefix, (modeLabel + " " + stage).c_str());
}

fs::path defaultArtifactDir() {
    const char* envDir = std::getenv("DNG_TEST_DECODE_ARTIFACT_DIR");
    if (envDir && envDir[0] != '\0') {
        return fs::path(envDir);
    }

    const fs::path cwd = fs::current_path();
    if (cwd.filename() == "artifacts") {
        return cwd;
    }
    if (fs::exists(cwd / "native") && fs::exists(cwd / ".git")) {
        return cwd / "artifacts";
    }
    return cwd;
}

fs::path artifactPath(const string& filename) {
    return gArtifactDir / filename;
}

string fixedStageArtifactName(const string& filePrefix, const char* stage) {
    if (filePrefix == "lossless") {
        if (strcmp(stage, "stage1") == 0) return "lossless_stage1.raw";
        if (strcmp(stage, "stage2") == 0) return "lossless_stage2.raw";
        if (strcmp(stage, "stage3") == 0) return "lossless_stage3.raw";
        if (strcmp(stage, "render") == 0) return "lossless_render.raw";
        if (strcmp(stage, "ppm") == 0) return "output_lossless.ppm";
    }
    if (filePrefix == "lossy") {
        if (strcmp(stage, "stage1") == 0) return "lossy_stage1.raw";
        if (strcmp(stage, "stage2") == 0) return "lossy_stage2.raw";
        if (strcmp(stage, "stage3") == 0) return "lossy_stage3.raw";
        if (strcmp(stage, "render") == 0) return "lossy_render.raw";
        if (strcmp(stage, "ppm") == 0) return "output_lossy.ppm";
    }
    return "unknown_artifact.raw";
}

struct StageTiming {
    double parse_info_ms = 0;
    double parse_negative_ms = 0;
    double read_stage1_ms = 0;
    double build_stage2_ms = 0;
    double build_stage3_ms = 0;
    double stage3_sdk_build_ms = 0;
    double stage3_sdk_extract_ms = 0;
    double render_ms = 0;
    double decode_total_ms = 0;
    double wall_total_ms = 0;
};

void printBanner(const string& title) {
    cout << "\n" << string(70, '=') << "\n";
    cout << "  " << title << "\n";
    cout << string(70, '=') << "\n\n";
}

string photometricName(uint32 photometric) {
    switch (photometric) {
        case 0: return "MinIsWhite";
        case 1: return "MinIsBlack";
        case 2: return "RGB";
        case 6: return "YCbCr";
        case 32803: return "CFA (Bayer)";
        case 34892: return "LinearRaw";
        default: return "Unknown";
    }
}

// Save raw image data to file
bool saveRawFile(const string& filename, const void* data, size_t byteSize) {
    ofstream fout(artifactPath(filename), ios::binary);
    if (!fout) return false;
    fout.write(reinterpret_cast<const char*>(data), byteSize);
    return fout.good();
}

// Extract image data from dng_image to buffer
void extractImageData(dng_image* image, vector<uint16_t>& data, uint32_t& width, uint32_t& height, uint32_t& planes, uint32_t& pixelType, size_t& pixelSize) {
    width = image->Width();
    height = image->Height();
    planes = image->Planes();
    pixelType = image->PixelType();
    pixelSize = image->PixelSize();

    size_t totalPixels = static_cast<size_t>(width) * height * planes;
    data.resize(totalPixels);

    dng_pixel_buffer buffer;
    buffer.fArea = image->Bounds();
    buffer.fPlane = 0;
    buffer.fPlanes = planes;
    buffer.fPixelType = pixelType;
    buffer.fPixelSize = pixelSize;
    buffer.fData = data.data();
    buffer.fRowStep = width * planes;
    buffer.fColStep = planes;
    buffer.fPlaneStep = 1;

    image->Get(buffer);
}

// Decodes one stage image, checks its contract and saves it as the baseline.
// Returns false (after printing the reason) when the contract check fails.
bool saveStageBaseline(const char* stageLabel,
                       const char* stageKey,
                       dng_image* image,
                       const string& filePrefix,
                       StageContract::DecodePath decodePath,
                       vector<uint16_t>& data) {
    uint32_t w, h, p, pt;
    size_t ps;
    extractImageData(image, data, w, h, p, pt, ps);
    if (!StageContract::validateStageContract16(stageLabel, decodePath, w, h, p, pt, ps, data.size())) {
        cerr << "ERROR: " << stageLabel << " contract check failed\n";
        return false;
    }
    const string filename = fixedStageArtifactName(filePrefix, stageKey);
    saveRawFile(filename, data.data(), data.size() * sizeof(uint16_t));
    cout << "  Saved baseline: " << filename << " (" << data.size() * 2 << " bytes)\n";
    return true;
}

// Stage-by-stage SDK decode of one DNG file. Returns false when a stage fails.
bool decodeWithSdk(StageTimedHost& host, const string& dngPath) {
    printBanner("DNG SDK reference decode");

    StageTiming timing;
    auto totalStart = high_resolution_clock::now();
    const string& modeLabel = host.modeLabel;

    try {
        dng_file_stream stream(dngPath.c_str());

        auto parseInfoStart = high_resolution_clock::now();
        dng_info info;
        info.Parse(host, stream);
        info.PostParse(host);
        auto parseInfoEnd = high_resolution_clock::now();
        timing.parse_info_ms = duration_cast<microseconds>(parseInfoEnd - parseInfoStart).count() / 1000.0;

        if (!info.IsValidDNG()) {
            cerr << "ERROR: Not a valid DNG file\n";
            return false;
        }

        const dng_ifd& rawIFD = *info.fIFD[info.fMainIndex];
        uint32_t width = rawIFD.fImageWidth;
        uint32_t height = rawIFD.fImageLength;
        StageContract::DecodePath decodePath = StageContract::detectDecodePath(rawIFD.fPhotometricInterpretation);

        // The artifact prefix comes from the photometric metadata, never the
        // file name: CFA_BAYER == "lossless"; YCBCR / LINEAR_RAW_LOSSY == "lossy".
        const string filePrefix =
            decodePath == StageContract::DecodePath::CFA_BAYER ? "lossless" : "lossy";

        cout << "Image: " << width << "x" << height << "\n";
        cout << "Photometric: " << photometricName(rawIFD.fPhotometricInterpretation)
             << " (" << rawIFD.fPhotometricInterpretation << ")"
             << " (" << StageContract::decodePathName(decodePath) << ")\n";
        cout << "Mode: BASELINE (generate)\n\n";

        auto parseNegativeStart = high_resolution_clock::now();
        AutoPtr<dng_negative> negative(host.Make_dng_negative());
        negative->Parse(host, stream, info);
        negative->PostParse(host, stream, info);
        auto parseNegativeEnd = high_resolution_clock::now();
        timing.parse_negative_ms =
            duration_cast<microseconds>(parseNegativeEnd - parseNegativeStart).count() / 1000.0;
        reportStage(modeLabel, "setup and parse");

        vector<uint16_t> stageData;

        // === Stage 1: ReadStage1Image ===
        cout << "--- Stage 1: ReadStage1Image ---\n";
        auto stage1Start = high_resolution_clock::now();
        negative->ReadStage1Image(host, stream, info);
        auto stage1End = high_resolution_clock::now();
        timing.read_stage1_ms = duration_cast<microseconds>(stage1End - stage1Start).count() / 1000.0;
        cout << "  Time: " << fixed << setprecision(2) << timing.read_stage1_ms << " ms\n";
        if (!saveStageBaseline("Stage1", "stage1", const_cast<dng_image*>(negative->Stage1Image()),
                               filePrefix, decodePath, stageData)) {
            return false;
        }
        reportStage(modeLabel, "Stage1");

        // === Stage 2: BuildStage2Image ===
        cout << "\n--- Stage 2: BuildStage2Image ---\n";
        auto stage2Start = high_resolution_clock::now();
        negative->BuildStage2Image(host);
        auto stage2End = high_resolution_clock::now();
        timing.build_stage2_ms = duration_cast<microseconds>(stage2End - stage2Start).count() / 1000.0;
        cout << "  Time: " << fixed << setprecision(2) << timing.build_stage2_ms << " ms\n";
        if (!saveStageBaseline("Stage2", "stage2", const_cast<dng_image*>(negative->Stage2Image()),
                               filePrefix, decodePath, stageData)) {
            return false;
        }
        reportStage(modeLabel, "Stage2");

        // === Stage 3: BuildStage3Image (SDK, CPU) ===
        cout << "\n--- Stage 3: BuildStage3Image ---\n";
        auto stage3Start = high_resolution_clock::now();
        negative->BuildStage3Image(host);
        auto stage3SdkBuildEnd = high_resolution_clock::now();
        timing.stage3_sdk_build_ms =
            duration_cast<microseconds>(stage3SdkBuildEnd - stage3Start).count() / 1000.0;
        dng_image* stage3Img = const_cast<dng_image*>(negative->Stage3Image());
        uint32_t s3w, s3h, s3p, s3pt;
        size_t s3ps;
        extractImageData(stage3Img, stageData, s3w, s3h, s3p, s3pt, s3ps);
        auto stage3End = high_resolution_clock::now();
        timing.stage3_sdk_extract_ms =
            duration_cast<microseconds>(stage3End - stage3SdkBuildEnd).count() / 1000.0;
        timing.build_stage3_ms = duration_cast<microseconds>(stage3End - stage3Start).count() / 1000.0;
        cerr << "[Stage3Probe] sdkBuild=" << fixed << setprecision(3) << timing.stage3_sdk_build_ms
             << " ms sdkExtract=" << timing.stage3_sdk_extract_ms
             << " ms total=" << timing.build_stage3_ms << " ms\n";
        cout << "  Time: " << fixed << setprecision(2) << timing.build_stage3_ms << " ms\n";
        if (!StageContract::validateStageContract16("Stage3", decodePath, s3w, s3h, s3p, s3pt, s3ps,
                                                    stageData.size())) {
            cerr << "ERROR: Stage3 contract check failed\n";
            return false;
        }
        // Decode + contract and baseline save are each a timed check: together
        // they pass 1 s on a phone (146 MB read + write).
        reportStage(modeLabel, "Stage3");
        const string stage3Filename = fixedStageArtifactName(filePrefix, "stage3");
        saveRawFile(stage3Filename, stageData.data(), stageData.size() * sizeof(uint16_t));
        cout << "  Saved baseline: " << stage3Filename << " (" << stageData.size() * 2 << " bytes)\n";
        reportStage(modeLabel, "Stage3 baseline save");

        // === Stage 4: dng_render (SDK) ===
        cout << "\n--- Stage 4: Render (Tone Curve + Gamma + Color Space) ---\n";
        auto renderStart = high_resolution_clock::now();
        dng_render renderer(host, *negative);
        renderer.SetMaximumSize(max(width, height));
        renderer.SetFinalPixelType(ttByte);
        renderer.SetFinalSpace(dng_space_sRGB::Get());
        AutoPtr<dng_image> finalImage(renderer.Render());
        if (!finalImage.Get()) {
            cerr << "ERROR: Stage4 SDK render failed\n";
            return false;
        }
        const uint32_t outW = finalImage->Width();
        const uint32_t outH = finalImage->Height();
        vector<uint8_t> rgbData(static_cast<size_t>(outW) * outH * 3, 0);
        dng_pixel_buffer buffer;
        buffer.fArea = finalImage->Bounds();
        buffer.fPlane = 0;
        buffer.fPlanes = 3;
        buffer.fPixelType = ttByte;
        buffer.fPixelSize = 1;
        buffer.fData = rgbData.data();
        buffer.fRowStep = outW * 3;
        buffer.fColStep = 3;
        buffer.fPlaneStep = 1;
        finalImage->Get(buffer);
        auto renderEnd = high_resolution_clock::now();
        timing.render_ms = duration_cast<microseconds>(renderEnd - renderStart).count() / 1000.0;
        cout << "  Time: " << fixed << setprecision(2) << timing.render_ms << " ms\n";
        cout << "  Output: " << outW << "x" << outH << " (" << ttByte << ")\n";

        if (!StageContract::validateRenderImageContract("Stage4", outW, outH, 3, ttByte, 1,
                                                        rgbData.size())) {
            cerr << "ERROR: Stage4 contract check failed\n";
            return false;
        }
        reportStage(modeLabel, "Stage4");

        const string ppmFilename = fixedStageArtifactName(filePrefix, "ppm");
        ofstream fout(artifactPath(ppmFilename), ios::binary);
        fout << "P6\n" << outW << " " << outH << "\n255\n";
        fout.write(reinterpret_cast<const char*>(rgbData.data()), rgbData.size());
        cout << "  Saved PPM: " << ppmFilename << "\n";

        const string renderFilename = fixedStageArtifactName(filePrefix, "render");
        saveRawFile(renderFilename, rgbData.data(), rgbData.size());
        cout << "  Saved baseline: " << renderFilename << " (" << rgbData.size() << " bytes)\n";
        reportStage(modeLabel, "Stage4 baseline save");

        auto totalEnd = high_resolution_clock::now();
        timing.wall_total_ms = duration_cast<microseconds>(totalEnd - totalStart).count() / 1000.0;
        timing.decode_total_ms =
            timing.read_stage1_ms + timing.build_stage2_ms + timing.build_stage3_ms + timing.render_ms;

        cout << "\n--- Timing Summary ---\n";
        auto pct = [&](double v) {
            return timing.decode_total_ms > 0.0 ? (v / timing.decode_total_ms * 100.0) : 0.0;
        };
        cout << "  ReadStage1Image:  " << fixed << setprecision(2) << timing.read_stage1_ms << " ms ("
             << pct(timing.read_stage1_ms) << "%)\n";
        cout << "  BuildStage2Image: " << fixed << setprecision(2) << timing.build_stage2_ms << " ms ("
             << pct(timing.build_stage2_ms) << "%)\n";
        cout << "  BuildStage3Image: " << fixed << setprecision(2) << timing.build_stage3_ms << " ms ("
             << pct(timing.build_stage3_ms) << "%)\n";
        cout << "  Render:           " << fixed << setprecision(2) << timing.render_ms << " ms ("
             << pct(timing.render_ms) << "%)\n";
        cout << "  DECODE TOTAL:     " << fixed << setprecision(2) << timing.decode_total_ms << " ms\n";
        cout << "  ParseInfo+Post:   " << fixed << setprecision(2) << timing.parse_info_ms << " ms\n";
        cout << "  ParseNeg+Post:    " << fixed << setprecision(2) << timing.parse_negative_ms << " ms\n";
        cout << "  WALL TOTAL:       " << fixed << setprecision(2) << timing.wall_total_ms << " ms\n";
        cout << "  TOTAL:            " << fixed << setprecision(2) << timing.decode_total_ms << " ms\n";
    } catch (const dng_exception& e) {
        cerr << "\nDNG Exception: " << e.ErrorCode() << "\n";
        return false;
    } catch (const std::exception& e) {
        cerr << "\nException: " << e.what() << "\n";
        return false;
    }
    return true;
}

void printUsage(const char* programName) {
    cerr << "Usage: " << programName << " <dng_path> baseline\n";
    cerr << "  dng_path: Path to a DNG file (Bayer CFA, linear or lossy)\n";
    cerr << "  baseline: decode with the Adobe DNG SDK and save every stage\n";
    cerr << "\nExample:\n";
    cerr << "  " << programName << " image_samples/lossless_dng_sample.dng baseline\n";
}

int main(int argc, char** argv) {
    if (argc != 3 || strcmp(argv[2], kModeName) != 0) {
        printUsage(argv[0]);
        return 1;
    }

    const string dngPath = argv[1];
    gArtifactDir = fs::absolute(defaultArtifactDir()).lexically_normal();
    std::error_code mkdirError;
    fs::create_directories(gArtifactDir, mkdirError);
    if (mkdirError) {
        cerr << "ERROR: Could not create artifact directory: "
             << gArtifactDir << " (" << mkdirError.message() << ")\n";
        return 1;
    }

    cout << string(70, '=') << "\n";
    cout << "  DNG SDK Reference Render Tool\n";
    cout << string(70, '=') << "\n";
    cout << "\nDNG: " << dngPath << "\n";
    cout << "Artifacts: " << gArtifactDir << "\n";

    const char* checkLabel = std::getenv("DNG_TEST_DECODE_CHECK_LABEL");
    const string modeLabel = (checkLabel != nullptr && checkLabel[0] != '\0' ? string(checkLabel) + " / " : string()) +
                             kModeName;
    constexpr uint32_t kOptimizedAreaThreads = PipelineConfig::kDefaultAreaThreads;
    StageTimedHost host(kOptimizedAreaThreads);
    host.modeLabel = modeLabel;
    cout << "Area task threads: " << host.PerformAreaTaskThreads() << "\n";
    return decodeWithSdk(host, dngPath) ? 0 : 1;
}
