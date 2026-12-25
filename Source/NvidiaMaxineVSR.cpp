/*
 * Optional NVIDIA Maxine Video Super Resolution runtime integration.
 *
 * API declarations below are limited to the ABI required by this file and are
 * based on NVIDIA's MIT-licensed nvCVImage.h, nvCVStatus.h and
 * nvVideoEffects.h headers. No NVIDIA SDK binary is linked or redistributed.
 */

#include "stdafx.h"
#include "NvidiaMaxineVSR.h"
#include "RifeCudaOutputApi.h"
#include "Helper.h"
#include "RollingTimingWindow.h"
#include "MaxineCompletionEvent.h"
#include "MaxineRunFailure.h"
#include "MaxineSpatialPolicy.h"
#include "CudaImportPolicy.h"
#include "CudaLifecycleLock.h"
#include "ModulePinnedThread.h"

#include <d3d11_4.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

#ifdef _WIN64

class D3D11InteropLock final
{
public:
	explicit D3D11InteropLock(ID3D11Multithread* multithread) noexcept
		: m_multithread(multithread)
	{
		if (m_multithread) {
			m_multithread->Enter();
		}
	}

	~D3D11InteropLock()
	{
		if (m_multithread) {
			m_multithread->Leave();
		}
	}

	D3D11InteropLock(const D3D11InteropLock&) = delete;
	D3D11InteropLock& operator=(const D3D11InteropLock&) = delete;

private:
	ID3D11Multithread* m_multithread = nullptr;
};

using NvCV_Status = int;
constexpr NvCV_Status NVCV_SUCCESS = 0;
enum NvCVImage_PixelFormat : int {
	NVCV_FORMAT_UNKNOWN = 0,
	NVCV_RGBA = 6,
	NVCV_BGRA = 7,
};

enum NvCVImage_ComponentType : int {
	NVCV_TYPE_UNKNOWN = 0,
	NVCV_U8 = 1,
	NVCV_P32 = 11, // Packed RGB10A2.
};

constexpr unsigned NVCV_INTERLEAVED = 0;
constexpr unsigned NVCV_GPU = 1;

struct CUstream_st;
using CUstream = CUstream_st*;
struct CUevent_st;
using CUevent = CUevent_st*;
struct CUctx_st;
using CUcontext = CUctx_st*;
struct CUarray_st;
using CUarray = CUarray_st*;
struct CUmipmappedArray_st;
using CUmipmappedArray = CUmipmappedArray_st*;
struct CUextMemory_st;
using CUexternalMemory = CUextMemory_st*;
struct CUextSemaphore_st;
using CUexternalSemaphore = CUextSemaphore_st*;
using CUdevice = int;
using CUresult = int;
using CUdeviceptr = unsigned long long;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr CUresult CUDA_ERROR_NOT_READY = 600;
constexpr unsigned CU_STREAM_NON_BLOCKING = 1;
constexpr unsigned CU_EVENT_DISABLE_TIMING = 0x2;
constexpr unsigned CUDA_ARRAY3D_SURFACE_LDST = 0x02;
constexpr unsigned CUDA_EXTERNAL_MEMORY_DEDICATED = 0x1;

enum CUarray_format : int {
	CU_AD_FORMAT_UNSIGNED_INT8 = 0x01,
};

enum CUmemorytype : int {
	CU_MEMORYTYPE_HOST = 0x01,
	CU_MEMORYTYPE_DEVICE = 0x02,
	CU_MEMORYTYPE_ARRAY = 0x03,
	CU_MEMORYTYPE_UNIFIED = 0x04,
};

enum CUexternalMemoryHandleType : int {
	CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_RESOURCE = 6,
	CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_RESOURCE_KMT = 7,
};

enum CUexternalSemaphoreHandleType : int {
	CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE = 5,
};

struct CUDA_MEMCPY2D {
	size_t srcXInBytes;
	size_t srcY;
	CUmemorytype srcMemoryType;
	const void* srcHost;
	CUdeviceptr srcDevice;
	CUarray srcArray;
	size_t srcPitch;
	size_t dstXInBytes;
	size_t dstY;
	CUmemorytype dstMemoryType;
	void* dstHost;
	CUdeviceptr dstDevice;
	CUarray dstArray;
	size_t dstPitch;
	size_t WidthInBytes;
	size_t Height;
};

struct CUDA_ARRAY3D_DESCRIPTOR {
	size_t Width;
	size_t Height;
	size_t Depth;
	CUarray_format Format;
	unsigned int NumChannels;
	unsigned int Flags;
};

struct CUDA_EXTERNAL_MEMORY_HANDLE_DESC {
	CUexternalMemoryHandleType type;
	union {
		int fd;
		struct {
			void* handle;
			const void* name;
		} win32;
		const void* nvSciBufObject;
	} handle;
	unsigned long long size;
	unsigned int flags;
	unsigned int reserved[16];
};

struct CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC {
	unsigned long long offset;
	CUDA_ARRAY3D_DESCRIPTOR arrayDesc;
	unsigned int numLevels;
	unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC {
	CUexternalSemaphoreHandleType type;
	union {
		int fd;
		struct {
			void* handle;
			const void* name;
		} win32;
		const void* nvSciSyncObj;
	} handle;
	unsigned int flags;
	unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS {
	struct {
		struct {
			unsigned long long value;
		} fence;
		union {
			void* fence;
			unsigned long long reserved;
		} nvSciSync;
		struct {
			unsigned long long key;
		} keyedMutex;
		unsigned int reserved[12];
	} params;
	unsigned int flags;
	unsigned int reserved[16];
};

struct CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS {
	struct {
		struct {
			unsigned long long value;
		} fence;
		union {
			void* fence;
			unsigned long long reserved;
		} nvSciSync;
		struct {
			unsigned long long key;
			unsigned int timeoutMs;
		} keyedMutex;
		unsigned int reserved[10];
	} params;
	unsigned int flags;
	unsigned int reserved[16];
};

using PFN_cuInit = CUresult (WINAPI*)(unsigned int flags);
using PFN_cuD3D11GetDevice = CUresult (WINAPI*)(CUdevice* device, IDXGIAdapter* adapter);
using PFN_cuDevicePrimaryCtxRetain = CUresult (WINAPI*)(CUcontext* context, CUdevice device);
using PFN_cuDevicePrimaryCtxRelease = CUresult (WINAPI*)(CUdevice device);
using PFN_cuCtxGetCurrent = CUresult (WINAPI*)(CUcontext* context);
using PFN_cuCtxSetCurrent = CUresult (WINAPI*)(CUcontext context);
using PFN_cuCtxGetStreamPriorityRange = CUresult (WINAPI*)(int* leastPriority, int* greatestPriority);
using PFN_cuStreamCreate = CUresult (WINAPI*)(CUstream* stream, unsigned int flags);
using PFN_cuStreamCreateWithPriority = CUresult (WINAPI*)(CUstream* stream, unsigned int flags, int priority);
using PFN_cuStreamDestroy = CUresult (WINAPI*)(CUstream stream);
using PFN_cuStreamSynchronize = CUresult (WINAPI*)(CUstream stream);
using PFN_cuPointerGetAttribute = CUresult (WINAPI*)(void* data, int attribute, CUdeviceptr pointer);
using PFN_cuEventCreate = CUresult (WINAPI*)(CUevent* event, unsigned int flags);
using PFN_cuEventDestroy = CUresult (WINAPI*)(CUevent event);
using PFN_cuEventRecord = CUresult (WINAPI*)(CUevent event, CUstream stream);
using PFN_cuEventQuery = CUresult (WINAPI*)(CUevent event);
using PFN_cuEventSynchronize = CUresult (WINAPI*)(CUevent event);
using PFN_cuEventElapsedTime = CUresult (WINAPI*)(float* milliseconds, CUevent start, CUevent end);
using PFN_cuMemcpy2DAsync = CUresult (WINAPI*)(const CUDA_MEMCPY2D* pCopy, CUstream hStream);
using PFN_cuImportExternalMemory = CUresult (WINAPI*)(CUexternalMemory* extMem_out, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC* memHandleDesc);
using PFN_cuDestroyExternalMemory = CUresult (WINAPI*)(CUexternalMemory extMem);
using PFN_cuExternalMemoryGetMappedMipmappedArray = CUresult (WINAPI*)(CUmipmappedArray* mipmap, CUexternalMemory extMem, const CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC* mipmapDesc);
using PFN_cuMipmappedArrayGetLevel = CUresult (WINAPI*)(CUarray* pLevelArray, CUmipmappedArray hMipmappedArray, unsigned int level);
using PFN_cuMipmappedArrayDestroy = CUresult (WINAPI*)(CUmipmappedArray hMipmappedArray);
using PFN_cuImportExternalSemaphore = CUresult (WINAPI*)(CUexternalSemaphore* extSem_out, const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC* semHandleDesc);
using PFN_cuDestroyExternalSemaphore = CUresult (WINAPI*)(CUexternalSemaphore extSem);
using PFN_cuWaitExternalSemaphoresAsync = CUresult (WINAPI*)(const CUexternalSemaphore* extSemArray, const CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS* paramsArray, unsigned int numExtSems, CUstream stream);
using PFN_cuSignalExternalSemaphoresAsync = CUresult (WINAPI*)(const CUexternalSemaphore* extSemArray, const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS* paramsArray, unsigned int numExtSems, CUstream stream);

struct NvCVImage {
	unsigned int width;
	unsigned int height;
	signed int pitch;
	NvCVImage_PixelFormat pixelFormat;
	NvCVImage_ComponentType componentType;
	unsigned char pixelBytes;
	unsigned char componentBytes;
	unsigned char numComponents;
	unsigned char planar;
	unsigned char gpuMem;
	unsigned char colorspace;
	unsigned char reserved[2];
	void* pixels;
	void* deletePtr;
	void (__cdecl* deleteProc)(void* p);
	unsigned long long bufferBytes;
};

struct NvVFX_Object;
using NvVFX_Handle = NvVFX_Object*;

using PFN_NvVFX_GetVersion = NvCV_Status (__cdecl*)(unsigned int* version);
using PFN_NvVFX_CreateEffect = NvCV_Status (__cdecl*)(const char* code, NvVFX_Handle* effect);
using PFN_NvVFX_DestroyEffect = void (__cdecl*)(NvVFX_Handle effect);
using PFN_NvVFX_SetU32 = NvCV_Status (__cdecl*)(NvVFX_Handle effect, const char* paramName, unsigned int value);
using PFN_NvVFX_SetS32 = NvCV_Status (__cdecl*)(NvVFX_Handle effect, const char* paramName, int value);
using PFN_NvVFX_SetF32 = NvCV_Status (__cdecl*)(NvVFX_Handle effect, const char* paramName, float value);
using PFN_NvVFX_SetImage = NvCV_Status (__cdecl*)(NvVFX_Handle effect, const char* paramName, NvCVImage* image);
using PFN_NvVFX_SetCudaStream = NvCV_Status (__cdecl*)(NvVFX_Handle effect, const char* paramName, CUstream stream);
using PFN_NvVFX_Load = NvCV_Status (__cdecl*)(NvVFX_Handle effect);
using PFN_NvVFX_Run = NvCV_Status (__cdecl*)(NvVFX_Handle effect, int async);
using PFN_NvVFX_CudaStreamCreate = NvCV_Status (__cdecl*)(CUstream* stream);
using PFN_NvVFX_CudaStreamDestroy = NvCV_Status (__cdecl*)(CUstream stream);

using PFN_NvCVImage_Alloc = NvCV_Status (__cdecl*)(NvCVImage* image, unsigned width, unsigned height,
	NvCVImage_PixelFormat format, NvCVImage_ComponentType type, unsigned layout, unsigned memSpace, unsigned alignment);
using PFN_NvCVImage_Dealloc = void (__cdecl*)(NvCVImage* image);
using PFN_NvCVImage_Transfer = NvCV_Status (__cdecl*)(const NvCVImage* src, NvCVImage* dst, float scale,
	CUstream stream, NvCVImage* tmp);
using PFN_NvCVImage_InitFromD3D11Texture = NvCV_Status (__cdecl*)(NvCVImage* image, ID3D11Texture2D* texture);
using PFN_NvCVImage_MapResource = NvCV_Status (__cdecl*)(NvCVImage* image, CUstream stream);
using PFN_NvCVImage_UnmapResource = NvCV_Status (__cdecl*)(NvCVImage* image, CUstream stream);
using PFN_NvCV_GetErrorStringFromCode = const char* (__cdecl*)(NvCV_Status code);

std::wstring Utf8ToWide(const char* text)
{
	if (!text || !*text) {
		return {};
	}

	const int size = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
	if (size <= 1) {
		return {};
	}

	std::wstring result(static_cast<size_t>(size), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), size);
	result.pop_back();
	return result;
}

const int g_moduleAddressMarker = 0;

std::wstring GetModuleDirectoryFromAddress(const void* address)
{
	MEMORY_BASIC_INFORMATION mbi = {};
	if (!VirtualQuery(address, &mbi, sizeof(mbi))) {
		return {};
	}

	wchar_t path[MAX_PATH] = {};
	if (!GetModuleFileNameW(static_cast<HMODULE>(mbi.AllocationBase), path, std::size(path))) {
		return {};
	}

	return std::filesystem::path(path).parent_path().wstring();
}

std::vector<std::wstring> GetRuntimeSearchDirectories()
{
	std::vector<std::wstring> dirs;
	auto Add = [&dirs](std::wstring dir) {
		if (dir.empty()) {
			return;
		}
		while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
			dir.pop_back();
		}
		if (dir.empty()) {
			return;
		}
		if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
			dirs.emplace_back(std::move(dir));
		}
	};

	auto AddRoot = [&Add](const std::filesystem::path& root) {
		Add(root.wstring());
		Add((root / L"nvvfx" / L"libs").wstring());
		Add((root / L"_internal" / L"nvvfx" / L"libs").wstring());
	};

	// Explicit runtime locations must win over old SDK installations beside
	// the player or in Program Files.
	wchar_t envPath[32768] = {};
	for (const wchar_t* envName : {L"NV_VIDEO_EFFECTS_PATH", L"SMOOTHJAS_GPU_RUNTIME", L"JASNA_WORKING_DIR"}) {
		ZeroMemory(envPath, sizeof(envPath));
		const DWORD len = GetEnvironmentVariableW(envName, envPath, std::size(envPath));
		if (len && len < std::size(envPath)
				&& (_wcsicmp(envName, L"NV_VIDEO_EFFECTS_PATH") != 0 || _wcsicmp(envPath, L"USE_APP_PATH") != 0)) {
			AddRoot(std::filesystem::path(envPath));
		}
	}

	const std::filesystem::path moduleDir(GetModuleDirectoryFromAddress(&g_moduleAddressMarker));
	if (!moduleDir.empty()) {
		AddRoot(moduleDir);
	}

	wchar_t pathBuffer[MAX_PATH] = {};
	if (GetModuleFileNameW(nullptr, pathBuffer, std::size(pathBuffer))) {
		AddRoot(std::filesystem::path(pathBuffer).parent_path());
	}

	// Also honor directories already placed on PATH by a launcher.
	ZeroMemory(envPath, sizeof(envPath));
	const DWORD pathLen = GetEnvironmentVariableW(L"PATH", envPath, std::size(envPath));
	if (pathLen && pathLen < std::size(envPath)) {
		std::wstring pathValue(envPath, pathLen);
		size_t offset = 0;
		while (offset <= pathValue.size()) {
			const size_t separator = pathValue.find(L';', offset);
			Add(pathValue.substr(offset, separator == std::wstring::npos ? std::wstring::npos : separator - offset));
			if (separator == std::wstring::npos) {
				break;
			}
			offset = separator + 1;
		}
	}

	wchar_t programFiles[MAX_PATH] = {};
	const DWORD pfLen = GetEnvironmentVariableW(L"ProgramFiles", programFiles, std::size(programFiles));
	if (pfLen && pfLen < std::size(programFiles)) {
		Add((std::filesystem::path(programFiles) / L"NVIDIA Corporation" / L"NVIDIA Video Effects").wstring());
	}

	return dirs;
}

