#include "hbf_eventlab/data/direct_file.hpp"
#include "hbf_eventlab/data/read_transfer_probe.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#endif

namespace hbf_eventlab::data {
namespace {

bool supports_page(std::size_t alignment) {
    return alignment != 0 && (alignment & (alignment - 1)) == 0 &&
           AlignedPage::size_bytes % alignment == 0;
}

#ifdef _WIN32
[[noreturn]] void windows_error(const char* operation, DWORD code = GetLastError()) {
    throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}

struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() {
        if (value != INVALID_HANDLE_VALUE && value != nullptr) CloseHandle(value);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

std::wstring final_name(HANDLE file, DWORD flags) {
    DWORD size = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (!size) windows_error("GetFinalPathNameByHandleW(size)");
    std::wstring path(size, L'\0');
    const DWORD length = GetFinalPathNameByHandleW(file, path.data(), size, flags);
    if (!length) windows_error("GetFinalPathNameByHandleW");
    if (length >= size) throw std::runtime_error("final SSD path grew during query");
    path.resize(length);
    return path;
}

DirectFileInfo describe_file(HANDLE file) {
    DirectFileInfo info;
    info.final_path = final_name(file, VOLUME_NAME_DOS);
    const auto guid_path = final_name(file, VOLUME_NAME_GUID);
    const auto separator = guid_path.find(L'\\', 4);
    if (guid_path.rfind(L"\\\\?\\Volume{", 0) != 0 || separator == std::wstring::npos) {
        throw std::runtime_error("SSD backing requires a local volume GUID");
    }
    info.volume_guid_path = guid_path.substr(0, separator + 1);

    FILE_STORAGE_INFO storage{};
    FILE_ALIGNMENT_INFO alignment{};
    FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(file, FileStorageInfo, &storage, sizeof(storage))) {
        windows_error("FileStorageInfo");
    }
    if (!GetFileInformationByHandleEx(file, FileAlignmentInfo, &alignment, sizeof(alignment))) {
        windows_error("FileAlignmentInfo");
    }
    if (!GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof(id))) {
        windows_error("FileIdInfo");
    }
    info.volume_serial = id.VolumeSerialNumber;
    info.logical_sector_bytes = storage.LogicalBytesPerSector;
    info.physical_sector_bytes = storage.PhysicalBytesPerSectorForAtomicity;
    info.handle_alignment_bytes = static_cast<std::size_t>(alignment.AlignmentRequirement) + 1;

    if (!supports_page(info.logical_sector_bytes) || !supports_page(info.physical_sector_bytes) ||
        !supports_page(info.handle_alignment_bytes)) {
        throw std::runtime_error("SSD sector or handle alignment is incompatible with 4096-byte pages");
    }
    info.alignment_bytes = std::max({info.logical_sector_bytes, info.physical_sector_bytes,
                                     info.handle_alignment_bytes});
    info.memory_alignment_bytes = info.alignment_bytes;
    info.offset_alignment_bytes = info.alignment_bytes;
    return info;
}

std::uint64_t check_capacity(HANDLE file, const DirectFileInfo& info) {
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard))) {
        windows_error("FileStandardInfo");
    }
    if (standard.Directory || standard.EndOfFile.QuadPart <= 0 ||
        standard.EndOfFile.QuadPart > standard.AllocationSize.QuadPart ||
        static_cast<std::uint64_t>(standard.EndOfFile.QuadPart) % info.alignment_bytes != 0) {
        throw std::runtime_error("SSD backing must be a fully allocated, aligned, nonempty file");
    }
    return static_cast<std::uint64_t>(standard.EndOfFile.QuadPart);
}

constexpr DWORD direct_flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED;

#elif !defined(__linux__)
[[noreturn]] void unsupported() {
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported),
                            "direct SSD backing on this platform");
}
#endif
} // namespace

AlignedPage::AlignedPage(std::size_t alignment_bytes) {
    if (!supports_page(alignment_bytes)) throw std::invalid_argument("incompatible page alignment");
#ifdef _WIN32
    data_ = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, size_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!data_) windows_error("VirtualAlloc(SSD page)");
#else
    data_ = static_cast<std::uint8_t*>(::operator new(size_bytes, std::align_val_t{size_bytes}));
    std::fill_n(data_, size_bytes, std::uint8_t{0});
#endif
}

AlignedPage::~AlignedPage() {
#ifdef _WIN32
    VirtualFree(data_, 0, MEM_RELEASE);
#else
    ::operator delete(data_, std::align_val_t{size_bytes});
#endif
}

#if !defined(__linux__)
struct DirectFile::Impl {
#ifdef _WIN32
    Handle file;
    bool writable;

    Impl(const std::filesystem::path& path, bool create)
        : file(CreateFileW(path.c_str(), create ? GENERIC_READ | GENERIC_WRITE | DELETE : GENERIC_READ,
                           create ? 0 : FILE_SHARE_READ, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                           direct_flags, nullptr)),
          writable(create) {
        if (file.value == INVALID_HANDLE_VALUE) {
            windows_error(create ? "CreateFileW(CREATE_NEW)" : "CreateFileW(OPEN_EXISTING, read-only)");
        }
    }

