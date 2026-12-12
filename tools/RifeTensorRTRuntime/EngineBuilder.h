#pragma once

#include "EngineCacheFile.h"
#include "EngineCachePolicy.h"

#include <NvInfer.h>
#include <Windows.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

inline std::mutex& RifeTimingCacheFileMutex()
{
    static std::mutex mutex;
    return mutex;
}

inline void ReportEngineCacheBloatRebuild(const std::filesystem::path& path)
{
    const auto message = L"MPCVR RIFE: ignoring zero-inflated cached engine plan and rebuilding compact plan: "
        + path.wstring() + L"\n";
    OutputDebugStringW(message.c_str());
}

inline void ApplyRifeTilingLevel(nvinfer1::IBuilderConfig& config, RifeTilingLevel level) noexcept
{
#if (NV_TENSORRT_MAJOR > 10) || (NV_TENSORRT_MAJOR == 10 && NV_TENSORRT_MINOR >= 8)
    if (level >= RifeTilingLevel::None && level <= RifeTilingLevel::Full) {
        config.setTilingOptimizationLevel(static_cast<nvinfer1::TilingOptimizationLevel>(static_cast<int>(level)));
    }
#else
    (void)config;
    (void)level;
#endif
}

// Builds a serialized TensorRT engine using a persistent atomic ITimingCache,
// optional selective tiling optimization, and automatic TensorRT 11+ #4841
// zero-padding inflation recovery via a fast warm-cache rebuild.
inline std::unique_ptr<nvinfer1::IHostMemory> BuildSerializedRifeEngine(
    nvinfer1::IBuilder& builder,
    nvinfer1::INetworkDefinition& network,
    nvinfer1::IBuilderConfig& config,
    const std::filesystem::path& timingCachePath,
    RifeTilingLevel tilingLevel)
{
    ApplyRifeTilingLevel(config, tilingLevel);

    auto attachFromBytes = [&](const void* data, size_t size) -> std::unique_ptr<nvinfer1::ITimingCache> {
        std::unique_ptr<nvinfer1::ITimingCache> holder(config.createTimingCache(data, size));
        if (!holder) {
            holder.reset(config.createTimingCache(nullptr, 0));
        }
        if (holder && !config.setTimingCache(*holder, false)) {
            holder.reset(config.createTimingCache(nullptr, 0));
            if (holder && !config.setTimingCache(*holder, false)) {
                holder.reset();
            }
        }
        return holder;
    };

    auto persistCache = [&](nvinfer1::ITimingCache& active) {
        if (timingCachePath.empty()) return;
        std::lock_guard lock(RifeTimingCacheFileMutex());
        // Merge any entries written by concurrent threads/processes before atomic save.
        const auto diskBytes = ReadFileBytes(timingCachePath);
        if (!diskBytes.empty()) {
            std::unique_ptr<nvinfer1::ITimingCache> diskCache(
                config.createTimingCache(diskBytes.data(), diskBytes.size()));
            if (diskCache) {
                active.combine(*diskCache, false);
            }
        }
        std::unique_ptr<nvinfer1::IHostMemory> serializedCache(active.serialize());
        if (!serializedCache || !serializedCache->data() || !serializedCache->size()) return;
        if (!WriteFileAtomically(timingCachePath, serializedCache->data(), serializedCache->size())) {
            ReportTimingCacheSaveFailure(timingCachePath);
        }
    };

    std::unique_ptr<nvinfer1::ITimingCache> tcHolder;
    if (!timingCachePath.empty()) {
        std::vector<uint8_t> diskBytes;
        {
            std::lock_guard lock(RifeTimingCacheFileMutex());
            diskBytes = ReadFileBytes(timingCachePath);
        }
        tcHolder = attachFromBytes(diskBytes.empty() ? nullptr : diskBytes.data(), diskBytes.size());
    } else {
        tcHolder = attachFromBytes(nullptr, 0);
    }

    std::unique_ptr<nvinfer1::IHostMemory> serialized(builder.buildSerializedNetwork(network, config));
    if (!serialized) return nullptr;
    if (tcHolder) {
        persistCache(*tcHolder);
    }

#if NV_TENSORRT_MAJOR >= 11
    if (tcHolder) {
        const auto bloat = InspectRifeEngineZeroBloat(serialized->data(), serialized->size());
        if (bloat.IsBloated()) {
            // Cold build hit NVIDIA/TensorRT#4841 zero-padding bloat. Re-attach the
            // populated timing cache from memory so recovery works even if the cache
            // directory is read-only, then perform one fast warm-cache rebuild.
            std::unique_ptr<nvinfer1::IHostMemory> tcMem(tcHolder->serialize());
            if (tcMem && tcMem->data() && tcMem->size()) {
                auto warmTc = attachFromBytes(tcMem->data(), tcMem->size());
                if (warmTc) {
                    std::unique_ptr<nvinfer1::IHostMemory> rebuilt(builder.buildSerializedNetwork(network, config));
                    if (rebuilt && rebuilt->size() < serialized->size()) {
                        persistCache(*warmTc);
                        serialized = std::move(rebuilt);
                    }
                }
            }
        }
    }
#endif
    return serialized;
}
