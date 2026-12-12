#include "../RifeTensorRTRuntime/EngineCacheFile.h"
#include "../RifeTensorRTRuntime/EngineCachePolicy.h"
#include "../RifeTensorRTRuntime/EngineProfile.h"
#include "../RifeTensorRTRuntime/RuntimeCreation.h"
#include <array>
#include <barrier>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
unsigned checks = 0;
void Check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
std::vector<uint8_t> Read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
void NoStagingFiles(const std::filesystem::path& root) {
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        Check(entry.path().filename().wstring().find(L".tmp-") == std::wstring::npos,
            "an initializer left its staging file behind");
    }
}
struct FakeRuntime {
    inline static int result = MPCVR_RIFE_OK;
    inline static unsigned throwing = 0, live = 0;
    FakeRuntime() { ++live; }
    ~FakeRuntime() { --live; }
    int Initialize(const MpcvrRifeCreateParams&) {
        if (throwing == 1) throw std::filesystem::filesystem_error("model unavailable", std::make_error_code(std::errc::permission_denied));
        if (throwing == 2) throw std::bad_alloc();
        if (throwing == 3) throw 7;
        return result;
    }
};
void CreationCases() {
    MpcvrRifeCreateParams params{};
    void* handle = reinterpret_cast<void*>(1);
    Check(CreateRifeRuntime<FakeRuntime>(nullptr, &handle) == MPCVR_RIFE_INVALID_ARGUMENT && !handle, "null params retained a stale handle");
    Check(CreateRifeRuntime<FakeRuntime>(&params, nullptr) == MPCVR_RIFE_INVALID_ARGUMENT, "null output accepted");
    params.abiVersion = 999;
    Check(CreateRifeRuntime<FakeRuntime>(&params, &handle) == MPCVR_RIFE_INVALID_ARGUMENT && !handle, "bad ABI accepted");
    params.abiVersion = MPCVR_RIFE_RUNTIME_ABI;
    params.size = offsetof(MpcvrRifeCreateParams, flags) - 1;
    Check(CreateRifeRuntime<FakeRuntime>(&params, &handle) == MPCVR_RIFE_INVALID_ARGUMENT && !handle, "short prefix accepted");
    for (auto size : {static_cast<uint32_t>(offsetof(MpcvrRifeCreateParams, flags)), static_cast<uint32_t>(sizeof(params))}) {
        params.size = size;
        Check(CreateRifeRuntime<FakeRuntime>(&params, &handle) == MPCVR_RIFE_OK && handle && FakeRuntime::live == 1, "compatible ABI failed");
        delete static_cast<FakeRuntime*>(handle);
        handle = nullptr;
        Check(FakeRuntime::live == 0, "successful runtime leaked");
    }
    for (int failure : {MPCVR_RIFE_CUDA_FAILURE, MPCVR_RIFE_UNSUPPORTED_COMPUTE_CAPABILITY, MPCVR_RIFE_TENSORRT_FAILURE}) {
        FakeRuntime::result = failure;
        Check(CreateRifeRuntime<FakeRuntime>(&params, &handle) == failure && !handle && !FakeRuntime::live, "error code changed or failed runtime leaked");
    }
    FakeRuntime::result = MPCVR_RIFE_OK;
    for (unsigned throwing = 1; throwing <= 3; ++throwing) {
        FakeRuntime::throwing = throwing;
        Check(CreateRifeRuntime<FakeRuntime>(&params, &handle) == MPCVR_RIFE_TENSORRT_FAILURE && !handle && !FakeRuntime::live, "initialization exception escaped or leaked");
    }
    FakeRuntime::throwing = 0;
}
void ProfileCases() {
    // Plans named without an optimization point were tuned for whichever size
    // built them first; the fixed-point namespace never reuses or replaces them.
    Check(RifeEngineProfileCacheSuffix(1920, 1088, false) == "_dynamic_max3840x2176_opt1920x1088", "normal cache key changed");
    Check(RifeEngineProfileCacheSuffix(480, 384, false) == RifeEngineProfileCacheSuffix(1280, 736, false),
        "normal plan stopped being shared across resolutions");
    Check(RifeEngineProfileCacheSuffix(1920, 1088, true) == "_1920x1088_static", "boost cache key changed");
    Check(RifeEngineProfileCacheSuffix(64, 128, false) == "_dynamic_max3840x2176_opt1920x1088_min64x128", "small profile reused an incompatible cache");
    Check(RifeEngineProfileCacheSuffix(64, 128, true) == "_64x128_static", "small boost key changed");

    // RIFE 4.25 Lite pads to 128 pixels and rejects OPT 1920x1088, so the
    // normal plan falls back to a 128-aligned point. Existing 1088 plans keep
    // their names because that point is still tried first.
    const auto normal = GetRifeEngineProfileCandidates(1920, 1152, false);
    Check(normal.size() == 2, "normal plan lost its 128-aligned fallback");
    Check(RifeEngineProfileCacheSuffix(normal[0], false) == "_dynamic_max3840x2176_opt1920x1088"
        && RifeEngineProfileCacheSuffix(normal[1], false) == "_dynamic_max3840x2176_opt1920x1152",
        "normal plan candidates changed order or cache names");
    for (const auto& candidate : normal) {
        Check(candidate.minWidth <= 1920 && candidate.minHeight <= 1152 && candidate.maxWidth >= 1920 && candidate.maxHeight >= 1152,
            "fallback profile excludes the current size");
    }
    Check(normal[1].optWidth % 128 == 0 && normal[1].optHeight % 128 == 0, "fallback is not 128-aligned");
    const auto boostCandidates = GetRifeEngineProfileCandidates(1920, 1152, true);
    Check(boostCandidates.size() == 1 && RifeEngineProfileCacheSuffix(boostCandidates[0], true) == "_1920x1152_static",
        "boost gained an optimization-point fallback");
    for (uint32_t width : {32u, 64u, 96u, 128u, 256u, 1920u, 3840u, 4320u}) {
        for (uint32_t height : {32u, 64u, 96u, 128u, 256u, 1088u, 2176u, 4320u}) {
            for (bool boost : {false, true}) {
                const auto profile = GetRifeEngineProfile(width, height, boost);
                Check(profile.minWidth <= width && profile.minHeight <= height
                    && profile.maxWidth >= width && profile.maxHeight >= height,
                    "current dimensions lie outside the optimization profile");
                Check(profile.minWidth <= profile.optWidth && profile.optWidth <= profile.maxWidth
                    && profile.minHeight <= profile.optHeight && profile.optHeight <= profile.maxHeight,
                    "optimization point lies outside the profile");
                if (boost) Check(profile.minWidth == width && profile.maxWidth == width
                    && profile.minHeight == height && profile.maxHeight == height
                    && profile.optWidth == width && profile.optHeight == height, "boost stopped using fixed dimensions");
                else Check(profile.optWidth == kRifeDynamicOptWidth && profile.optHeight == kRifeDynamicOptHeight,
                    "normal plan optimization point depends on the source size");
            }
        }
    }
}
void LongPathAndPolicyCases(const std::filesystem::path& root) {
    // ExtendedWindowsPath normalization: short paths stay unprefixed, >=240-char
    // paths get \\?\ or \\?\UNC\, already-extended paths stay idempotent.
    const auto shortPath = root / L"short.plan";
    const auto shortExt = ExtendedWindowsPath(shortPath);
    Check(shortExt.rfind(L"\\\\?\\", 0) != 0, "short path unexpectedly received extended prefix");
    const std::filesystem::path alreadyExtended(L"\\\\?\\C:\\temp\\already.plan");
    Check(ExtendedWindowsPath(alreadyExtended) == L"\\\\?\\C:\\temp\\already.plan", "already-extended path was altered");
    const std::filesystem::path longUnc(L"\\\\server\\share\\" + std::wstring(245, L'u') + L".plan");
    Check(ExtendedWindowsPath(longUnc).rfind(L"\\\\?\\UNC\\server\\share\\", 0) == 0, "long UNC path did not use \\\\?\\UNC\\ prefix");

    // Reproduce the MAX_PATH (>260) feature-reuse cache failure and verify atomic write,
    // atomic replacement, ReadFileBytes round-trip, and zero staging leftovers.
    const auto deepDir = root / L"longpath_a_0123456789_0123456789_0123456789"
        / L"longpath_b_0123456789_0123456789_0123456789"
        / L"longpath_c_0123456789_0123456789_0123456789";
    const auto deepPlan = deepDir
        / L"rife46_9aa603c79ba48037_abi2_trt11_5_cc75_NVIDIA_GeForce_RTX_2070_SUPER_1920x1152_static_pairfeatures_v2_1920x1088_synth_w7_0123456789abcdef.plan";
    Check(deepPlan.wstring().size() > 280, "deep cache fixture did not exceed MAX_PATH");
    Check(ExtendedWindowsPath(deepPlan).rfind(L"\\\\?\\", 0) == 0, "deep path did not receive \\\\?\\ prefix");
    std::vector<uint8_t> deepFirst(65539, 0x5A), deepSecond(12345, 0xC3);
    Check(WriteFileAtomically(deepPlan, deepFirst.data(), deepFirst.size()), "WriteFileAtomically failed above MAX_PATH");
    Check(ReadFileBytes(deepPlan) == deepFirst, "ReadFileBytes failed above MAX_PATH");
    Check(WriteFileAtomically(deepPlan, deepSecond.data(), deepSecond.size()), "atomic replace failed above MAX_PATH");
    Check(ReadFileBytes(deepPlan) == deepSecond, "replaced file readback failed above MAX_PATH");
    NoStagingFiles(std::filesystem::path(ExtendedWindowsPath(deepDir)));
    std::error_code cleanupErr;
    std::filesystem::remove_all(std::filesystem::path(ExtendedWindowsPath(root / L"longpath_a_0123456789_0123456789_0123456789")), cleanupErr);

    // Zero-bloat detector: byte-exact match against naive loop across unaligned slices,
    // plus healthy / small / 4 MiB zero-run / >50% zero-ratio classification.
    std::vector<uint8_t> pattern(103, 0x7E);
    for (size_t i = 3; i < 29; ++i) pattern[i] = 0;
    for (size_t i = 41; i < 77; ++i) pattern[i] = 0;
    for (size_t offset = 0; offset < 9; ++offset) {
        const auto fast = InspectRifeEngineZeroBloat(pattern.data() + offset, pattern.size() - offset);
        size_t refZeros = 0, refCur = 0, refMax = 0;
        for (size_t i = offset; i < pattern.size(); ++i) {
            if (pattern[i] == 0) { ++refZeros; if (++refCur > refMax) refMax = refCur; }
            else refCur = 0;
        }
        Check(fast.totalBytes == pattern.size() - offset && fast.zeroBytes == refZeros && fast.maxZeroRun == refMax,
            "64-bit bloat scanner disagreed with byte reference");
    }
    std::vector<uint8_t> smallZero((3u << 20), 0);
    Check(!InspectRifeEngineZeroBloat(smallZero.data(), smallZero.size()).IsBloated(), "small <4 MiB payload flagged as bloated");
    std::vector<uint8_t> healthy((6u << 20), 0x42);
    for (size_t i = 0; i < healthy.size(); i += 20) healthy[i] = 0; // 5% sparse zeros
    Check(!InspectRifeEngineZeroBloat(healthy.data(), healthy.size()).IsBloated(), "healthy 5%-zero plan flagged as bloated");
    std::vector<uint8_t> bloatedRun((5u << 20), 0x11);
    std::fill(bloatedRun.begin() + 1024, bloatedRun.begin() + 1024 + (4u << 20), uint8_t{0});
    Check(InspectRifeEngineZeroBloat(bloatedRun.data(), bloatedRun.size()).IsBloated(), "4 MiB contiguous zero run missed");
    std::vector<uint8_t> bloatedRatio((9u << 20), 0x22);
    for (size_t i = 0; i < bloatedRatio.size(); i += 3) { bloatedRatio[i] = 0; if (i + 1 < bloatedRatio.size()) bloatedRatio[i + 1] = 0; }
    Check(InspectRifeEngineZeroBloat(bloatedRatio.data(), bloatedRatio.size()).IsBloated(), ">50% zero-inflated >=8 MiB plan missed");

    // Timing cache filename & selective tiling suffix contract.
    Check(RifeTimingCacheFileName(11, 5, 7, 5, "NVIDIA_GeForce_RTX_2070_SUPER")
        == "rife_timing_cache_trt11_5_cc75_NVIDIA_GeForce_RTX_2070_SUPER.bin",
        "timing cache filename format changed");
    Check(RifeTilingCacheSuffix(RifeTilingLevel::Default).empty(), "default tiling added a cache suffix");
    Check(RifeTilingCacheSuffix(RifeTilingLevel::Moderate) == "_tl2", "moderate tiling suffix changed");
    Check(SelectRifeTilingLevel(true, true, true, true) == RifeTilingLevel::Default
        && SelectRifeTilingLevel(false, false, true, false) == RifeTilingLevel::Default,
        "selective tiling policy diverged from validated default");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        Check(argc == 2, "pass a workspace fixture directory");
        const auto root = std::filesystem::absolute(argv[1]) / (L"fixture-" + std::to_wstring(GetCurrentProcessId()));
        Check(std::filesystem::create_directories(root), "fixture already exists");
        std::vector<uint8_t> first((1u << 20) + 357, 0xA5), second(8193, 0x3C);
        const auto plan = root / L"engine.plan";
        Check(WriteFileAtomically(plan, first.data(), first.size()) && Read(plan) == first, "initial/chunked cache save failed");
        Check(WriteFileAtomically(plan, second.data(), second.size()) && Read(plan) == second, "replacement or truncation failed");
        Check(!WriteFileAtomically(plan, nullptr, 10) && Read(plan) == second, "null payload altered the cache");
        Check(!WriteFileAtomically(plan, first.data(), 0) && Read(plan) == second, "empty payload altered the cache");

        HANDLE held = CreateFileW(plan.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(held != INVALID_HANDLE_VALUE, "could not lock cache fixture");
        const bool savedLocked = WriteFileAtomically(plan, first.data(), first.size());
        CloseHandle(held);
        Check(!savedLocked && Read(plan) == second, "failed replacement lost the previous cache");
        NoStagingFiles(root);

        const auto directory = root / L"directory.plan";
        std::filesystem::create_directory(directory);
        Check(!WriteFileAtomically(directory, first.data(), first.size()) && std::filesystem::is_directory(directory), "writer deleted a destination directory");
        Check(!WriteFileAtomically(plan / L"child.plan", first.data(), first.size()) && Read(plan) == second, "failed parent creation altered existing file");
        const auto unicode = root / L"cache-\u00e9-\u6d4b\u8bd5.plan";
        Check(WriteFileAtomically(unicode, second.data(), second.size()) && Read(unicode) == second, "Unicode path failed");

        const auto obsolete = std::filesystem::path(plan.wstring() + L".tmp");
        held = CreateFileW(obsolete.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(held != INVALID_HANDLE_VALUE, "could not lock old shared staging name");
        const bool savedWithOtherWriter = WriteFileAtomically(plan, first.data(), first.size());
        CloseHandle(held);
        Check(savedWithOtherWriter && Read(plan) == first, "a different initializer's staging name blocked saving");

        constexpr unsigned writers = 12;
        std::array<bool, writers> saved{};
        std::array<std::vector<uint8_t>, writers> payloads;
        std::barrier start(static_cast<std::ptrdiff_t>(writers));
        std::vector<std::thread> threads;
        for (unsigned i = 0; i < writers; ++i) {
            payloads[i].assign(65536 + i * 17, static_cast<uint8_t>(i + 1));
            threads.emplace_back([&, i] { start.arrive_and_wait(); saved[i] = WriteFileAtomically(plan, payloads[i].data(), payloads[i].size()); });
        }
        for (auto& thread : threads) thread.join();
        const auto published = Read(plan);
        unsigned successes = 0;
        bool complete = false;
        for (unsigned i = 0; i < writers; ++i) {
            successes += saved[i] ? 1 : 0;
            complete |= saved[i] && published == payloads[i];
        }
        Check(successes > 0 && complete, "parallel publication produced a missing, partial or mixed cache");
        NoStagingFiles(root);
        CreationCases();
        ProfileCases();
        LongPathAndPolicyCases(root);
        std::cout << "PASS " << checks << " cache/creation checks; " << successes
            << '/' << writers << " concurrent saves; CPU only\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
