#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

struct RifeEngineZeroBloatStats final {
    size_t totalBytes = 0;
    size_t zeroBytes = 0;
    size_t maxZeroRun = 0;

    constexpr bool IsBloated() const noexcept
    {
        constexpr size_t kMinTotalBytes = size_t{4} << 20;
        constexpr size_t kMinZeroRunBytes = size_t{4} << 20;
        constexpr size_t kMinRatioTotalBytes = size_t{8} << 20;
        if (totalBytes < kMinTotalBytes) return false;
        return maxZeroRun >= kMinZeroRunBytes
            || (totalBytes >= kMinRatioTotalBytes && zeroBytes > totalBytes / 2);
    }
};

// Detects TensorRT 11 cold-build zero-padding inflation (NVIDIA/TensorRT#4841),
// where serialized plans gain tens of MiB of contiguous zero padding.
inline RifeEngineZeroBloatStats InspectRifeEngineZeroBloat(const void* data, size_t size) noexcept
{
    RifeEngineZeroBloatStats stats{};
    stats.totalBytes = size;
    if (!data || !size) return stats;

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t currentRun = 0;
    size_t index = 0;

    const auto scanByte = [&](uint8_t value) noexcept {
        if (value == 0) {
            ++stats.zeroBytes;
            if (++currentRun > stats.maxZeroRun) stats.maxZeroRun = currentRun;
        } else {
            currentRun = 0;
        }
    };

    while (index < size && ((reinterpret_cast<uintptr_t>(bytes + index) & 7u) != 0)) {
        scanByte(bytes[index++]);
    }
    while (index + 8 <= size) {
        uint64_t word = 0;
        std::memcpy(&word, bytes + index, sizeof(word));
        if (word == 0) {
            stats.zeroBytes += 8;
            currentRun += 8;
            if (currentRun > stats.maxZeroRun) stats.maxZeroRun = currentRun;
        } else {
            for (size_t b = 0; b < 8; ++b) {
                scanByte(bytes[index + b]);
            }
        }
        index += 8;
    }
    while (index < size) {
        scanByte(bytes[index++]);
    }
    return stats;
}

inline std::string RifeTimingCacheFileName(
    int trtMajor,
    int trtMinor,
    int computeMajor,
    int computeMinor,
    const std::string& sanitizedGpu)
{
    return "rife_timing_cache_trt" + std::to_string(trtMajor) + '_' + std::to_string(trtMinor)
        + "_cc" + std::to_string(computeMajor) + std::to_string(computeMinor)
        + '_' + sanitizedGpu + ".bin";
}

enum class RifeTilingLevel : int {
    Default = -1,
    None = 0,
    Fast = 1,
    Moderate = 2,
    Full = 3
};

inline std::string RifeTilingCacheSuffix(RifeTilingLevel level)
{
    if (level == RifeTilingLevel::Default) return {};
    return "_tl" + std::to_string(static_cast<int>(level));
}

// Selects TensorRT tiling optimization level per engine build.
// Controlled warm-plan A/B sweeps across all four bundled RIFE models (4.4, 4.6,
// 4.15 Lite, 4.25 Lite) and dynamic/static/feature/flow modes on TRT 11.5 showed
// kMODERATE added 8-21 s to cold builds with no steady-state speedup (within 0.2%
// on 4.25 Lite fused Whole and 4.6 static, and -0.9% to -2.1% slower on 4.15 Lite)
// once persistent timing caches and #4841 bloat recovery are active. Default keeps
// existing plan cache filenames intact.
constexpr RifeTilingLevel SelectRifeTilingLevel(
    bool fusedFeatureStage,
    bool featureStage,
    bool performanceBoost,
    bool preferFeatureReuse) noexcept
{
    (void)fusedFeatureStage;
    (void)featureStage;
    (void)performanceBoost;
    (void)preferFeatureReuse;
    return RifeTilingLevel::Default;
}