HMODULE LoadRuntimeLibrary(const std::wstring& directory, const wchar_t* filename)
{
	const auto fullPath = std::filesystem::path(directory) / filename;
	return LoadLibraryExW(fullPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

#endif // _WIN64

} // namespace

struct CNvidiaMaxineVSR::Impl
{
#ifdef _WIN64
	HMODULE hNvCVImage = nullptr;
	HMODULE hNvVideoEffects = nullptr;
	HMODULE hCudaDriver = nullptr;
	std::vector<HMODULE> hRuntimeDependencies;
	std::wstring runtimeDirectory;

	PFN_cuInit CuInit = nullptr;
	PFN_cuD3D11GetDevice CuD3D11GetDevice = nullptr;
	PFN_cuDevicePrimaryCtxRetain CuDevicePrimaryCtxRetain = nullptr;
	PFN_cuDevicePrimaryCtxRelease CuDevicePrimaryCtxRelease = nullptr;
	PFN_cuCtxGetCurrent CuCtxGetCurrent = nullptr;
	PFN_cuCtxSetCurrent CuCtxSetCurrent = nullptr;
	PFN_cuCtxGetStreamPriorityRange CuCtxGetStreamPriorityRange = nullptr;
	PFN_cuStreamCreate CuStreamCreate = nullptr;
	PFN_cuStreamCreateWithPriority CuStreamCreateWithPriority = nullptr;
	PFN_cuStreamDestroy CuStreamDestroy = nullptr;
	PFN_cuStreamSynchronize CuStreamSynchronize = nullptr;
	PFN_cuPointerGetAttribute CuPointerGetAttribute = nullptr;
	PFN_cuEventCreate CuEventCreate = nullptr;
	PFN_cuEventDestroy CuEventDestroy = nullptr;
	PFN_cuEventRecord CuEventRecord = nullptr;
	PFN_cuEventQuery CuEventQuery = nullptr;
	PFN_cuEventSynchronize CuEventSynchronize = nullptr;
	PFN_cuEventElapsedTime CuEventElapsedTime = nullptr;
	PFN_cuMemcpy2DAsync CuMemcpy2DAsync = nullptr;
	PFN_cuImportExternalMemory CuImportExternalMemory = nullptr;
	PFN_cuDestroyExternalMemory CuDestroyExternalMemory = nullptr;
	PFN_cuExternalMemoryGetMappedMipmappedArray CuExternalMemoryGetMappedMipmappedArray = nullptr;
	PFN_cuMipmappedArrayGetLevel CuMipmappedArrayGetLevel = nullptr;
	PFN_cuMipmappedArrayDestroy CuMipmappedArrayDestroy = nullptr;
	PFN_cuImportExternalSemaphore CuImportExternalSemaphore = nullptr;
	PFN_cuDestroyExternalSemaphore CuDestroyExternalSemaphore = nullptr;
	PFN_cuWaitExternalSemaphoresAsync CuWaitExternalSemaphoresAsync = nullptr;
	PFN_cuSignalExternalSemaphoresAsync CuSignalExternalSemaphoresAsync = nullptr;

	PFN_NvVFX_GetVersion NvVFX_GetVersion = nullptr;
	PFN_NvVFX_CreateEffect NvVFX_CreateEffect = nullptr;
	PFN_NvVFX_DestroyEffect NvVFX_DestroyEffect = nullptr;
	PFN_NvVFX_SetU32 NvVFX_SetU32 = nullptr;
	PFN_NvVFX_SetS32 NvVFX_SetS32 = nullptr;
	PFN_NvVFX_SetF32 NvVFX_SetF32 = nullptr;
	PFN_NvVFX_SetImage NvVFX_SetImage = nullptr;
	PFN_NvVFX_SetCudaStream NvVFX_SetCudaStream = nullptr;
	PFN_NvVFX_Load NvVFX_Load = nullptr;
	PFN_NvVFX_Run NvVFX_Run = nullptr;
	PFN_NvVFX_CudaStreamCreate NvVFX_CudaStreamCreate = nullptr;
	PFN_NvVFX_CudaStreamDestroy NvVFX_CudaStreamDestroy = nullptr;

	PFN_NvCVImage_Alloc NvCVImage_Alloc = nullptr;
	PFN_NvCVImage_Dealloc NvCVImage_Dealloc = nullptr;
	PFN_NvCVImage_Transfer NvCVImage_Transfer = nullptr;
	PFN_NvCVImage_InitFromD3D11Texture NvCVImage_InitFromD3D11Texture = nullptr;
	PFN_NvCVImage_MapResource NvCVImage_MapResource = nullptr;
	PFN_NvCVImage_UnmapResource NvCVImage_UnmapResource = nullptr;
	PFN_NvCV_GetErrorStringFromCode NvCV_GetErrorStringFromCode = nullptr;

	NvVFX_Handle effect = nullptr;
	// Only model loading runs on this worker. The effect, CUDA context and GPU
	// images remain owned here until the worker has completed and been joined.
	std::thread modelLoadThread;
	std::atomic<bool> modelLoadDone{false};
	std::atomic<bool> cancelModelLoad{false};
	NvCV_Status modelLoadResult = NVCV_SUCCESS;
	bool modelReady = false;
	CUstream stream = nullptr;
	CUcontext primaryCudaContext = nullptr;
	CUdevice primaryCudaDevice = -1;
	bool streamUsesPrimaryContext = false;
	bool streamPriorityKnown = false;
	int streamPriority = 0;
	CUevent gpuTimingStartEvent = nullptr;
	CUevent gpuTimingEndEvent = nullptr;
	bool gpuTimingPending = false;
	bool gpuTimingSampleValid = false;
	double lastGpuTimingMs = 0.0;
	double lastGpuCompletionLagMs = 0.0;
	double lastGpuQueueThrottleWaitMs = 0.0;
	double lastGraphicsInputWaitMs = 0.0;
	bool graphicsInputWaitUsed = false;
	bool cudaInputUsed = false;
	bool cudaInputAsyncUsed = false;
	bool extMemInputUsed = false;
	bool extMemOutputUsed = false;
	bool frameDeferred = false;
	CRollingTimingWindow<128> graphicsInputWaitTiming;
	CRollingTimingWindow<128> gpuTiming;
	unsigned gpuTimingPendingPolls = 0;
	unsigned lastGpuTimingPendingPolls = 0;
	std::chrono::steady_clock::time_point gpuTimingSubmittedAt = {};
	NvCVImage d3dInput = {};
	NvCVImage d3dOutput = {};
	NvCVImage gpuInput = {};
	NvCVImage gpuSecond = {};
	NvCVImage d3dSecond = {};
	static constexpr size_t MaxPendingCudaInputs = 2;
	struct PendingCudaInput {
		NvCVImage image = {};
		CUevent doneEvent = nullptr;
		std::shared_ptr<const void> owner;
		uint64_t sequence = 0;
		bool inUse = false;
	};
	std::array<PendingCudaInput, MaxPendingCudaInputs> pendingCudaInputs = {};
	uint64_t nextCudaInputSequence = 1;
	bool cudaInputBound = false;
	struct ImportedExternalSurface {
		CUexternalMemory memory = nullptr;
		CUmipmappedArray mipmapped = nullptr;
		CUarray array = nullptr;
		unsigned width = 0;
		unsigned height = 0;
		NvCVImage_PixelFormat pixelFormat = NVCV_FORMAT_UNKNOWN;
		NvCVImage_ComponentType componentType = NVCV_TYPE_UNKNOWN;
		bool IsValid() const noexcept { return array != nullptr; }
	};
	struct ExternalFenceBridge {
		CComPtr<ID3D11Device> device;
		CComPtr<ID3D11Fence> d3dToCuda;
		CComPtr<ID3D11Fence> cudaToD3d;
		HANDLE hD3dToCuda = nullptr;
		HANDLE hCudaToD3d = nullptr;
		CUexternalSemaphore semD3dToCuda = nullptr;
		CUexternalSemaphore semCudaToD3d = nullptr;
		uint64_t fenceValue = 0;
		bool IsReady() const noexcept {
			return d3dToCuda && cudaToD3d && semD3dToCuda && semCudaToD3d;
		}
	};
	ImportedExternalSurface extInput = {};
	ImportedExternalSurface extOutput = {};
	ExternalFenceBridge extFences = {};
	bool d3dInputRegistered = false;
	bool d3dSecondRegistered = false;
	bool d3dOutputRegistered = false;
	unsigned attachedInputWidth = 0;
	unsigned attachedInputHeight = 0;
	NvCVImage_PixelFormat attachedInputFormat = NVCV_FORMAT_UNKNOWN;
	NvCVImage_ComponentType attachedInputType = NVCV_TYPE_UNKNOWN;
	unsigned attachedOutputWidth = 0;
	unsigned attachedOutputHeight = 0;
	NvCVImage_PixelFormat attachedOutputFormat = NVCV_FORMAT_UNKNOWN;
	NvCVImage_ComponentType attachedOutputType = NVCV_TYPE_UNKNOWN;
	int frameGenerationGpu = -1;
	NvCVImage gpuOutput = {};
	CComPtr<ID3D11Multithread> d3dMultithread;
	CMaxineCompletionEvent graphicsInputCompletion;

	CComPtr<ID3D11Texture2D> inputTexture;
	CComPtr<ID3D11Texture2D> outputTexture;
	bool attachedAllowExtMem = false;
	unsigned quality = 0;
	int requestedStrengthPercent = 100;
	int appliedStrengthPercent = 100;
	unsigned appliedStrengthMode = 0;
	bool strengthAvailable = false;
	bool strengthRejected = false;
	unsigned strengthRejectedMode = 0;
	bool runtimeAttempted = false;
	bool failed = false;
	MaxineRunFailure runFailure;
	unsigned int sdkVersion = 0;
	int selectedGPU = -1;
	LUID effectAdapterLuid = {};
	bool effectAdapterLuidValid = false;
#endif

	std::wstring status = L"Disabled";
	std::wstring runtimeInfo;
	double lastProcessTimeMs = 0.0;

#ifdef _WIN64
	template<class T>
	bool LoadProc(HMODULE module, const char* name, T& proc)
	{
		proc = reinterpret_cast<T>(GetProcAddress(module, name));
		return proc != nullptr;
	}

	template<class T>
	bool LoadCudaProc(const char* name, T& proc, const char* alternate = nullptr)
	{
		proc = hCudaDriver ? reinterpret_cast<T>(GetProcAddress(hCudaDriver, name)) : nullptr;
		if (!proc && alternate && hCudaDriver) {
			proc = reinterpret_cast<T>(GetProcAddress(hCudaDriver, alternate));
		}
		return proc != nullptr;
	}

	bool LoadCudaDriver()
	{
		if (hCudaDriver) {
			return true;
		}

		hCudaDriver = LoadLibraryW(L"nvcuda.dll");
		if (!hCudaDriver) {
			return false;
		}

		const bool loaded = LoadCudaProc("cuInit", CuInit)
			&& LoadCudaProc("cuD3D11GetDevice", CuD3D11GetDevice)
			&& LoadCudaProc("cuDevicePrimaryCtxRetain", CuDevicePrimaryCtxRetain)
			&& LoadCudaProc("cuDevicePrimaryCtxRelease_v2", CuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease")
			&& LoadCudaProc("cuCtxGetCurrent", CuCtxGetCurrent)
			&& LoadCudaProc("cuCtxSetCurrent", CuCtxSetCurrent)
			&& LoadCudaProc("cuStreamCreate", CuStreamCreate)
			&& LoadCudaProc("cuStreamDestroy_v2", CuStreamDestroy, "cuStreamDestroy");
		LoadCudaProc("cuCtxGetStreamPriorityRange", CuCtxGetStreamPriorityRange);
		LoadCudaProc("cuStreamCreateWithPriority", CuStreamCreateWithPriority);
		LoadCudaProc("cuStreamSynchronize", CuStreamSynchronize);
		LoadCudaProc("cuPointerGetAttribute", CuPointerGetAttribute);
		LoadCudaProc("cuEventCreate", CuEventCreate);
		LoadCudaProc("cuEventDestroy_v2", CuEventDestroy, "cuEventDestroy");
		LoadCudaProc("cuEventRecord", CuEventRecord);
		LoadCudaProc("cuEventQuery", CuEventQuery);
		LoadCudaProc("cuEventSynchronize", CuEventSynchronize);
		LoadCudaProc("cuEventElapsedTime", CuEventElapsedTime);
		LoadCudaProc("cuMemcpy2DAsync_v2", CuMemcpy2DAsync);
		LoadCudaProc("cuImportExternalMemory", CuImportExternalMemory);
		LoadCudaProc("cuDestroyExternalMemory", CuDestroyExternalMemory);
		LoadCudaProc("cuExternalMemoryGetMappedMipmappedArray", CuExternalMemoryGetMappedMipmappedArray);
		LoadCudaProc("cuMipmappedArrayGetLevel", CuMipmappedArrayGetLevel);
		LoadCudaProc("cuMipmappedArrayDestroy", CuMipmappedArrayDestroy);
		LoadCudaProc("cuImportExternalSemaphore", CuImportExternalSemaphore);
		LoadCudaProc("cuDestroyExternalSemaphore", CuDestroyExternalSemaphore);
		LoadCudaProc("cuWaitExternalSemaphoresAsync", CuWaitExternalSemaphoresAsync);
		LoadCudaProc("cuSignalExternalSemaphoresAsync", CuSignalExternalSemaphoresAsync);
		if (!loaded || CuInit(0) != CUDA_SUCCESS) {
			FreeLibrary(hCudaDriver);
			hCudaDriver = nullptr;
			CuInit = nullptr;
			CuD3D11GetDevice = nullptr;
			CuDevicePrimaryCtxRetain = nullptr;
			CuDevicePrimaryCtxRelease = nullptr;
			CuCtxGetCurrent = nullptr;
			CuCtxSetCurrent = nullptr;
			CuCtxGetStreamPriorityRange = nullptr;
			CuStreamCreate = nullptr;
			CuStreamCreateWithPriority = nullptr;
			CuStreamDestroy = nullptr;
			CuStreamSynchronize = nullptr;
			CuPointerGetAttribute = nullptr;
			CuEventCreate = nullptr;
			CuEventDestroy = nullptr;
			CuEventRecord = nullptr;
			CuEventQuery = nullptr;
			CuEventSynchronize = nullptr;
			CuEventElapsedTime = nullptr;
			CuMemcpy2DAsync = nullptr;
			CuImportExternalMemory = nullptr;
			CuDestroyExternalMemory = nullptr;
			CuExternalMemoryGetMappedMipmappedArray = nullptr;
			CuMipmappedArrayGetLevel = nullptr;
			CuMipmappedArrayDestroy = nullptr;
			CuImportExternalSemaphore = nullptr;
			CuDestroyExternalSemaphore = nullptr;
			CuWaitExternalSemaphoresAsync = nullptr;
			CuSignalExternalSemaphoresAsync = nullptr;
			return false;
		}
		return true;
	}

	bool CanUseExternalInterop() const noexcept
	{
		return streamUsesPrimaryContext && CuMemcpy2DAsync
			&& CuImportExternalMemory && CuDestroyExternalMemory
			&& CuExternalMemoryGetMappedMipmappedArray && CuMipmappedArrayGetLevel && CuMipmappedArrayDestroy
			&& CuImportExternalSemaphore && CuDestroyExternalSemaphore
			&& CuWaitExternalSemaphoresAsync && CuSignalExternalSemaphoresAsync;
	}

	void DestroyExternalSurface(ImportedExternalSurface& surface)
	{
		if (surface.mipmapped && CuMipmappedArrayDestroy) {
			CuMipmappedArrayDestroy(surface.mipmapped);
		}
		if (surface.memory && CuDestroyExternalMemory) {
			CuDestroyExternalMemory(surface.memory);
		}
		surface = {};
	}

	void DestroyExternalFences()
	{
		if (extFences.semD3dToCuda && CuDestroyExternalSemaphore) {
			CuDestroyExternalSemaphore(extFences.semD3dToCuda);
		}
		if (extFences.semCudaToD3d && CuDestroyExternalSemaphore) {
			CuDestroyExternalSemaphore(extFences.semCudaToD3d);
		}
		if (extFences.hD3dToCuda) {
			CloseHandle(extFences.hD3dToCuda);
		}
		if (extFences.hCudaToD3d) {
			CloseHandle(extFences.hCudaToD3d);
		}
		extFences = {};
	}

	bool EnsureExternalFences(ID3D11Device* device)
	{
		if (!device || !CanUseExternalInterop()) {
			return false;
		}
		if (extFences.IsReady() && extFences.device == device) {
			return true;
		}
		DestroyExternalFences();
		CComQIPtr<ID3D11Device5> device5(device);
		if (!device5) {
			return false;
		}
		CComPtr<ID3D11Fence> d3dToCuda;
		CComPtr<ID3D11Fence> cudaToD3d;
		HANDLE hIn = nullptr;
		HANDLE hOut = nullptr;
		if (FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3dToCuda)))
				|| FAILED(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&cudaToD3d)))
				|| FAILED(d3dToCuda->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hIn))
				|| FAILED(cudaToD3d->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hOut))) {
			if (hIn) CloseHandle(hIn);
			if (hOut) CloseHandle(hOut);
			return false;
		}
		CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC descIn = {};
		descIn.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE;
		descIn.handle.win32.handle = hIn;
		CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC descOut = {};
		descOut.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE;
		descOut.handle.win32.handle = hOut;
		CUexternalSemaphore semIn = nullptr;
		CUexternalSemaphore semOut = nullptr;
		if (CuImportExternalSemaphore(&semIn, &descIn) != CUDA_SUCCESS
				|| CuImportExternalSemaphore(&semOut, &descOut) != CUDA_SUCCESS) {
			if (semIn && CuDestroyExternalSemaphore) CuDestroyExternalSemaphore(semIn);
			if (semOut && CuDestroyExternalSemaphore) CuDestroyExternalSemaphore(semOut);
			CloseHandle(hIn);
			CloseHandle(hOut);
			return false;
		}
		extFences.device = device;
		extFences.d3dToCuda = d3dToCuda;
		extFences.cudaToD3d = cudaToD3d;
		extFences.hD3dToCuda = hIn;
		extFences.hCudaToD3d = hOut;
		extFences.semD3dToCuda = semIn;
		extFences.semCudaToD3d = semOut;
		extFences.fenceValue = 0;
		return true;
	}

	bool TryImportSharedTexture(ID3D11Texture2D* texture, bool writable, ImportedExternalSurface& out)
	{
		out = {};
		if (!texture || !CanUseExternalInterop()) {
			return false;
		}
		D3D11_TEXTURE2D_DESC desc = {};
		texture->GetDesc(&desc);
		if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED)
				|| desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.ArraySize != 1
				|| !IsCudaImportHeightSafe(desc.Height)) {
			return false;
		}
		NvCVImage_PixelFormat pixelFormat = NVCV_FORMAT_UNKNOWN;
		if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
			pixelFormat = NVCV_BGRA;
		} else if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
			pixelFormat = NVCV_RGBA;
		} else {
			return false;
		}
		CComPtr<IDXGIResource> dxgiResource;
		if (FAILED(texture->QueryInterface(IID_PPV_ARGS(&dxgiResource)))) {
			return false;
		}
		HANDLE sharedHandle = nullptr;
		if (FAILED(dxgiResource->GetSharedHandle(&sharedHandle)) || !sharedHandle) {
			return false;
		}
		CUDA_EXTERNAL_MEMORY_HANDLE_DESC memDesc = {};
		memDesc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_RESOURCE_KMT;
		memDesc.handle.win32.handle = sharedHandle;
		memDesc.size = static_cast<unsigned long long>(desc.Width) * static_cast<unsigned long long>(desc.Height) * 4ull;
		memDesc.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
		CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mipDesc = {};
		mipDesc.offset = 0;
		mipDesc.arrayDesc.Width = desc.Width;
		mipDesc.arrayDesc.Height = desc.Height;
		mipDesc.arrayDesc.Depth = 0;
		mipDesc.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
		mipDesc.arrayDesc.NumChannels = 4;
		mipDesc.arrayDesc.Flags = writable ? CUDA_ARRAY3D_SURFACE_LDST : 0;
		mipDesc.numLevels = 1;

		ImportedExternalSurface imported = {};
		{
			D3D11InteropLock interopLock(d3dMultithread);
			if (CuImportExternalMemory(&imported.memory, &memDesc) != CUDA_SUCCESS) {
				return false;
			}
			if (CuExternalMemoryGetMappedMipmappedArray(&imported.mipmapped, imported.memory, &mipDesc) != CUDA_SUCCESS) {
				DestroyExternalSurface(imported);
				return false;
			}
			if (CuMipmappedArrayGetLevel(&imported.array, imported.mipmapped, 0) != CUDA_SUCCESS || !imported.array) {
				DestroyExternalSurface(imported);
				return false;
			}
		}
		imported.width = desc.Width;
		imported.height = desc.Height;
		imported.pixelFormat = pixelFormat;
		imported.componentType = NVCV_U8;
		out = imported;
		return true;
	}

	bool HasPendingCudaInputs() const noexcept
	{
		for (const auto& entry : pendingCudaInputs) {
			if (entry.inUse) {
				return true;
			}
		}
		return false;
	}

	void ReleasePendingCudaInputSlot(PendingCudaInput& entry, bool cudaContextValid)
	{
		if (cudaContextValid && entry.doneEvent && CuEventDestroy) {
			CuEventDestroy(entry.doneEvent);
		}
		entry.doneEvent = nullptr;
		entry.owner.reset();
		entry.image = {};
		entry.sequence = 0;
		entry.inUse = false;
	}

	void DrainPendingCudaInputs(bool waitAll)
	{
		for (auto& entry : pendingCudaInputs) {
			if (!entry.inUse) {
				continue;
			}
			bool done = true;
			if (entry.doneEvent) {
				if (waitAll) {
					if (CuEventSynchronize) {
						CuEventSynchronize(entry.doneEvent);
					} else if (stream && CuStreamSynchronize) {
						CuStreamSynchronize(stream);
					}
					done = true;
				} else if (CuEventQuery) {
					done = CuEventQuery(entry.doneEvent) != CUDA_ERROR_NOT_READY;
				}
			}
			if (done) {
				ReleasePendingCudaInputSlot(entry, true);
			}
		}
	}

	PendingCudaInput* WaitForOldestPendingCudaInput()
	{
		PendingCudaInput* oldest = nullptr;
		for (auto& entry : pendingCudaInputs) {
			if (entry.inUse && (!oldest || entry.sequence < oldest->sequence)) {
				oldest = &entry;
			}
		}
		if (!oldest) {
			return &pendingCudaInputs[0];
		}
		if (oldest->doneEvent) {
			if (CuEventSynchronize) {
				CuEventSynchronize(oldest->doneEvent);
			} else if (stream && CuStreamSynchronize) {
				CuStreamSynchronize(stream);
			}
		}
		ReleasePendingCudaInputSlot(*oldest, true);
		return oldest;
	}

	PendingCudaInput* AcquireCudaInputSlot()
	{
		DrainPendingCudaInputs(false);
		for (auto& entry : pendingCudaInputs) {
			if (!entry.inUse) {
				return &entry;
			}
		}
		return WaitForOldestPendingCudaInput();
	}

	bool EnsureGpuTimingEvents()
	{
		if (gpuTimingStartEvent && gpuTimingEndEvent) {
			return true;
		}
		if (!streamUsesPrimaryContext || !CuEventCreate || !CuEventDestroy || !CuEventRecord
				|| !CuEventQuery || !CuEventElapsedTime) {
			return false;
		}
		if (CuEventCreate(&gpuTimingStartEvent, 0) != CUDA_SUCCESS || !gpuTimingStartEvent) {
			gpuTimingStartEvent = nullptr;
			return false;
		}
		if (CuEventCreate(&gpuTimingEndEvent, 0) != CUDA_SUCCESS || !gpuTimingEndEvent) {
			CuEventDestroy(gpuTimingStartEvent);
			gpuTimingStartEvent = nullptr;
			gpuTimingEndEvent = nullptr;
			return false;
		}
		return true;
	}

	void DestroyGpuTimingEvents()
	{
		if (CuEventDestroy) {
			if (gpuTimingEndEvent) {
				CuEventDestroy(gpuTimingEndEvent);
			}
			if (gpuTimingStartEvent) {
				CuEventDestroy(gpuTimingStartEvent);
			}
		}
		gpuTimingStartEvent = nullptr;
		gpuTimingEndEvent = nullptr;
		gpuTimingPending = false;
		gpuTimingSampleValid = false;
		lastGpuTimingMs = 0.0;
		lastGpuCompletionLagMs = 0.0;
		gpuTimingPendingPolls = 0;
		lastGpuTimingPendingPolls = 0;
		gpuTimingSubmittedAt = {};
		gpuTiming.Clear();
		graphicsInputWaitTiming.Clear();
	}

	void PollGpuTiming()
	{
		if (!gpuTimingPending || !gpuTimingEndEvent || !CuEventQuery || !CuEventElapsedTime) {
			return;
		}

		const CUresult queryResult = CuEventQuery(gpuTimingEndEvent);
		if (queryResult == CUDA_ERROR_NOT_READY) {
			++gpuTimingPendingPolls;
			return;
		}
		if (queryResult != CUDA_SUCCESS) {
			gpuTimingPending = false;
			return;
		}

		float elapsedMs = 0.0f;
		if (CuEventElapsedTime(&elapsedMs, gpuTimingStartEvent, gpuTimingEndEvent) == CUDA_SUCCESS) {
			lastGpuTimingMs = elapsedMs;
			lastGpuCompletionLagMs = std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - gpuTimingSubmittedAt).count();
			lastGpuTimingPendingPolls = gpuTimingPendingPolls;
			gpuTimingSampleValid = true;
			gpuTiming.AddMicroseconds(static_cast<uint64_t>(elapsedMs * 1000.0f));
		}
		gpuTimingPending = false;
		gpuTimingPendingPolls = 0;
	}

	bool BeginGpuTiming()
	{
		PollGpuTiming();
		if (gpuTimingPending || !EnsureGpuTimingEvents()) {
			return false;
		}
		return CuEventRecord(gpuTimingStartEvent, stream) == CUDA_SUCCESS;
	}

	void EndGpuTiming(const bool started)
	{
		if (!started || !gpuTimingEndEvent || !CuEventRecord) {
			return;
		}
		if (CuEventRecord(gpuTimingEndEvent, stream) == CUDA_SUCCESS) {
			gpuTimingPending = true;
			gpuTimingPendingPolls = 0;
			gpuTimingSubmittedAt = std::chrono::steady_clock::now();
		}
	}

	bool GetCudaDeviceForD3DDevice(ID3D11Device* device, CUdevice& cudaDevice)
	{
		cudaDevice = -1;
		if (!device || !LoadCudaDriver()) {
			return false;
		}
		CComPtr<IDXGIDevice> dxgiDevice;
		if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
			return false;
		}
		CComPtr<IDXGIAdapter> adapter;
		if (FAILED(dxgiDevice->GetAdapter(&adapter))) {
			return false;
		}
		return CuD3D11GetDevice(&cudaDevice, adapter) == CUDA_SUCCESS;
	}

	bool GetCudaDeviceForTexture(ID3D11Texture2D* texture, CUdevice& cudaDevice)
	{
		CComPtr<ID3D11Device> device;
		if (texture) texture->GetDevice(&device);
		return GetCudaDeviceForD3DDevice(device, cudaDevice);
	}

	bool ActivatePrimaryCudaContext(CUcontext& previousContext)
	{
		previousContext = nullptr;
		if (!streamUsesPrimaryContext) {
			return true;
		}
		if (!primaryCudaContext || !CuCtxGetCurrent || !CuCtxSetCurrent
				|| CuCtxGetCurrent(&previousContext) != CUDA_SUCCESS) {
			return false;
		}
		return previousContext == primaryCudaContext
			|| CuCtxSetCurrent(primaryCudaContext) == CUDA_SUCCESS;
	}

	void RestoreCudaContext(CUcontext previousContext)
	{
		if (CuCtxSetCurrent) {
			CuCtxSetCurrent(previousContext);
		}
	}

	class PrimaryCudaContextScope final
	{
	public:
		explicit PrimaryCudaContextScope(Impl& owner) noexcept
			: m_owner(owner)
			, m_required(owner.streamUsesPrimaryContext)
		{
			m_valid = m_owner.ActivatePrimaryCudaContext(m_previousContext);
		}

		~PrimaryCudaContextScope()
		{
			if (m_valid && m_required) {
				m_owner.RestoreCudaContext(m_previousContext);
			}
		}

		bool IsValid() const noexcept { return m_valid; }

	private:
		Impl& m_owner;
		CUcontext m_previousContext = nullptr;
		bool m_required = false;
		bool m_valid = false;
	};

	HRESULT WaitForGraphicsInput(ID3D11DeviceContext* context)
	{
		// Finish graphics/video work BEFORE CUDA mapping, not after the upload
		// or effect. Required for paused seeks; playback A/B builds also use it.
		// Never wait with the D3D11 interop lock held: other workers may need
		// it to complete GPU work.
		constexpr DWORD timeoutMs = 250;
		CComPtr<ID3D11DeviceContext3> context3;
		if (SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context3)))) {
			HANDLE ready = nullptr;
			const HRESULT acquireHr = graphicsInputCompletion.Acquire(ready);
			if (FAILED(acquireHr)) return acquireHr;
			{
				D3D11InteropLock interopLock(d3dMultithread);
				ID3D11ShaderResourceView* nullViews[3] = {};
				context->PSSetShaderResources(0, std::size(nullViews), nullViews);
				context->OMSetRenderTargets(0, nullptr, nullptr);
				// Include video processing and any shader/copy work producing
				// this input, rather than fence only the 3D queue.
				graphicsInputCompletion.MarkPending();
				context3->Flush1(D3D11_CONTEXT_TYPE_ALL, ready);
			}
			return graphicsInputCompletion.Wait(timeoutMs);
		}

		// Compatibility fallback for runtimes without DeviceContext3. The query
		// is local to this call, so a late completion after timeout cannot satisfy
		// a future seek's wait.
		CComPtr<ID3D11Device> device;
		context->GetDevice(&device);
		CComPtr<ID3D11Query> ready;
		const D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
		HRESULT hr = device->CreateQuery(&desc, &ready);
		if (FAILED(hr)) {
			return hr;
		}
		{
			D3D11InteropLock interopLock(d3dMultithread);
			ID3D11ShaderResourceView* nullViews[3] = {};
			context->PSSetShaderResources(0, std::size(nullViews), nullViews);
			context->OMSetRenderTargets(0, nullptr, nullptr);
			context->End(ready);
			context->Flush();
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
		for (;;) {
			{
				D3D11InteropLock interopLock(d3dMultithread);
				hr = context->GetData(ready, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
			}
			if (hr != S_FALSE) {
				return hr;
			}
			if (std::chrono::steady_clock::now() >= deadline) {
				return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
			}
			Sleep(1);
		}
	}

	void SetError(const wchar_t* operation, NvCV_Status code)
	{
		std::wstring detail;
		if (NvCV_GetErrorStringFromCode) {
			detail = Utf8ToWide(NvCV_GetErrorStringFromCode(code));
		}
		if (detail.empty()) {
			status = std::format(L"{} failed ({})", operation, code);
		} else {
			status = std::format(L"{} failed: {} ({})", operation, detail, code);
		}
		DLog(L"NVIDIA Maxine VSR: {}", status);
	}

	void UpdateRuntimeInfo()
	{
		if (!sdkVersion || runtimeDirectory.empty()) {
			return;
		}
		const std::wstring gpuInfo = selectedGPU >= 0
			? std::format(L" (GPU {})", selectedGPU)
			: std::wstring(L" (GPU auto)");
		std::wstring streamInfo;
		if (stream) {
			if (streamUsesPrimaryContext) {
				streamInfo = streamPriorityKnown
					? std::format(L", CUDA primary stream priority {}", streamPriority)
					: L", CUDA primary stream";
			} else {
				streamInfo = L", SDK CUDA stream";
			}
		}
		runtimeInfo = std::format(L"{}.{}.{} from {}{}{}",
			(sdkVersion >> 24) & 0xff,
			(sdkVersion >> 16) & 0xff,
			(sdkVersion >> 8) & 0xff,
			runtimeDirectory, gpuInfo, streamInfo);
	}

	bool GetAdapterLuid(ID3D11Texture2D* texture, LUID& adapterLuid)
	{
		if (!texture) {
			return false;
		}

		CComPtr<ID3D11Device> device;
		texture->GetDevice(&device);
		if (!device) {
			return false;
		}

		CComPtr<IDXGIDevice> dxgiDevice;
		if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) {
			return false;
		}

		CComPtr<IDXGIAdapter> adapter;
		if (FAILED(dxgiDevice->GetAdapter(&adapter))) {
			return false;
		}

		DXGI_ADAPTER_DESC desc = {};
		if (FAILED(adapter->GetDesc(&desc))) {
			return false;
		}

		adapterLuid = desc.AdapterLuid;
		return true;
	}

	bool CreateEffectStream(ID3D11Texture2D* input, int requestedGPU)
	{
		if (stream) {
			return true;
		}

		CUdevice cudaDevice = -1;
		if (GetCudaDeviceForTexture(input, cudaDevice)
				&& (requestedGPU < 0 || requestedGPU == cudaDevice)) {
			CUcontext retainedContext = nullptr;
			if (CuDevicePrimaryCtxRetain(&retainedContext, cudaDevice) == CUDA_SUCCESS && retainedContext) {
				CUcontext previousContext = nullptr;
				const bool gotCurrent = CuCtxGetCurrent(&previousContext) == CUDA_SUCCESS;
				const bool activated = gotCurrent
					&& (previousContext == retainedContext || CuCtxSetCurrent(retainedContext) == CUDA_SUCCESS);
				CUstream primaryStream = nullptr;
				bool priorityKnown = false;
				int selectedPriority = 0;
				bool created = false;
				if (activated) {
					// SDK 1.3's native VSR work is not fully ordered on a nonblocking
					// stream in our changing-frame probes. A blocking stream orders
					// its conversion with legacy-default work without a context-wide
					// drain. RIFE keeps its independent nonblocking worker streams.
					const unsigned streamFlags = ((sdkVersion >> 24) & 0xff) == 1
						&& ((sdkVersion >> 16) & 0xff) >= 3 ? 0 : CU_STREAM_NON_BLOCKING;
					int leastPriority = 0;
					int greatestPriority = 0;
					if (CuCtxGetStreamPriorityRange && CuStreamCreateWithPriority
							&& CuCtxGetStreamPriorityRange(&leastPriority, &greatestPriority) == CUDA_SUCCESS) {
						// RIFE inference feeds presentation, so keep Maxine at
						// the context's normal/least priority while RIFE uses
						// greatest priority. Otherwise repeated presentation
						// work can occupy the GPU long enough that a queued RIFE
						// stream does not reach its start event for multiple
						// frame intervals.
						selectedPriority = leastPriority;
						created = CuStreamCreateWithPriority(
							&primaryStream, streamFlags, selectedPriority) == CUDA_SUCCESS
							&& primaryStream;
						priorityKnown = created;
					}
					if (!created) {
						created = CuStreamCreate(&primaryStream, streamFlags) == CUDA_SUCCESS
							&& primaryStream;
					}
				}
				if (gotCurrent && previousContext != retainedContext) {
					CuCtxSetCurrent(previousContext);
				}

				if (created) {
					stream = primaryStream;
					primaryCudaContext = retainedContext;
					primaryCudaDevice = cudaDevice;
					streamUsesPrimaryContext = true;
					streamPriorityKnown = priorityKnown;
					streamPriority = selectedPriority;
					UpdateRuntimeInfo();
					DLog(L"NVIDIA Maxine VSR: using CUDA primary-context stream on device {}{}",
						cudaDevice, priorityKnown ? std::format(L" at priority {}", selectedPriority) : std::wstring());
					return true;
				}
				CuDevicePrimaryCtxRelease(cudaDevice);
			}
		}

		const NvCV_Status code = NvVFX_CudaStreamCreate(&stream);
		if (code != NVCV_SUCCESS) {
			SetError(L"NvVFX_CudaStreamCreate", code);
			stream = nullptr;
			return false;
		}
		streamUsesPrimaryContext = false;
		streamPriorityKnown = false;
		streamPriority = 0;
		primaryCudaContext = nullptr;
		primaryCudaDevice = -1;
		UpdateRuntimeInfo();
		DLog(L"NVIDIA Maxine VSR: using SDK-created CUDA stream");
		return true;
	}

	void DestroyEffectStream()
	{
		if (!stream) {
			return;
		}

		if (streamUsesPrimaryContext) {
			CUcontext previousContext = nullptr;
			const bool activated = ActivatePrimaryCudaContext(previousContext);
			if (activated) {
				DestroyGpuTimingEvents();
			}
			if (activated && CuStreamDestroy) {
				CuStreamDestroy(stream);
			}
			if (activated) {
				RestoreCudaContext(previousContext);
			}
			stream = nullptr;
			streamUsesPrimaryContext = false;
			streamPriorityKnown = false;
			streamPriority = 0;
			primaryCudaContext = nullptr;
			if (primaryCudaDevice >= 0 && CuDevicePrimaryCtxRelease) {
				CuDevicePrimaryCtxRelease(primaryCudaDevice);
			}
			primaryCudaDevice = -1;
			UpdateRuntimeInfo();
			return;
		}

		if (NvVFX_CudaStreamDestroy) {
			NvVFX_CudaStreamDestroy(stream);
		}
		stream = nullptr;
		streamPriorityKnown = false;
		streamPriority = 0;
		UpdateRuntimeInfo();
	}

	void ReleaseD3DImages()
	{
		PrimaryCudaContextScope cudaContext(*this);
		if (cudaContext.IsValid()) {
			if ((extInput.IsValid() || extOutput.IsValid() || HasPendingCudaInputs())
					&& stream && CuStreamSynchronize) {
				CuStreamSynchronize(stream);
			}
			DrainPendingCudaInputs(true);
			DestroyExternalSurface(extInput);
			DestroyExternalSurface(extOutput);
			DestroyExternalFences();
			{
				D3D11InteropLock interopLock(d3dMultithread);
				if (NvCVImage_Dealloc) {
					if (d3dInputRegistered) NvCVImage_Dealloc(&d3dInput);
					if (d3dSecondRegistered) NvCVImage_Dealloc(&d3dSecond);
					if (d3dOutputRegistered) NvCVImage_Dealloc(&d3dOutput);
				}
			}
		} else {
			for (auto& entry : pendingCudaInputs) {
				ReleasePendingCudaInputSlot(entry, false);
			}
			extInput = {};
			extOutput = {};
			if (extFences.hD3dToCuda) {
				CloseHandle(extFences.hD3dToCuda);
			}
			if (extFences.hCudaToD3d) {
				CloseHandle(extFences.hCudaToD3d);
			}
			extFences = {};
		}
		d3dInput = {};
		d3dSecond = {};
		d3dOutput = {};
		d3dInputRegistered = false;
		d3dSecondRegistered = false;
		d3dOutputRegistered = false;
		attachedInputWidth = 0;
		attachedInputHeight = 0;
		attachedInputFormat = NVCV_FORMAT_UNKNOWN;
		attachedInputType = NVCV_TYPE_UNKNOWN;
		attachedOutputWidth = 0;
		attachedOutputHeight = 0;
		attachedOutputFormat = NVCV_FORMAT_UNKNOWN;
		attachedOutputType = NVCV_TYPE_UNKNOWN;
		inputTexture.Release();
		outputTexture.Release();
		attachedAllowExtMem = false;
		graphicsInputCompletion.Clear();
		d3dMultithread.Release();
	}

	void ReleaseGpuImages()
	{
		PrimaryCudaContextScope cudaContext(*this);
		if (!cudaContext.IsValid()) {
			return;
		}
		if (NvCVImage_Dealloc) {
			NvCVImage_Dealloc(&gpuInput);
			NvCVImage_Dealloc(&gpuSecond);
			NvCVImage_Dealloc(&gpuOutput);
		}
		gpuInput = {};
		gpuSecond = {};
		gpuOutput = {};
	}

	void ReleaseImages()
	{
		ReleaseD3DImages();
		ReleaseGpuImages();
	}

	bool AttachD3DImages(ID3D11Texture2D* input, ID3D11Texture2D* output, bool allowExternalMemory = false)
	{
		if (inputTexture == input && outputTexture == output && attachedAllowExtMem == allowExternalMemory) {
			return true;
		}

		ReleaseD3DImages();
		PrimaryCudaContextScope cudaContext(*this);
		if (!cudaContext.IsValid()) {
			status = L"Could not activate the CUDA primary context for Maxine D3D11 interop";
			DLog(L"NVIDIA Maxine VSR: {}", status);
			return false;
		}

		CComPtr<ID3D11Device> inputDevice;
		CComPtr<ID3D11Device> outputDevice;
		input->GetDevice(&inputDevice);
		output->GetDevice(&outputDevice);
		if (!inputDevice || inputDevice != outputDevice) {
			status = L"Maxine input and output textures must use the same D3D11 device";
			DLog(L"NVIDIA Maxine VSR: {}", status);
			return false;
		}
		CComPtr<ID3D11DeviceContext> immediateContext;
		inputDevice->GetImmediateContext(&immediateContext);
		if (!immediateContext || FAILED(immediateContext->QueryInterface(IID_PPV_ARGS(&d3dMultithread)))) {
			status = L"Could not acquire D3D11 multithread protection for Maxine interop";
			DLog(L"NVIDIA Maxine VSR: {}", status);
			d3dMultithread.Release();
			return false;
		}
		d3dMultithread->SetMultithreadProtected(TRUE);

		if (allowExternalMemory && EnsureExternalFences(inputDevice)) {
			if (TryImportSharedTexture(output, true, extOutput)) {
				TryImportSharedTexture(input, false, extInput);
			} else {
				DestroyExternalFences();
			}
		}

		NvCV_Status code = NVCV_SUCCESS;
		bool inputInitialized = extInput.IsValid();
		if (!extInput.IsValid() || !extOutput.IsValid()) {
			D3D11InteropLock interopLock(d3dMultithread);
			if (!extInput.IsValid()) {
				code = NvCVImage_InitFromD3D11Texture(&d3dInput, input);
				if (code == NVCV_SUCCESS) {
					d3dInputRegistered = true;
					inputInitialized = true;
				}
			}
			if (code == NVCV_SUCCESS && !extOutput.IsValid()) {
				code = NvCVImage_InitFromD3D11Texture(&d3dOutput, output);
				if (code == NVCV_SUCCESS) {
					d3dOutputRegistered = true;
				}
			}
		}
		if (code != NVCV_SUCCESS) {
			SetError(inputInitialized ? L"NvCVImage_InitFromD3D11Texture(output)"
				: L"NvCVImage_InitFromD3D11Texture(input)", code);
			ReleaseD3DImages();
			return false;
		}

		const auto is8Bit = [](NvCVImage_PixelFormat pf, NvCVImage_ComponentType ct, unsigned planar) {
			return (pf == NVCV_RGBA || pf == NVCV_BGRA)
				&& ct == NVCV_U8 && planar == NVCV_INTERLEAVED;
		};
		const auto is10Bit = [](ID3D11Texture2D* texture, NvCVImage_ComponentType ct, unsigned planar) {
			D3D11_TEXTURE2D_DESC desc = {};
			texture->GetDesc(&desc);
			return desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM
				&& ct == NVCV_P32 && planar == NVCV_INTERLEAVED;
		};

		const unsigned inW = extInput.IsValid() ? extInput.width : d3dInput.width;
		const unsigned inH = extInput.IsValid() ? extInput.height : d3dInput.height;
		const NvCVImage_PixelFormat inFmt = extInput.IsValid() ? extInput.pixelFormat : d3dInput.pixelFormat;
		const NvCVImage_ComponentType inType = extInput.IsValid() ? extInput.componentType : d3dInput.componentType;
		const unsigned inPlanar = extInput.IsValid() ? NVCV_INTERLEAVED : d3dInput.planar;

		const unsigned outW = extOutput.IsValid() ? extOutput.width : d3dOutput.width;
		const unsigned outH = extOutput.IsValid() ? extOutput.height : d3dOutput.height;
		const NvCVImage_PixelFormat outFmt = extOutput.IsValid() ? extOutput.pixelFormat : d3dOutput.pixelFormat;
		const NvCVImage_ComponentType outType = extOutput.IsValid() ? extOutput.componentType : d3dOutput.componentType;
		const unsigned outPlanar = extOutput.IsValid() ? NVCV_INTERLEAVED : d3dOutput.planar;

		if (!(is8Bit(inFmt, inType, inPlanar) && is8Bit(outFmt, outType, outPlanar))
				&& !(is10Bit(input, inType, inPlanar) && is10Bit(output, outType, outPlanar))) {
			status = L"Maxine requires matching 8-bit RGBA/BGRA or packed 10-bit RGB textures";
			DLog(L"NVIDIA Maxine VSR: {}", status);
			ReleaseD3DImages();
			return false;
		}

		attachedInputWidth = inW;
		attachedInputHeight = inH;
		attachedInputFormat = inFmt;
		attachedInputType = inType;
		attachedOutputWidth = outW;
		attachedOutputHeight = outH;
		attachedOutputFormat = outFmt;
		attachedOutputType = outType;
		inputTexture = input;
		outputTexture = output;
		attachedAllowExtMem = allowExternalMemory;
		return true;
	}

	bool AllocateGpuImages()
	{
		ReleaseGpuImages();
		PrimaryCudaContextScope cudaContext(*this);
		if (!cudaContext.IsValid()) {
			status = L"Could not activate the CUDA primary context for Maxine GPU buffers";
			DLog(L"NVIDIA Maxine VSR: {}", status);
			return false;
		}

		NvCV_Status code = NvCVImage_Alloc(&gpuInput, attachedInputWidth, attachedInputHeight, attachedInputFormat,
			attachedInputType, NVCV_INTERLEAVED, NVCV_GPU, 32);
		if (code != NVCV_SUCCESS) {
			SetError(L"NvCVImage_Alloc(input)", code);
			ReleaseGpuImages();
			return false;
		}

		code = NvCVImage_Alloc(&gpuOutput, attachedOutputWidth, attachedOutputHeight, attachedOutputFormat,
			attachedOutputType, NVCV_INTERLEAVED, NVCV_GPU, 32);
		if (code != NVCV_SUCCESS) {
			SetError(L"NvCVImage_Alloc(output)", code);
			ReleaseGpuImages();
			return false;
		}

		return true;
	}

	void ResetEffect()
	{
		// Never destroy an effect, its images, context or DLLs while Load uses it.
		cancelModelLoad.store(true, std::memory_order_release);
		if (modelLoadThread.joinable()) modelLoadThread.join();
		cancelModelLoad.store(false, std::memory_order_relaxed);
		modelLoadDone.store(false, std::memory_order_relaxed);
		modelReady = false;
		runFailure.Clear();
		if (effect && NvVFX_DestroyEffect) {
			std::lock_guard cudaLifecycleLock(SharedCudaLifecycleMutex());
			PrimaryCudaContextScope cudaContext(*this);
			if (cudaContext.IsValid()) {
				if (stream && CuStreamSynchronize) {
					CuStreamSynchronize(stream);
				}
				DrainPendingCudaInputs(true);
				NvVFX_DestroyEffect(effect);
			}
		}
		effect = nullptr;
		cudaInputBound = false;
		ReleaseImages();
		DestroyEffectStream();
		quality = 0;
		appliedStrengthPercent = 100;
		appliedStrengthMode = 0;
		strengthAvailable = false;
		strengthRejected = false;
		strengthRejectedMode = 0;
		failed = false;
		effectAdapterLuid = {};
		effectAdapterLuidValid = false;
	}

	void UnloadRuntime()
	{
		ResetEffect();
		NvVFX_SetF32 = nullptr;

		for (auto it = hRuntimeDependencies.rbegin(); it != hRuntimeDependencies.rend(); ++it) {
			if (*it) {
				FreeLibrary(*it);
			}
		}
		hRuntimeDependencies.clear();

		if (hNvVideoEffects) {
			FreeLibrary(hNvVideoEffects);
			hNvVideoEffects = nullptr;
		}
		if (hNvCVImage) {
			FreeLibrary(hNvCVImage);
			hNvCVImage = nullptr;
		}
		if (hCudaDriver) {
			FreeLibrary(hCudaDriver);
			hCudaDriver = nullptr;
		}
		CuInit = nullptr;
		CuD3D11GetDevice = nullptr;
		CuDevicePrimaryCtxRetain = nullptr;
		CuDevicePrimaryCtxRelease = nullptr;
		CuCtxGetCurrent = nullptr;
		CuCtxSetCurrent = nullptr;
		CuCtxGetStreamPriorityRange = nullptr;
		CuStreamCreate = nullptr;
		CuStreamCreateWithPriority = nullptr;
		CuStreamDestroy = nullptr;
		CuStreamSynchronize = nullptr;
		CuPointerGetAttribute = nullptr;
		CuEventCreate = nullptr;
		CuEventDestroy = nullptr;
		CuEventRecord = nullptr;
		CuEventQuery = nullptr;
		CuEventSynchronize = nullptr;
		CuEventElapsedTime = nullptr;
		CuMemcpy2DAsync = nullptr;
		CuImportExternalMemory = nullptr;
		CuDestroyExternalMemory = nullptr;
		CuExternalMemoryGetMappedMipmappedArray = nullptr;
		CuMipmappedArrayGetLevel = nullptr;
		CuMipmappedArrayDestroy = nullptr;
		CuImportExternalSemaphore = nullptr;
		CuDestroyExternalSemaphore = nullptr;
		CuWaitExternalSemaphoresAsync = nullptr;
		CuSignalExternalSemaphoresAsync = nullptr;
		runtimeDirectory.clear();
		runtimeInfo.clear();
	}

	bool LoadRuntime(bool frameGeneration = false)
	{
		if (hNvCVImage && hNvVideoEffects) {
			return true;
		}
		if (runtimeAttempted) {
			return false;
		}
		runtimeAttempted = true;

		static constexpr std::array<const wchar_t*, 12> optionalDependencies = {
			L"nppc64_12.dll",
			L"nppial64_12.dll",
			L"nppicc64_12.dll",
			L"nppidei64_12.dll",
			L"nppif64_12.dll",
			L"nppig64_12.dll",
			L"nppim64_12.dll",
			L"nppist64_12.dll",
			L"nppitc64_12.dll",
			L"nvinfer_10.dll",
			L"nvinfer_plugin_10.dll",
			L"nvonnxparser_10.dll",
		};

		// The search covers every PATH entry. Use the non-throwing overload so an
		// unreadable entry (a drive with no media, an offline share, access
		// denied) is skipped like a missing one instead of throwing.
		const auto IsFile = [](const std::filesystem::path& path) {
			std::error_code error;
			return std::filesystem::is_regular_file(path, error);
		};
		const auto featureName = frameGeneration ? L"nvVFXVideoFrameGeneration.dll" : L"nvVFXVideoSuperRes.dll";
		for (const auto& directory : GetRuntimeSearchDirectories()) {
			const std::filesystem::path base(directory);
			const auto imagePath = base / L"NVCVImage.dll";
			const auto effectsPath = base / L"NVVideoEffects.dll";
			const auto ngxRuntimePath = base / L"nvngxruntime.dll";
			const auto ngxVsrPath = base / L"nvngx_vsr.dll";
			const auto featurePath = base / featureName;

			// Core-only/older Maxine installations expose NvVFX_CreateEffect but
			// cannot create the modern VideoSuperRes selector. Skip them.
			if (!IsFile(imagePath)
					|| !IsFile(effectsPath)
					|| !IsFile(ngxRuntimePath)
					|| (!frameGeneration && !IsFile(ngxVsrPath))
					|| !IsFile(featurePath)) {
				continue;
			}

			std::vector<HMODULE> dependencies;
			auto LoadDependency = [&](const wchar_t* filename, bool required) {
				const auto dependencyPath = base / filename;
				if (!IsFile(dependencyPath)) {
					return !required;
				}
				HMODULE module = LoadRuntimeLibrary(directory, filename);
				if (!module) {
					return !required;
				}
				dependencies.push_back(module);
				return true;
			};

			for (const wchar_t* dependency : optionalDependencies) {
				LoadDependency(dependency, false);
			}

			HMODULE imageModule = LoadRuntimeLibrary(directory, L"NVCVImage.dll");
			HMODULE ngxRuntimeModule = LoadRuntimeLibrary(directory, L"nvngxruntime.dll");
			HMODULE effectsModule = LoadRuntimeLibrary(directory, L"NVVideoEffects.dll");
			HMODULE ngxVsrModule = frameGeneration ? nullptr : LoadRuntimeLibrary(directory, L"nvngx_vsr.dll");
			HMODULE featureModule = LoadRuntimeLibrary(directory, featureName);

			if (imageModule && ngxRuntimeModule && effectsModule && (frameGeneration || ngxVsrModule) && featureModule) {
				hNvCVImage = imageModule;
				hNvVideoEffects = effectsModule;
				dependencies.push_back(ngxRuntimeModule);
				if (ngxVsrModule) dependencies.push_back(ngxVsrModule);
				dependencies.push_back(featureModule);
				hRuntimeDependencies = std::move(dependencies);
				runtimeDirectory = directory;
				// Keep the runtime (TensorRT, NPP, NGX and the effect DLLs) loaded
				// for the rest of the process. Every new file creates a new
				// renderer, and reloading these on the render path delayed the
				// start of playback; UnloadRuntime's FreeLibrary calls become no-ops.
				PinLoadedModule(hNvCVImage);
				PinLoadedModule(hNvVideoEffects);
				for (HMODULE module : hRuntimeDependencies) PinLoadedModule(module);
				break;
			}

			if (featureModule) FreeLibrary(featureModule);
			if (ngxVsrModule) FreeLibrary(ngxVsrModule);
			if (effectsModule) FreeLibrary(effectsModule);
			if (ngxRuntimeModule) FreeLibrary(ngxRuntimeModule);
			if (imageModule) FreeLibrary(imageModule);
			for (auto it = dependencies.rbegin(); it != dependencies.rend(); ++it) {
				FreeLibrary(*it);
			}
		}

		if (!hNvCVImage || !hNvVideoEffects) {
			status = frameGeneration ? L"Maxine Video Frame Generation runtime not found"
				: L"Compatible VideoSuperRes runtime not found; set NV_VIDEO_EFFECTS_PATH to the nvvfx\\libs directory";
			return false;
		}

		const bool ok =
			LoadProc(hNvVideoEffects, "NvVFX_GetVersion", NvVFX_GetVersion) &&
			LoadProc(hNvVideoEffects, "NvVFX_CreateEffect", NvVFX_CreateEffect) &&
			LoadProc(hNvVideoEffects, "NvVFX_DestroyEffect", NvVFX_DestroyEffect) &&
			LoadProc(hNvVideoEffects, "NvVFX_SetU32", NvVFX_SetU32) &&
			LoadProc(hNvVideoEffects, "NvVFX_SetImage", NvVFX_SetImage) &&
			LoadProc(hNvVideoEffects, "NvVFX_SetCudaStream", NvVFX_SetCudaStream) &&
			LoadProc(hNvVideoEffects, "NvVFX_Load", NvVFX_Load) &&
			LoadProc(hNvVideoEffects, "NvVFX_Run", NvVFX_Run) &&
			LoadProc(hNvVideoEffects, "NvVFX_CudaStreamCreate", NvVFX_CudaStreamCreate) &&
			LoadProc(hNvVideoEffects, "NvVFX_CudaStreamDestroy", NvVFX_CudaStreamDestroy) &&
			LoadProc(hNvCVImage, "NvCVImage_Alloc", NvCVImage_Alloc) &&
			LoadProc(hNvCVImage, "NvCVImage_Dealloc", NvCVImage_Dealloc) &&
			LoadProc(hNvCVImage, "NvCVImage_Transfer", NvCVImage_Transfer) &&
			LoadProc(hNvCVImage, "NvCVImage_InitFromD3D11Texture", NvCVImage_InitFromD3D11Texture) &&
			LoadProc(hNvCVImage, "NvCVImage_MapResource", NvCVImage_MapResource) &&
			LoadProc(hNvCVImage, "NvCVImage_UnmapResource", NvCVImage_UnmapResource);

		LoadProc(hNvVideoEffects, "NvVFX_SetS32", NvVFX_SetS32);
		LoadProc(hNvVideoEffects, "NvVFX_SetF32", NvVFX_SetF32);
		LoadProc(hNvCVImage, "NvCV_GetErrorStringFromCode", NvCV_GetErrorStringFromCode);

		if (!ok) {
			status = std::format(L"VideoSuperRes runtime at {} is missing required exports", runtimeDirectory);
			UnloadRuntime();
			return false;
		}

		const NvCV_Status versionStatus = NvVFX_GetVersion(&sdkVersion);
		if (versionStatus != NVCV_SUCCESS) {
			SetError(L"NvVFX_GetVersion", versionStatus);
			UnloadRuntime();
			return false;
		}

		if (selectedGPU >= 0) {
			if (!NvVFX_SetS32) {
				status = L"This Maxine runtime cannot select a CUDA GPU";
				UnloadRuntime();
				return false;
			}
			const NvCV_Status gpuStatus = NvVFX_SetS32(nullptr, "GPU", selectedGPU);
			if (gpuStatus != NVCV_SUCCESS) {
				SetError(L"NvVFX_SetS32(GPU)", gpuStatus);
				UnloadRuntime();
				return false;
			}
		}

		UpdateRuntimeInfo();
		status = std::format(L"Runtime {} loaded", runtimeInfo);
		DLog(L"NVIDIA Maxine VSR: {}", status);
		return true;
	}

	bool UpdateStrength(unsigned mode, int percent)
	{
		requestedStrengthPercent = std::clamp(percent, 0, 100);
		const bool supportedMode = MaxineModeSupportsNativeStrength(mode);
		if (!supportedMode || !NvVFX_SetF32
				|| (strengthRejected && strengthRejectedMode == mode)
				|| ((sdkVersion >> 24) & 0xff) != 1 || ((sdkVersion >> 16) & 0xff) < 3) {
			strengthAvailable = false;
			return true;
		}
		if (strengthAvailable && appliedStrengthPercent == requestedStrengthPercent
				&& appliedStrengthMode == mode) {
			return true;
		}
		// A setting update must not change a still-running effect's parameters.
		// This wait occurs only on creation/strength/mode changes, never each frame.
		if (CuStreamSynchronize && CuStreamSynchronize(stream) != CUDA_SUCCESS) {
			status = L"Could not complete Maxine before updating VSR strength";
			return false;
		}
		const NvCV_Status code = NvVFX_SetF32(effect, "Strength", requestedStrengthPercent / 100.0f);
		if (code == -2) {
			strengthRejected = true;
			strengthRejectedMode = mode;
			strengthAvailable = false;
			return true;
		}
		if (code != NVCV_SUCCESS) {
			SetError(L"NvVFX_SetF32(Strength)", code);
			return false;
		}
		appliedStrengthPercent = requestedStrengthPercent;
		appliedStrengthMode = mode;
		strengthAvailable = true;
		return true;
	}

	bool EnsureEffect(ID3D11Texture2D* input, ID3D11Texture2D* output, unsigned requestedMode,
			int requestedGPU, MaxineRunBinding& runBinding, bool allowExternalMemory)
	{
		if (modelLoadThread.joinable()) {
			// Do not wait under the renderer lock. The caller draws the current
			// source image through the normal resize path during initialization.
			if (!modelLoadDone.load(std::memory_order_acquire)) {
				status = L"Model loading in background; normal resize";
				return false;
			}
			modelLoadThread.join();
			if (modelLoadResult != NVCV_SUCCESS) {
				SetError(L"NvVFX_Load(background)", modelLoadResult);
				ResetEffect();
				failed = true;
				return false;
			}
			modelReady = true;
		}

		if (requestedGPU != selectedGPU) {
			UnloadRuntime();
			runtimeAttempted = false;
			selectedGPU = requestedGPU;
		}

		if (!LoadRuntime()) {
			return false;
		}

		LUID inputAdapterLuid = {};
		const bool inputAdapterLuidValid = GetAdapterLuid(input, inputAdapterLuid);
		runBinding.adapter = (static_cast<uint64_t>(static_cast<uint32_t>(inputAdapterLuid.HighPart)) << 32)
			| inputAdapterLuid.LowPart;
		if (failed) {
			if (!inputAdapterLuidValid || !runFailure.HasDifferentBinding(runBinding)) return false;
			failed = false;
			runFailure.Clear();
		}
		const bool effectAdapterMatches = effect && effectAdapterLuidValid && inputAdapterLuidValid
			&& effectAdapterLuid.HighPart == inputAdapterLuid.HighPart
			&& effectAdapterLuid.LowPart == inputAdapterLuid.LowPart;

		if (effect && !effectAdapterMatches) {
			// CUDA models/resources are GPU-specific. Check compatibility before
			// registering the new D3D texture with CUDA interop.
			ResetEffect();
		}

		if (effect) {
			if (!AttachD3DImages(input, output, allowExternalMemory)) {
				ResetEffect();
				failed = true;
				return false;
			}

			const bool gpuImagesMatch = gpuInput.width == attachedInputWidth
				&& gpuInput.height == attachedInputHeight
				&& gpuInput.pixelFormat == attachedInputFormat
				&& gpuInput.componentType == attachedInputType
				&& gpuOutput.width == attachedOutputWidth
				&& gpuOutput.height == attachedOutputHeight
				&& gpuOutput.pixelFormat == attachedOutputFormat
				&& gpuOutput.componentType == attachedOutputType;
			const bool qualityMatches = quality == requestedMode;

			if (gpuImagesMatch && qualityMatches) {
				return true;
			}

			PrimaryCudaContextScope cudaContext(*this);
			if (!cudaContext.IsValid()) {
				status = L"Could not activate the CUDA primary context for Maxine effect update";
				ResetEffect();
				failed = true;
				return false;
			}

			if (!gpuImagesMatch) {
				if (stream && CuStreamSynchronize) {
					CuStreamSynchronize(stream);
				}
				DrainPendingCudaInputs(true);
				cudaInputBound = false;
				if (!AllocateGpuImages()) {
					ResetEffect();
					failed = true;
					return false;
				}

				NvCV_Status code = NvVFX_SetImage(effect, "SrcImage0", &gpuInput);
				if (code == NVCV_SUCCESS) {
					code = NvVFX_SetImage(effect, "DstImage0", &gpuOutput);
				}
				if (code != NVCV_SUCCESS) {
					SetError(L"NvVFX_SetImage(dynamic resize)", code);
					ResetEffect();
				}
			}

			if (effect && !qualityMatches) {
				if (stream && CuStreamSynchronize) {
					CuStreamSynchronize(stream);
				}
				const NvCV_Status code = NvVFX_SetU32(effect, "QualityLevel", requestedMode);
				if (code != NVCV_SUCCESS) {
					SetError(L"NvVFX_SetU32(QualityLevel)", code);
					ResetEffect();
				}
			}

			if (effect) {
				// Current VideoSuperRes supports changing quality and dimensions
				// between runs. The loaded neural model therefore survives media
				// changes; only the GPU work buffers are resized/rebound as needed.
				quality = requestedMode;
				status = std::format(L"Active, quality {}", quality);
				return true;
			}

			// Be conservative with an older/incompatible runtime: if it rejects
			// dynamic rebinding, fall through to the original full effect build.
		}

		if (!CreateEffectStream(input, requestedGPU)) {
			failed = true;
			return false;
		}

		if (!AttachD3DImages(input, output, allowExternalMemory)) {
			ResetEffect();
			failed = true;
			return false;
		}

		if (!AllocateGpuImages()) {
			ResetEffect();
			failed = true;
			return false;
		}

		PrimaryCudaContextScope cudaContext(*this);
		if (!cudaContext.IsValid()) {
			status = L"Could not activate the CUDA primary context for Maxine effect creation";
			ResetEffect();
			failed = true;
			return false;
		}

		NvCV_Status code = NvVFX_CreateEffect("VideoSuperRes", &effect);
		if (code != NVCV_SUCCESS) {
			if (code == -2) {
				status = std::format(L"VideoSuperRes feature did not register in runtime {}.{}.{} at {}",
					(sdkVersion >> 24) & 0xff,
					(sdkVersion >> 16) & 0xff,
					(sdkVersion >> 8) & 0xff,
					runtimeDirectory);
				DLog(L"NVIDIA Maxine VSR: {}", status);
			}
			else {
				SetError(L"NvVFX_CreateEffect(VideoSuperRes)", code);
			}
			ResetEffect();
			failed = true;
			return false;
		}

		const std::array<std::pair<const wchar_t*, NvCV_Status>, 4> setupResults = {{
			{L"NvVFX_SetImage(input)", NvVFX_SetImage(effect, "SrcImage0", &gpuInput)},
			{L"NvVFX_SetImage(output)", NvVFX_SetImage(effect, "DstImage0", &gpuOutput)},
			{L"NvVFX_SetCudaStream", NvVFX_SetCudaStream(effect, "CudaStream", stream)},
			{L"NvVFX_SetU32(QualityLevel)", NvVFX_SetU32(effect, "QualityLevel", requestedMode)},
		}};
		for (const auto& [operation, result] : setupResults) {
			if (result != NVCV_SUCCESS) {
				SetError(operation, result);
				ResetEffect();
				failed = true;
				return false;
			}
		}

		quality = requestedMode;
		effectAdapterLuid = inputAdapterLuid;
		effectAdapterLuidValid = inputAdapterLuidValid;
		if (streamUsesPrimaryContext) {
			// Load uses only the bound CUDA images. Do not retain registrations
			// of presentation textures while other effects/normal resizing use them.
			ReleaseD3DImages();
			cancelModelLoad.store(false, std::memory_order_relaxed);
			modelLoadDone.store(false, std::memory_order_relaxed);
			modelReady = false;
			try {
				modelLoadThread = std::thread([this] {
					try {
						// Serialize against RIFE runtime creation/destruction:
						// NvVFX_Load calls cuCtxSynchronize() on the shared primary
						// context, which fails with cudaError 900 and calls
						// ExitProcess(1) if RIFE is recording a CUDA graph.
						std::lock_guard cudaLifecycleLock(SharedCudaLifecycleMutex());
						if (cancelModelLoad.load(std::memory_order_acquire)) {
							modelLoadResult = -1;
						} else {
							// CUDA current contexts are thread-local. Activate the same
							// retained primary context used by subsequent effect runs.
							PrimaryCudaContextScope cudaContext(*this);
							modelLoadResult = cudaContext.IsValid() ? NvVFX_Load(effect) : -1;
						}
					} catch (...) {
						modelLoadResult = -1;
					}
					modelLoadDone.store(true, std::memory_order_release);
				});
			} catch (const std::exception&) {
				status = L"Could not start Maxine model loader";
				ResetEffect();
				failed = true;
				return false;
			}
			status = L"Model loading in background; normal resize";
			return false;
		}

		// Legacy SDK-owned streams have no retained context to activate on a
		// worker. Preserve their original synchronous initialization behavior.
		{
			std::lock_guard cudaLifecycleLock(SharedCudaLifecycleMutex());
			code = NvVFX_Load(effect);
		}
		if (code != NVCV_SUCCESS) {
			SetError(L"NvVFX_Load", code);
			ResetEffect();
			failed = true;
			return false;
		}

		modelReady = true;
		status = std::format(L"Active, quality {}", quality);
		return true;
	}

