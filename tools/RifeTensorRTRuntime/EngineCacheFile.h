#pragma once

#include <Windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// Normalizes a path to an extended-length Windows path (\\?\... or \\?\UNC\...)
// when approaching MAX_PATH (260) so cache reads and atomic writes succeed even
// inside host players without a longPathAware application manifest.
inline std::wstring ExtendedWindowsPath(const std::filesystem::path& path)
{
    if (path.empty()) return {};
    const std::wstring raw = path.wstring();
    if (raw.rfind(L"\\\\?\\", 0) == 0 || raw.rfind(L"\\\\.\\", 0) == 0) {
        return raw;
    }

    std::error_code error;
    const auto resolved = std::filesystem::absolute(path, error);
    std::wstring normalized = (error ? path : resolved).lexically_normal().wstring();
    if (normalized.size() < 240) {
        return normalized;
    }
    if (normalized.size() >= 3 && normalized[1] == L':' && normalized[2] == L'\\') {
        return L"\\\\?\\" + normalized;
    }
    if (normalized.size() >= 2 && normalized[0] == L'\\' && normalized[1] == L'\\') {
        return L"\\\\?\\UNC\\" + normalized.substr(2);
    }
    return normalized;
}

inline std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path)
{
    if (path.empty()) return {};
    const std::wstring winPath = ExtendedWindowsPath(path);
    HANDLE file = CreateFileW(winPath.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};

    struct ReadHandle final {
        HANDLE handle;
        ~ReadHandle() {
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        }
    } guard{file};

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(guard.handle, &fileSize) || fileSize.QuadPart <= 0) return {};
    const uint64_t totalSize = static_cast<uint64_t>(fileSize.QuadPart);
    if (totalSize > (uint64_t{1} << 31)) return {};

    std::vector<uint8_t> bytes(static_cast<size_t>(totalSize));
    size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 1u << 20));
        DWORD read = 0;
        if (!ReadFile(guard.handle, bytes.data() + offset, chunk, &read, nullptr) || !read) {
            return {};
        }
        offset += read;
    }
    return bytes;
}

// Each initializer owns its staging file. A failed publication must never
// delete the last usable plan (or a directory occupying the destination).
inline bool WriteFileAtomically(const std::filesystem::path& path, const void* data, size_t size)
{
    if (path.empty() || !data || !size) return false;
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code error;
        std::filesystem::create_directories(std::filesystem::path(ExtendedWindowsPath(parent)), error);
        if (error) return false;
    }

    const std::wstring destWinPath = ExtendedWindowsPath(path);
    static std::atomic_uint64_t nextFile = 0;
    std::wstring tempWinPath;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const std::filesystem::path temporary = path.wstring() + L".tmp-"
            + std::to_wstring(GetCurrentProcessId())
            + L"-" + std::to_wstring(nextFile.fetch_add(1, std::memory_order_relaxed));
        tempWinPath = ExtendedWindowsPath(temporary);
        file = CreateFileW(tempWinPath.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    if (file == INVALID_HANDLE_VALUE) return false;

    struct StagingFile final {
        HANDLE handle;
        const std::wstring& path;
        ~StagingFile() {
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            DeleteFileW(path.c_str());
        }
    } staging{file, tempWinPath};

    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(staging.handle, bytes + offset, chunk, &written, nullptr) || !written) return false;
        offset += written;
    }
    if (!FlushFileBuffers(staging.handle)) return false;
    const BOOL closed = CloseHandle(staging.handle);
    staging.handle = INVALID_HANDLE_VALUE;
    if (!closed) return false;

    return MoveFileExW(staging.path.c_str(), destWinPath.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

inline void ReportEngineCacheSaveFailure(const std::filesystem::path& path)
{
    const auto message = L"MPCVR RIFE: engine cache save failed: " + path.wstring()
        + L"; using the in-memory engine, next initialization may rebuild it\n";
    OutputDebugStringW(message.c_str());
}

inline void ReportTimingCacheSaveFailure(const std::filesystem::path& path)
{
    const auto message = L"MPCVR RIFE: timing cache save failed: " + path.wstring()
        + L"; continuing without persisted timing cache\n";
    OutputDebugStringW(message.c_str());
}