    std::size_t transfer(const DirectFileInfo& info, std::uint64_t offset, std::size_t bytes,
                         std::uint8_t* destination, const std::uint8_t* source, ReadTransferProbe* probe = nullptr) {
        const void* buffer = destination ? destination : source;
        if (!buffer || bytes == 0 || bytes > std::numeric_limits<DWORD>::max() ||
            reinterpret_cast<std::uintptr_t>(buffer) % info.alignment_bytes != 0 ||
            bytes % info.alignment_bytes != 0 || offset % info.alignment_bytes != 0) {
            throw std::invalid_argument("misaligned or invalid unbuffered SSD transfer");
        }
        if (offset > info.file_bytes || bytes > info.file_bytes - offset) {
            throw std::out_of_range("SSD transfer exceeds backing capacity");
        }
        Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!event.value) windows_error("CreateEventW(SSD request)");
        OVERLAPPED request{};
        request.Offset = static_cast<DWORD>(offset);
        request.OffsetHigh = static_cast<DWORD>(offset >> 32);
        request.hEvent = event.value;
        const auto length = static_cast<DWORD>(bytes);
        const BOOL started = destination
            ? ReadFile(file.value, destination, length, nullptr, &request)
            : WriteFile(file.value, source, length, nullptr, &request);
        const DWORD error = started ? ERROR_SUCCESS : GetLastError();
        if (!started && error != ERROR_IO_PENDING) windows_error(destination ? "ReadFile" : "WriteFile", error);
        if (probe) probe->observe({offset,bytes,0,destination,&request,event.value,error,
                                   ReadTransferKind::WindowsOverlapped});
        DWORD completed = 0;
        if (!GetOverlappedResult(file.value, &request, &completed, TRUE)) {
            windows_error(destination ? "GetOverlappedResult(read)" : "GetOverlappedResult(write)");
        }
        if (completed > length) throw std::runtime_error("SSD transfer exceeded submitted length");
        return completed;
    }
#endif
};

DirectFile::DirectFile(const std::filesystem::path& path, std::uint64_t file_bytes) {
#ifdef _WIN32
    if (file_bytes == 0 || file_bytes > static_cast<std::uint64_t>(std::numeric_limits<LONGLONG>::max())) {
        throw std::invalid_argument("invalid SSD file capacity");
    }
    impl_ = std::make_unique<Impl>(path, true);
    const auto file = impl_->file.value;
    try {
        info_ = describe_file(file);
        if (file_bytes % info_.alignment_bytes != 0) {
            throw std::invalid_argument("SSD file capacity is misaligned");
        }
        FILE_ALLOCATION_INFO allocation{};
        allocation.AllocationSize.QuadPart = static_cast<LONGLONG>(file_bytes);
        if (!SetFileInformationByHandle(file, FileAllocationInfo, &allocation, sizeof(allocation))) {
            windows_error("FileAllocationInfo");
        }
        FILE_END_OF_FILE_INFO eof{};
        eof.EndOfFile = allocation.AllocationSize;
        if (!SetFileInformationByHandle(file, FileEndOfFileInfo, &eof, sizeof(eof))) {
            windows_error("FileEndOfFileInfo");
        }
        info_.file_bytes = check_capacity(file, info_);
        if (info_.file_bytes != file_bytes) throw std::runtime_error("SSD capacity mismatch");
    } catch (...) {
        // Delete by our still-exclusive CREATE_NEW handle. Never unlink by a
        // path that may subsequently refer to another caller's file.
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
        throw;
    }
#else
    (void)path; (void)file_bytes;
    unsupported();
#endif
}

DirectFile::DirectFile(const std::filesystem::path& path, DirectFileMode mode) {
    if (mode != DirectFileMode::OpenReadOnly) throw std::invalid_argument("unknown direct file mode");
#ifdef _WIN32
    impl_ = std::make_unique<Impl>(path, false);
    info_ = describe_file(impl_->file.value);
    info_.file_bytes = check_capacity(impl_->file.value, info_);
#else
    (void)path;
    unsupported();
#endif
}

DirectFile::~DirectFile() = default;

std::size_t DirectFile::read(std::uint64_t offset, std::uint8_t* buffer, std::size_t bytes, ReadTransferProbe* probe) {
#ifdef _WIN32
    return impl_->transfer(info_, offset, bytes, buffer, nullptr, probe);
#else
    (void)offset; (void)buffer; (void)bytes; (void)probe;
    unsupported();
#endif
}

std::size_t DirectFile::write(std::uint64_t offset, const std::uint8_t* buffer, std::size_t bytes) {
#ifdef _WIN32
    if (!impl_->writable) throw std::logic_error("SSD backing is read-only");
    return impl_->transfer(info_, offset, bytes, nullptr, buffer);
#else
    (void)offset; (void)buffer; (void)bytes;
    unsupported();
#endif
}
#endif

} // namespace hbf_eventlab::data