#endif // _WIN64
};

#ifdef _WIN64
struct MaxineCudaDeviceInfo {
	int computeCapability = 0;
	uint64_t totalVramBytes = 0;
};

static const std::vector<MaxineCudaDeviceInfo>& GetMaxineCudaDevices()
{
	static const auto devices = [] {
		std::vector<MaxineCudaDeviceInfo> list;
		const HMODULE driver = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (!driver) return list;
		const auto init = reinterpret_cast<int (WINAPI*)(unsigned)>(GetProcAddress(driver, "cuInit"));
		const auto getCount = reinterpret_cast<int (WINAPI*)(int*)>(GetProcAddress(driver, "cuDeviceGetCount"));
		const auto getDevice = reinterpret_cast<int (WINAPI*)(int*, int)>(GetProcAddress(driver, "cuDeviceGet"));
		const auto getAttribute = reinterpret_cast<int (WINAPI*)(int*, int, int)>(GetProcAddress(driver, "cuDeviceGetAttribute"));
		const auto getTotalMem = reinterpret_cast<int (WINAPI*)(size_t*, int)>(GetProcAddress(driver, "cuDeviceTotalMem_v2"));
		int count = 0;
		if (init && getCount && getDevice && getAttribute && init(0) == 0 && getCount(&count) == 0) {
			for (int ordinal = 0; ordinal < count; ++ordinal) {
				int device = 0;
				int major = 0;
				int minor = 0;
				size_t memBytes = 0;
				constexpr int computeCapabilityMajor = 75; // CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR
				constexpr int computeCapabilityMinor = 76;
				MaxineCudaDeviceInfo info{};
				if (getDevice(&device, ordinal) == 0 && getAttribute(&major, computeCapabilityMajor, device) == 0
						&& getAttribute(&minor, computeCapabilityMinor, device) == 0) {
					info.computeCapability = major * 10 + minor;
					if (getTotalMem && getTotalMem(&memBytes, device) == 0) {
						info.totalVramBytes = static_cast<uint64_t>(memBytes);
					}
				}
				list.push_back(info);
			}
		}
		FreeLibrary(driver);
		return list;
	}();
	return devices;
}
#endif

static bool MaxineGpuSupports(int gpuIndex, bool frameGeneration)
{
#ifdef _WIN64
	// CUDA ordinals match the Maxine GPU picker. Auto can choose any CUDA
	// adapter, so require a supported explicit selection on mixed systems.
	const auto& devices = GetMaxineCudaDevices();
	const auto supported = [frameGeneration](const MaxineCudaDeviceInfo& info) {
		const int capability = info.computeCapability;
		return frameGeneration ? capability == 89 || capability / 10 == 12 : capability >= 80;
	};
	if (gpuIndex >= 0) {
		return static_cast<size_t>(gpuIndex) < devices.size() && supported(devices[gpuIndex]);
	}
	return !devices.empty() && std::all_of(devices.begin(), devices.end(), supported);
#else
	UNREFERENCED_PARAMETER(gpuIndex);
	UNREFERENCED_PARAMETER(frameGeneration);
	return false;
#endif
}

bool MaxineSupportsStreamingVSR(int gpuIndex) { return MaxineGpuSupports(gpuIndex, false); }
bool MaxineSupportsFrameGeneration(int gpuIndex) { return MaxineGpuSupports(gpuIndex, true); }

bool MaxineGetGpuInfo(int gpuIndex, int& computeCapability, uint64_t& totalVramBytes)
{
	computeCapability = 0;
	totalVramBytes = 0;
#ifdef _WIN64
	const auto& devices = GetMaxineCudaDevices();
	if (devices.empty()) {
		return false;
	}
	if (gpuIndex >= 0) {
		if (static_cast<size_t>(gpuIndex) >= devices.size()) {
			return false;
		}
		computeCapability = devices[gpuIndex].computeCapability;
		totalVramBytes = devices[gpuIndex].totalVramBytes;
		return computeCapability > 0;
	}
	// Auto GPU selection: if any CUDA device is an 8 GB-class Turing GPU,
	// report it conservatively so the M19 oversampling guard protects it.
	for (const auto& info : devices) {
		if (info.computeCapability >= 70 && info.computeCapability < 80
				&& info.totalVramBytes > 0 && info.totalVramBytes <= 9ull * 1024ull * 1024ull * 1024ull) {
			computeCapability = info.computeCapability;
			totalVramBytes = info.totalVramBytes;
			return true;
		}
	}
	computeCapability = devices[0].computeCapability;
	totalVramBytes = devices[0].totalVramBytes;
	return computeCapability > 0;
#else
	UNREFERENCED_PARAMETER(gpuIndex);
	return false;
#endif
}

CNvidiaMaxineVSR::CNvidiaMaxineVSR()
	: m_impl(std::make_unique<Impl>())
{
#ifndef _WIN64
	m_impl->status = L"Requires a 64-bit build";
#endif
}

CNvidiaMaxineVSR::~CNvidiaMaxineVSR()
{
#ifdef _WIN64
	// Closing a file must not wait for its background model load or a
	// contended CUDA lifecycle lock held by another file's RIFE engine
	// creation/destruction: the next file would only open once it finished.
	// Signal cancellation, release any D3D11 interop registrations while the
	// owning device is still alive, and hand off cleanup when needed.
	m_impl->cancelModelLoad.store(true, std::memory_order_release);
	const bool loadInFlight = m_impl->modelLoadThread.joinable()
		&& !m_impl->modelLoadDone.load(std::memory_order_acquire);
	bool detachCleanup = loadInFlight;
	if (!detachCleanup && m_impl->effect && m_impl->NvVFX_DestroyEffect) {
		m_impl->ReleaseD3DImages();
		std::unique_lock cudaLifecycleProbe(SharedCudaLifecycleMutex(), std::try_to_lock);
		if (!cudaLifecycleProbe.owns_lock()) {
			detachCleanup = true;
		}
	}
	if (detachCleanup) {
		Impl* impl = m_impl.release();
		if (StartModulePinnedThread([impl]() {
				impl->UnloadRuntime();
				delete impl;
			})) {
			return;
		}
		m_impl.reset(impl);
	}
	m_impl->UnloadRuntime();
#endif
}

bool CNvidiaMaxineVSR::InitializeFrameGeneration(ID3D11Device* renderDevice, int gpuIndex)
{
#ifdef _WIN64
	CUdevice device = -1;
	if (!MaxineSupportsFrameGeneration(gpuIndex) || !m_impl->GetCudaDeviceForD3DDevice(renderDevice, device)
			|| !MaxineSupportsFrameGeneration(device) || (gpuIndex >= 0 && gpuIndex != device)) {
		m_impl->status = L"Maxine Frame Generation requires a matching Ada or Blackwell render GPU";
		return false;
	}
	if (!m_impl->LoadRuntime(true)) return false;
	if (!m_impl->NvVFX_SetF32) {
		m_impl->status = L"Maxine runtime lacks the Frame Generation timestep API";
		return false;
	}
	m_impl->frameGenerationGpu = device;
	m_impl->status = L"Maxine Frame Generation ready";
	return true;
#else
	UNREFERENCED_PARAMETER(renderDevice);
	UNREFERENCED_PARAMETER(gpuIndex);
	return false;
#endif
}

bool CNvidiaMaxineVSR::GenerateFrame(ID3D11Texture2D* first, ID3D11Texture2D* second,
	ID3D11Texture2D* output, float timestep)
{
#ifdef _WIN64
	auto& vfg = *m_impl;
	if (vfg.failed || !first || !second || !output || first == second || first == output || second == output
			|| !(timestep > 0.f && timestep < 1.f)) return false;
	// Never overlap RIFE graph capture (see Process). A skipped frame is not a
	// failure: the pipeline shows a real frame and the effect stays usable.
	std::shared_lock cudaFrameLock(SharedCudaLifecycleMutex(), std::try_to_lock);
	if (!cudaFrameLock.owns_lock()) return false;
	const auto fail = [&](const wchar_t* operation, NvCV_Status code) {
		vfg.SetError(operation, code);
		vfg.ResetEffect();
		vfg.failed = true;
		return false;
	};
	if (!vfg.stream) {
		CUdevice device = -1;
		if (!vfg.GetCudaDeviceForTexture(first, device) || !MaxineSupportsFrameGeneration(device)
				|| (vfg.frameGenerationGpu >= 0 && vfg.frameGenerationGpu != device)
				|| !vfg.CuStreamSynchronize || !vfg.CreateEffectStream(first, device)
				|| !vfg.streamUsesPrimaryContext) {
			return fail(L"Maxine Frame Generation CUDA adapter", -1);
		}
	}
	if (!vfg.AttachD3DImages(first, output, false)) return fail(L"Maxine Frame Generation D3D11 textures", -1);
	Impl::PrimaryCudaContextScope cudaContext(vfg);
	if (!cudaContext.IsValid()) return fail(L"Maxine Frame Generation CUDA context", -1);
	const auto width = vfg.d3dInput.width;
	const auto height = vfg.d3dInput.height;
	if (vfg.d3dInput.componentType != NVCV_U8 || vfg.d3dOutput.componentType != NVCV_U8
			|| width != vfg.d3dOutput.width || height != vfg.d3dOutput.height) {
		return fail(L"Maxine Frame Generation requires equal 8-bit textures", -1);
	}
	NvCV_Status code;
	{
		D3D11InteropLock lock(vfg.d3dMultithread);
		code = vfg.NvCVImage_InitFromD3D11Texture(&vfg.d3dSecond, second);
		if (code == NVCV_SUCCESS) {
			vfg.d3dSecondRegistered = true;
		}
	}
	if (code != NVCV_SUCCESS || vfg.d3dSecond.width != width || vfg.d3dSecond.height != height
			|| vfg.d3dSecond.pixelFormat != vfg.d3dInput.pixelFormat
			|| vfg.d3dSecond.componentType != NVCV_U8 || vfg.d3dSecond.planar != NVCV_INTERLEAVED) {
		return fail(L"Maxine Frame Generation second texture", code == NVCV_SUCCESS ? -1 : code);
	}
	if (!vfg.effect) {
		if (!vfg.AllocateGpuImages()) return fail(L"Maxine Frame Generation GPU images", -1);
		code = vfg.NvCVImage_Alloc(&vfg.gpuSecond, width, height, vfg.d3dSecond.pixelFormat,
			NVCV_U8, NVCV_INTERLEAVED, NVCV_GPU, 32);
		if (code != NVCV_SUCCESS) return fail(L"NvCVImage_Alloc(second)", code);
		code = vfg.NvVFX_CreateEffect("VideoFrameGeneration", &vfg.effect);
		if (code != NVCV_SUCCESS) return fail(L"NvVFX_CreateEffect(VideoFrameGeneration)", code);
		const std::array<std::pair<const wchar_t*, NvCV_Status>, 8> setup = {{
			{L"NvVFX_SetImage(previous)", vfg.NvVFX_SetImage(vfg.effect, "SrcImage0", &vfg.gpuInput)},
			{L"NvVFX_SetImage(current)", vfg.NvVFX_SetImage(vfg.effect, "SrcImage1", &vfg.gpuSecond)},
			{L"NvVFX_SetImage(output)", vfg.NvVFX_SetImage(vfg.effect, "DstImage0", &vfg.gpuOutput)},
			{L"NvVFX_SetCudaStream", vfg.NvVFX_SetCudaStream(vfg.effect, "CudaStream", vfg.stream)},
			{L"NvVFX_SetU32(InputWidth)", vfg.NvVFX_SetU32(vfg.effect, "InputWidth", width)},
			{L"NvVFX_SetU32(InputHeight)", vfg.NvVFX_SetU32(vfg.effect, "InputHeight", height)},
			{L"NvVFX_SetU32(Mode)", vfg.NvVFX_SetU32(vfg.effect, "Mode", 1)},
			{L"NvVFX_SetU32(FrameMultiplier)", vfg.NvVFX_SetU32(vfg.effect, "FrameMultiplier", 0)},
		}};
		for (const auto& [operation, result] : setup) {
			if (result != NVCV_SUCCESS) return fail(operation, result);
		}
		{
			std::lock_guard cudaLifecycleLock(SharedCudaLifecycleMutex());
			code = vfg.NvVFX_Load(vfg.effect);
		}
		if (code != NVCV_SUCCESS) return fail(L"NvVFX_Load(VideoFrameGeneration)", code);
	}

	const std::array<NvCVImage*, 3> images = {&vfg.d3dInput, &vfg.d3dSecond, &vfg.d3dOutput};
	size_t mapped = 0;
	{
		D3D11InteropLock lock(vfg.d3dMultithread);
		for (; mapped < images.size(); ++mapped) {
			code = vfg.NvCVImage_MapResource(images[mapped], vfg.stream);
			if (code != NVCV_SUCCESS) break;
		}
	}
	if (code == NVCV_SUCCESS) code = vfg.NvCVImage_Transfer(images[0], &vfg.gpuInput, 1.f, vfg.stream, nullptr);
	if (code == NVCV_SUCCESS) code = vfg.NvCVImage_Transfer(images[1], &vfg.gpuSecond, 1.f, vfg.stream, nullptr);
	if (code == NVCV_SUCCESS) code = vfg.NvVFX_SetF32(vfg.effect, "Timestep", timestep);
	if (code == NVCV_SUCCESS) code = vfg.NvVFX_Run(vfg.effect, 0);
	if (code == NVCV_SUCCESS) code = vfg.NvCVImage_Transfer(&vfg.gpuOutput, images[2], 1.f, vfg.stream, nullptr);
	{
		D3D11InteropLock lock(vfg.d3dMultithread);
		while (mapped) {
			const auto result = vfg.NvCVImage_UnmapResource(images[--mapped], vfg.stream);
			if (code == NVCV_SUCCESS) code = result;
		}
	}
	const auto completed = vfg.CuStreamSynchronize(vfg.stream);
	if (code != NVCV_SUCCESS || completed != CUDA_SUCCESS) {
		return fail(L"Maxine Frame Generation processing", code == NVCV_SUCCESS ? -1 : code);
	}
	vfg.ReleaseD3DImages();
	return true;
#else
	UNREFERENCED_PARAMETER(first);
	UNREFERENCED_PARAMETER(second);
	UNREFERENCED_PARAMETER(output);
	UNREFERENCED_PARAMETER(timestep);
	return false;
#endif
}

bool CNvidiaMaxineVSR::Process(
	ID3D11DeviceContext* pDeviceContext,
	ID3D11Texture2D* pInputTexture,
	ID3D11Texture2D* pOutputTexture,
	unsigned mode,
	int gpuIndex,
	bool releaseD3DImagesAfterRun,
	bool throttleGpuQueue,
	bool waitForD3DInput,
	const MpcvrRifeCudaOutput* cudaInput,
	int strengthPercent,
	std::shared_ptr<const void> cudaInputKeepAlive)
{
#ifdef _WIN64
	const auto started = std::chrono::steady_clock::now();
	m_impl->lastGraphicsInputWaitMs = 0.0;
	m_impl->graphicsInputWaitUsed = false;
	m_impl->cudaInputUsed = false;
	m_impl->cudaInputAsyncUsed = false;
	m_impl->extMemInputUsed = false;
	m_impl->extMemOutputUsed = false;
	m_impl->frameDeferred = false;
	auto Finish = [&](bool result) {
		m_impl->lastProcessTimeMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - started).count();
		return result;
	};

	const bool upscaleMode = mode <= 4 || (mode >= 16 && mode <= 19) || IsMaxineStreamingMode(mode);
	if (IsMaxineStreamingMode(mode) && !MaxineSupportsStreamingVSR(gpuIndex)) {
		m_impl->status = L"Streaming VSR requires an NVIDIA Ampere or newer GPU";
		return Finish(false);
	}
	const bool sameSizeMode = mode >= 8 && mode <= 15;
	if (!pDeviceContext || !pInputTexture || !pOutputTexture || (!upscaleMode && !sameSizeMode)) {
		m_impl->status = L"Invalid processing parameters";
		return Finish(false);
	}

	D3D11_TEXTURE2D_DESC inputDesc = {};
	D3D11_TEXTURE2D_DESC outputDesc = {};
	pInputTexture->GetDesc(&inputDesc);
	pOutputTexture->GetDesc(&outputDesc);
	MaxineRunBinding runBinding{
		{inputDesc.Width, inputDesc.Height}, {outputDesc.Width, outputDesc.Height}, mode, gpuIndex, 0};

	const bool isSameSize = outputDesc.Width == inputDesc.Width && outputDesc.Height == inputDesc.Height;
	if (upscaleMode) {
		if (outputDesc.Width < inputDesc.Width || outputDesc.Height < inputDesc.Height) {
			m_impl->status = L"VSR output cannot be smaller than the input";
			return Finish(false);
		}
		if (isSameSize && !MaxineModeSupportsSameSize(mode)) {
			m_impl->status = L"VSR output must be larger than the input";
			return Finish(false);
		}
	}
	else if (!isSameSize) {
		m_impl->status = L"Denoise and deblur require equal input and output sizes";
		return Finish(false);
	}

	// RIFE startup records CUDA graphs. Any CUDA error inside NvVFX_Run makes
	// nvngx_vsr.dll call ExitProcess(1), so a frame never overlaps it. Do not
	// wait: the caller holds the renderer lock and startup can take seconds.
	std::shared_lock cudaFrameLock(SharedCudaLifecycleMutex(), std::try_to_lock);
	if (!cudaFrameLock.owns_lock()) {
		m_impl->frameDeferred = true;
		m_impl->status = IsModelLoading() && !m_impl->modelLoadDone.load(std::memory_order_acquire)
			? L"Model loading in background; normal resize"
			: L"Waiting for AI engine startup or shutdown; normal resize";
		return Finish(false);
	}

	const bool allowExternalMemory = !releaseD3DImagesAfterRun;
	if (!m_impl->EnsureEffect(pInputTexture, pOutputTexture, mode, gpuIndex, runBinding, allowExternalMemory)) {
		return Finish(false);
	}

	if (upscaleMode && isSameSize
			&& (((m_impl->sdkVersion >> 24) & 0xff) != 1 || ((m_impl->sdkVersion >> 16) & 0xff) < 3)) {
		m_impl->status = L"Same-resolution VSR requires Maxine SDK 1.3 or newer";
		return Finish(false);
	}

	Impl::PrimaryCudaContextScope cudaContext(*m_impl);
	if (!cudaContext.IsValid()) {
		m_impl->status = L"Could not activate the CUDA primary context for Maxine processing";
		m_impl->ResetEffect();
		m_impl->failed = true;
		return Finish(false);
	}

	if (!m_impl->UpdateStrength(mode, strengthPercent)) {
		m_impl->ResetEffect();
		m_impl->failed = true;
		return Finish(false);
	}

	NvCVImage stagedBorrowedInput{};
	if (cudaInput) {
		// The tested 1.2 nonblocking and 1.3 blocking streams order all input
		// reads before lease release; future SDKs retain the D3D route.
		CUcontext pointerContext = nullptr;
		int pointerDevice = -1;
		int pointerMemoryType = 0;
		const CUdeviceptr pointer = reinterpret_cast<CUdeviceptr>(cudaInput->pixels);
		if (cudaInput->size != sizeof(*cudaInput) || cudaInput->abiVersion != MPCVR_RIFE_CUDA_OUTPUT_ABI
				|| cudaInput->format != MPCVR_RIFE_CUDA_OUTPUT_BGRA8 || !pointer
				|| inputDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || outputDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM
				|| cudaInput->contentWidth != inputDesc.Width || cudaInput->contentHeight != inputDesc.Height
				|| cudaInput->width < inputDesc.Width || cudaInput->height < inputDesc.Height
				|| cudaInput->pitch < static_cast<uint64_t>(cudaInput->width) * 4
				|| cudaInput->pitch > INT_MAX || cudaInput->pitch % 4
				|| !upscaleMode || inputDesc.Width % 2 || outputDesc.Width % 2
				|| !CanUseCudaInput()
				|| cudaInput->cudaDevice != static_cast<uint32_t>(m_impl->primaryCudaDevice)
				|| m_impl->CuPointerGetAttribute(&pointerContext, 1, pointer) != CUDA_SUCCESS
				|| m_impl->CuPointerGetAttribute(&pointerMemoryType, 2, pointer) != CUDA_SUCCESS
				|| m_impl->CuPointerGetAttribute(&pointerDevice, 9, pointer) != CUDA_SUCCESS
				|| pointerContext != m_impl->primaryCudaContext || pointerMemoryType != 2
				|| pointerDevice != m_impl->primaryCudaDevice) {
			m_impl->status = L"CUDA input is incompatible with this Maxine runtime or GPU";
			return Finish(false);
		}
		stagedBorrowedInput = m_impl->gpuInput;
		m_impl->cudaInputUsed = true;
		stagedBorrowedInput.pitch = static_cast<int>(cudaInput->pitch);
		stagedBorrowedInput.pixels = cudaInput->pixels;
		stagedBorrowedInput.deletePtr = nullptr;
		stagedBorrowedInput.deleteProc = nullptr;
		stagedBorrowedInput.bufferBytes = 0;
	}

	CComQIPtr<ID3D11DeviceContext4> context4(pDeviceContext);
	const bool extFencesReady = m_impl->extFences.IsReady() && context4 != nullptr;
	const bool useExtOut = m_impl->extOutput.IsValid() && extFencesReady;
	const bool useExtIn = !cudaInput && useExtOut && m_impl->extInput.IsValid();
	m_impl->extMemInputUsed = useExtIn;
	m_impl->extMemOutputUsed = useExtOut;

	if (waitForD3DInput && !cudaInput && !useExtIn) {
		m_impl->graphicsInputWaitUsed = true;
		const auto waitStarted = std::chrono::steady_clock::now();
		const HRESULT readyHr = m_impl->WaitForGraphicsInput(pDeviceContext);
		m_impl->lastGraphicsInputWaitMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - waitStarted).count();
		m_impl->graphicsInputWaitTiming.AddMicroseconds(
			static_cast<uint64_t>(m_impl->lastGraphicsInputWaitMs * 1000.0));
		if (FAILED(readyHr)) {
			// Nothing has been CUDA-mapped and Run has not happened. Let the
			// renderer draw the current unenhanced frame through its existing
			// fallback, without poisoning the cached effect for the next call.
			m_impl->status = std::format(L"D3D input completion failed: {}", HR2Str(readyHr));
			return Finish(false);
		}
	}

	uint64_t extFenceValue = 0;
	if (useExtIn || useExtOut) {
		HRESULT signalHr = S_OK;
		{
			D3D11InteropLock interopLock(m_impl->d3dMultithread);
			ID3D11ShaderResourceView* nullViews[3] = {};
			pDeviceContext->PSSetShaderResources(0, std::size(nullViews), nullViews);
			pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
			extFenceValue = m_impl->extFences.fenceValue + 1;
			signalHr = context4->Signal(m_impl->extFences.d3dToCuda, extFenceValue);
			if (SUCCEEDED(signalHr)) {
				m_impl->extFences.fenceValue = extFenceValue;
				pDeviceContext->Flush();
			}
		}
		if (FAILED(signalHr)) {
			m_impl->status = std::format(L"D3D external fence signal failed: {}", HR2Str(signalHr));
			m_impl->ReleaseD3DImages();
			return Finish(false);
		}
	}

	// Release any previously completed async RIFE CUDA input leases before launch.
	m_impl->DrainPendingCudaInputs(false);

	// Maxine runs asynchronously on its own low-priority CUDA stream. During
	// RIFE presentation, allowing several VSR passes to accumulate on that
	// stream can still starve RIFE despite RIFE using CUDA's greatest stream
	// priority: priority affects selection at scheduling boundaries, not
	// preemption of already-running kernels. Keep at most one Maxine pass in
	// flight so the next high-priority RIFE launch gets a scheduling boundary
	// before another VSR pass is submitted.
	m_impl->lastGpuQueueThrottleWaitMs = 0.0;
	if (throttleGpuQueue && m_impl->stream && m_impl->CuStreamSynchronize) {
		const auto throttleStart = std::chrono::steady_clock::now();
		const CUresult throttleResult = m_impl->CuStreamSynchronize(m_impl->stream);
		m_impl->lastGpuQueueThrottleWaitMs = std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - throttleStart).count();
		if (throttleResult != CUDA_SUCCESS) {
			m_impl->status = L"Could not throttle the Maxine CUDA queue";
			return Finish(false);
		}
		m_impl->DrainPendingCudaInputs(false);
	}

	bool inputMapped = false;
	bool outputMapped = false;
	const wchar_t* failedOperation = L"NvVFX_SetImage(input)";
	NvCV_Status code = NVCV_SUCCESS;
	Impl::PendingCudaInput* cudaInputSlot = nullptr;
	if (cudaInput) {
		// Acquire a free descriptor slot (waiting only on the oldest in-flight
		// slot if both ring slots are occupied) so each active NvVFX_Run keeps
		// its own stable NvCVImage address and lease owner until its CUDA event completes.
		cudaInputSlot = m_impl->AcquireCudaInputSlot();
		cudaInputSlot->image = stagedBorrowedInput;
		failedOperation = L"NvVFX_SetImage(CUDA input)";
		code = m_impl->NvVFX_SetImage(m_impl->effect, "SrcImage0", &cudaInputSlot->image);
		if (code == NVCV_SUCCESS) {
			m_impl->cudaInputBound = true;
		}
	} else if (m_impl->cudaInputBound) {
		failedOperation = L"NvVFX_SetImage(restore input)";
		code = m_impl->NvVFX_SetImage(m_impl->effect, "SrcImage0", &m_impl->gpuInput);
		if (code == NVCV_SUCCESS) {
			m_impl->cudaInputBound = false;
		}
	}

	if (code == NVCV_SUCCESS && useExtIn) {
		CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS waitParams = {};
		waitParams.params.fence.value = extFenceValue;
		if (m_impl->CuWaitExternalSemaphoresAsync(&m_impl->extFences.semD3dToCuda, &waitParams, 1, m_impl->stream) != CUDA_SUCCESS) {
			code = -1;
			failedOperation = L"cuWaitExternalSemaphoresAsync(input)";
		}
	}

	const bool gpuTimingStarted = code == NVCV_SUCCESS && m_impl->BeginGpuTiming();

	const bool needLegacyMapIn = !cudaInput && !useExtIn;
	const bool needLegacyMapOut = !useExtOut;
	if (code == NVCV_SUCCESS && (needLegacyMapIn || needLegacyMapOut)) {
		D3D11InteropLock interopLock(m_impl->d3dMultithread);
		ID3D11ShaderResourceView* nullViews[3] = {};
		pDeviceContext->PSSetShaderResources(0, std::size(nullViews), nullViews);
		pDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);

		if (needLegacyMapIn) {
			failedOperation = L"NvCVImage_MapResource(input)";
			code = m_impl->NvCVImage_MapResource(&m_impl->d3dInput, m_impl->stream);
			inputMapped = code == NVCV_SUCCESS;
		}
		if (code == NVCV_SUCCESS && needLegacyMapOut) {
			failedOperation = L"NvCVImage_MapResource(output)";
			code = m_impl->NvCVImage_MapResource(&m_impl->d3dOutput, m_impl->stream);
			outputMapped = code == NVCV_SUCCESS;
		}
	}

	if (code == NVCV_SUCCESS && !cudaInput) {
		if (useExtIn) {
			CUDA_MEMCPY2D copyIn = {};
			copyIn.srcMemoryType = CU_MEMORYTYPE_ARRAY;
			copyIn.srcArray = m_impl->extInput.array;
			copyIn.dstMemoryType = CU_MEMORYTYPE_DEVICE;
			copyIn.dstDevice = reinterpret_cast<CUdeviceptr>(m_impl->gpuInput.pixels);
			copyIn.dstPitch = static_cast<size_t>(m_impl->gpuInput.pitch);
			copyIn.WidthInBytes = static_cast<size_t>(m_impl->extInput.width) * 4u;
			copyIn.Height = static_cast<size_t>(m_impl->extInput.height);
			if (m_impl->CuMemcpy2DAsync(&copyIn, m_impl->stream) != CUDA_SUCCESS) {
				code = -1;
				failedOperation = L"cuMemcpy2DAsync(input)";
			}
		} else {
			failedOperation = L"NvCVImage_Transfer(input)";
			code = m_impl->NvCVImage_Transfer(&m_impl->d3dInput, &m_impl->gpuInput, 1.0f, m_impl->stream, nullptr);
		}
	}

	if (code == NVCV_SUCCESS) {
		failedOperation = L"NvVFX_Run";
		code = m_impl->NvVFX_Run(m_impl->effect, 0);
	}

	bool cudaInputAsyncRetired = false;
	if (code == NVCV_SUCCESS && cudaInput && cudaInputSlot && cudaInputKeepAlive
			&& m_impl->CuEventCreate && m_impl->CuEventRecord && m_impl->CuEventQuery
			&& m_impl->CuEventSynchronize && m_impl->CuEventDestroy) {
		CUevent doneEvent = nullptr;
		if (m_impl->CuEventCreate(&doneEvent, CU_EVENT_DISABLE_TIMING) == CUDA_SUCCESS && doneEvent) {
			if (m_impl->CuEventRecord(doneEvent, m_impl->stream) == CUDA_SUCCESS) {
				cudaInputSlot->doneEvent = doneEvent;
				cudaInputSlot->owner = std::move(cudaInputKeepAlive);
				cudaInputSlot->sequence = m_impl->nextCudaInputSequence++;
				cudaInputSlot->inUse = true;
				cudaInputAsyncRetired = true;
				m_impl->cudaInputAsyncUsed = true;
			} else {
				m_impl->CuEventDestroy(doneEvent);
			}
		}
	}

	if (code == NVCV_SUCCESS) {
		if (useExtOut) {
			if (!useExtIn) {
				// Order output write after the previous frame's D3D11 shader read of
				// this shared output texture while allowing NvVFX_Run to overlap presentation.
				CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS waitParams = {};
				waitParams.params.fence.value = extFenceValue;
				if (m_impl->CuWaitExternalSemaphoresAsync(&m_impl->extFences.semD3dToCuda, &waitParams, 1, m_impl->stream) != CUDA_SUCCESS) {
					code = -1;
					failedOperation = L"cuWaitExternalSemaphoresAsync(output)";
				}
			}
			if (code == NVCV_SUCCESS) {
				CUDA_MEMCPY2D copyOut = {};
				copyOut.srcMemoryType = CU_MEMORYTYPE_DEVICE;
				copyOut.srcDevice = reinterpret_cast<CUdeviceptr>(m_impl->gpuOutput.pixels);
				copyOut.srcPitch = static_cast<size_t>(m_impl->gpuOutput.pitch);
				copyOut.dstMemoryType = CU_MEMORYTYPE_ARRAY;
				copyOut.dstArray = m_impl->extOutput.array;
				copyOut.WidthInBytes = static_cast<size_t>(m_impl->extOutput.width) * 4u;
				copyOut.Height = static_cast<size_t>(m_impl->extOutput.height);
				if (m_impl->CuMemcpy2DAsync(&copyOut, m_impl->stream) != CUDA_SUCCESS) {
					code = -1;
					failedOperation = L"cuMemcpy2DAsync(output)";
				}
			}
		} else {
			failedOperation = L"NvCVImage_Transfer(output)";
			code = m_impl->NvCVImage_Transfer(&m_impl->gpuOutput, &m_impl->d3dOutput, 1.0f, m_impl->stream, nullptr);
		}
	}

	NvCV_Status unmapCode = NVCV_SUCCESS;
	const wchar_t* unmapOperation = nullptr;
	if (outputMapped || inputMapped) {
		D3D11InteropLock interopLock(m_impl->d3dMultithread);
		if (outputMapped) {
			unmapCode = m_impl->NvCVImage_UnmapResource(&m_impl->d3dOutput, m_impl->stream);
			if (unmapCode != NVCV_SUCCESS) {
				unmapOperation = L"NvCVImage_UnmapResource(output)";
			}
		}
		if (inputMapped) {
			const NvCV_Status inputUnmapCode = m_impl->NvCVImage_UnmapResource(&m_impl->d3dInput, m_impl->stream);
			if (unmapCode == NVCV_SUCCESS && inputUnmapCode != NVCV_SUCCESS) {
				unmapCode = inputUnmapCode;
				unmapOperation = L"NvCVImage_UnmapResource(input)";
			}
		}
	}
	if (code == NVCV_SUCCESS && unmapCode != NVCV_SUCCESS) {
		code = unmapCode;
		failedOperation = unmapOperation ? unmapOperation : L"NvCVImage_UnmapResource";
	}
	m_impl->EndGpuTiming(gpuTimingStarted);

	if (code == NVCV_SUCCESS && useExtOut) {
		CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS signalParams = {};
		signalParams.params.fence.value = extFenceValue;
		if (m_impl->CuSignalExternalSemaphoresAsync(&m_impl->extFences.semCudaToD3d, &signalParams, 1, m_impl->stream) != CUDA_SUCCESS) {
			code = -1;
			failedOperation = L"cuSignalExternalSemaphoresAsync(output)";
		} else {
			D3D11InteropLock interopLock(m_impl->d3dMultithread);
			const HRESULT waitHr = context4->Wait(m_impl->extFences.cudaToD3d, extFenceValue);
			if (FAILED(waitHr)) {
				code = -1;
				failedOperation = L"ID3D11DeviceContext4::Wait(output)";
			}
		}
	}

	if (cudaInput && !cudaInputAsyncRetired) {
		// Synchronous fallback when no async lease keep-alive or CUDA event is available:
		// complete every read on all paths and restore the normal input binding before exit.
		const CUresult completed = m_impl->CuStreamSynchronize(m_impl->stream);
		const NvCV_Status restored = m_impl->NvVFX_SetImage(m_impl->effect, "SrcImage0", &m_impl->gpuInput);
		m_impl->cudaInputBound = false;
		m_impl->DrainPendingCudaInputs(false);
		if (cudaInputSlot) {
			cudaInputSlot->image = {};
		}
		if (code == NVCV_SUCCESS && (completed != CUDA_SUCCESS || restored != NVCV_SUCCESS)) {
			code = restored != NVCV_SUCCESS ? restored : -1;
			failedOperation = L"CUDA input completion/rebind";
		}
	}

	// Chained effects cannot retain registrations because one pass's output is
	// the next pass's input. A single effect with stable textures can safely keep
	// its resources registered while unmapped, avoiding per-frame unregister /
	// re-register overhead without changing the processing result.
	if (releaseD3DImagesAfterRun) {
		m_impl->ReleaseD3DImages();
	}

	if (code != NVCV_SUCCESS) {
		m_impl->SetError(failedOperation, code);
		m_impl->ResetEffect();
		m_impl->failed = true;
		if (code == -7 && std::wstring_view(failedOperation) == L"NvVFX_Run") {
			m_impl->runFailure.Record(runBinding);
		}
		return Finish(false);
	}

	m_impl->status = std::format(L"Active, mode {}", mode);
	return Finish(true);
#else
	UNREFERENCED_PARAMETER(pDeviceContext);
	UNREFERENCED_PARAMETER(pInputTexture);
	UNREFERENCED_PARAMETER(pOutputTexture);
	UNREFERENCED_PARAMETER(mode);
	UNREFERENCED_PARAMETER(gpuIndex);
	UNREFERENCED_PARAMETER(releaseD3DImagesAfterRun);
	UNREFERENCED_PARAMETER(throttleGpuQueue);
	UNREFERENCED_PARAMETER(waitForD3DInput);
	UNREFERENCED_PARAMETER(cudaInput);
	UNREFERENCED_PARAMETER(strengthPercent);
	UNREFERENCED_PARAMETER(cudaInputKeepAlive);
	return false;
#endif
}

bool CNvidiaMaxineVSR::IsModelLoading() const noexcept
{
#ifdef _WIN64
	return m_impl->modelLoadThread.joinable();
#else
	return false;
#endif
}

bool CNvidiaMaxineVSR::WasDeferred() const noexcept
{
#ifdef _WIN64
	return m_impl->frameDeferred;
#else
	return false;
#endif
}

bool CNvidiaMaxineVSR::CanUseCudaInput() const noexcept
{
#ifdef _WIN64
	return m_impl->modelReady && m_impl->effect && !m_impl->failed && m_impl->streamUsesPrimaryContext
		&& m_impl->CuPointerGetAttribute && m_impl->CuStreamSynchronize
		&& ((m_impl->sdkVersion >> 24) & 0xff) == 1
		&& (((m_impl->sdkVersion >> 16) & 0xff) == 2 || ((m_impl->sdkVersion >> 16) & 0xff) == 3);
#else
	return false;
#endif
}

bool CNvidiaMaxineVSR::CanUseNativeStrength(const unsigned mode) const noexcept
{
#ifdef _WIN64
	return MaxineModeSupportsNativeStrength(mode)
		&& m_impl->NvVFX_SetF32 != nullptr
		&& !(m_impl->strengthRejected && m_impl->strengthRejectedMode == mode)
		&& ((m_impl->sdkVersion >> 24) & 0xff) == 1
		&& ((m_impl->sdkVersion >> 16) & 0xff) >= 3;
#else
	UNREFERENCED_PARAMETER(mode);
	return false;
#endif
}

bool CNvidiaMaxineVSR::IsNativeStrengthActive() const noexcept
{
#ifdef _WIN64
	return m_impl->strengthAvailable
		&& m_impl->appliedStrengthPercent == m_impl->requestedStrengthPercent;
#else
	return false;
#endif
}

void CNvidiaMaxineVSR::Reset()
{
#ifdef _WIN64
	const bool runtimeLoadFailed = m_impl->runtimeAttempted && !m_impl->hNvVideoEffects;
	const std::wstring runtimeError = runtimeLoadFailed ? m_impl->status : std::wstring();

	// A renderer/media reset invalidates any retained D3D11/CUDA wrappers while
	// keeping the expensive VFX effect, CUDA stream and GPU work images cached.
	// EnsureEffect() resizes/rebinds those work images dynamically and performs
	// a hard rebuild only for a GPU/adapter transition or incompatible runtime.
	m_impl->ReleaseD3DImages();
	m_impl->failed = false;
	m_impl->runFailure.Clear();
	m_impl->lastProcessTimeMs = 0.0;
	if (IsModelLoading()) {
		m_impl->status = L"Model loading in background; normal resize";
	}
	else if (m_impl->effect) {
		m_impl->status = std::format(L"Ready, mode {}", m_impl->quality);
	}
	else if (m_impl->hNvVideoEffects) {
		m_impl->status = L"Runtime loaded";
	}
	else if (!runtimeError.empty()) {
		m_impl->status = runtimeError;
	}
	else {
		m_impl->status = L"Disabled";
	}
#else
	m_impl->status = L"Requires a 64-bit build";
#endif
}

const std::wstring& CNvidiaMaxineVSR::GetStatus() const
{
	return m_impl->status;
}

const std::wstring& CNvidiaMaxineVSR::GetRuntimeInfo() const
{
	return m_impl->runtimeInfo;
}

double CNvidiaMaxineVSR::GetLastProcessTimeMs() const
{
	return m_impl->lastProcessTimeMs;
}

double CNvidiaMaxineVSR::GetAverageGpuProcessTimeMs() const
{
#ifdef _WIN64
	return m_impl->gpuTiming.GetSummary().averageMs;
#else
	return 0.0;
#endif
}

std::wstring CNvidiaMaxineVSR::GetGpuTimingDiagnostics() const
{
#ifdef _WIN64
	if (!m_impl->streamUsesPrimaryContext || !m_impl->CuEventCreate || !m_impl->CuEventRecord
			|| !m_impl->CuEventQuery || !m_impl->CuEventElapsedTime) {
		return L"CUDA events unavailable";
	}
	const auto timing = m_impl->gpuTiming.GetSummary();
	if (!timing.count) {
		return m_impl->gpuTimingPending ? L"sampling" : L"sample not ready";
	}
	return std::format(L"stream {:.2f} avg/{:.2f} p95 ms, queue-wait {:.2f} ms",
		timing.averageMs, timing.p95Ms, m_impl->lastGpuQueueThrottleWaitMs);
#else
	return L"unavailable";
#endif
}

std::wstring CNvidiaMaxineVSR::GetGraphicsInputWaitDiagnostics() const
{
#ifdef _WIN64
	if (m_impl->cudaInputUsed) {
		if (m_impl->cudaInputAsyncUsed) {
			return m_impl->extMemOutputUsed
				? L"CUDA BGRA handoff, async (ExtMem+Fence)"
				: L"CUDA BGRA handoff, async";
		}
		return m_impl->extMemOutputUsed
			? L"CUDA BGRA handoff, completed (ExtMem+Fence)"
			: L"CUDA BGRA handoff, completed";
	}
	if (m_impl->extMemInputUsed) {
		return m_impl->extMemOutputUsed
			? L"ExtMem + GPU fence (in/out)"
			: L"ExtMem + GPU fence (in)";
	}
	if (!m_impl->graphicsInputWaitUsed) {
		return m_impl->extMemOutputUsed
			? L"no graphics wait (output ExtMem+Fence)"
			: L"no graphics wait on this call";
	}
	const auto timing = m_impl->graphicsInputWaitTiming.GetSummary();
	return m_impl->extMemOutputUsed
		? std::format(L"graphics wait {:.2f} avg/{:.2f} p95 ms (output ExtMem+Fence)", timing.averageMs, timing.p95Ms)
		: std::format(L"graphics wait {:.2f} avg/{:.2f} p95 ms", timing.averageMs, timing.p95Ms);
#else
	return L"unavailable";
#endif
}

std::wstring CNvidiaMaxineVSR::GetStrengthDiagnostics() const
{
#ifdef _WIN64
	if (m_impl->strengthAvailable) {
		return std::format(L"VSR strength {}%", m_impl->appliedStrengthPercent);
	}
	if (m_impl->requestedStrengthPercent != 100) {
		return L"VSR strength unavailable (SDK 1.3 required)";
	}
#endif
	return {};
}
