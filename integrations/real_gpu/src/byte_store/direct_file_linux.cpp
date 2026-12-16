#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "hbf_eventlab/data/direct_file.hpp"
#include "hbf_eventlab/data/read_transfer_probe.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace hbf_eventlab::data {
namespace {
namespace fs = std::filesystem;

[[noreturn]] void file_error(const char* operation, int error = errno) {
    throw std::system_error(error, std::generic_category(), operation);
}

struct Descriptor {
    int value;
    Descriptor(int fd, const char* operation) : value(fd) {
        if (fd == -1) file_error(operation);
    }
    ~Descriptor() { ::close(value); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
};

fs::path proc_fd(int fd) {
    return fs::path("/proc/self/fd") / std::to_string(fd);
}

struct stat regular_file_status(int fd) {
    struct stat status{};
    if (::fstat(fd, &status) == -1) file_error("fstat(SSD backing)");
    if (!S_ISREG(status.st_mode)) throw std::invalid_argument("SSD backing must be a regular file");
    return status;
}

DirectFileInfo describe_file(int fd) {
    DirectFileInfo info;
    const auto status = regular_file_status(fd);
    info.device_id = status.st_dev;
    info.inode = status.st_ino;
#ifdef STATX_DIOALIGN
    struct statx alignment{};
    if (::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &alignment) == -1) {
        file_error("statx(STATX_DIOALIGN) on SSD backing");
    }
    if (!(alignment.stx_mask & STATX_DIOALIGN) || !alignment.stx_dio_mem_align ||
        !alignment.stx_dio_offset_align) {
        file_error("SSD filesystem did not report usable STATX_DIOALIGN", EOPNOTSUPP);
    }
    info.memory_alignment_bytes = alignment.stx_dio_mem_align;
    info.offset_alignment_bytes = alignment.stx_dio_offset_align;
    if (AlignedPage::size_bytes % info.memory_alignment_bytes != 0 ||
        AlignedPage::size_bytes % info.offset_alignment_bytes != 0) {
        throw std::runtime_error("SSD direct I/O alignment is incompatible with 4096-byte pages");
    }
    info.alignment_bytes = std::max(info.memory_alignment_bytes, info.offset_alignment_bytes);
    return info;
#else
    file_error("building Linux direct SSD backing requires headers with STATX_DIOALIGN", EOPNOTSUPP);
#endif
}

std::uint64_t check_capacity(int fd, const DirectFileInfo& info) {
    const auto status = regular_file_status(fd);
    if (status.st_size <= 0) throw std::runtime_error("SSD backing must be nonempty");
    const auto bytes = static_cast<std::uint64_t>(status.st_size);
    const auto required_blocks = bytes / 512 + (bytes % 512 != 0);
    if (bytes % info.offset_alignment_bytes != 0 || status.st_blocks < 0 ||
        static_cast<std::uint64_t>(status.st_blocks) < required_blocks) {
        throw std::runtime_error("SSD backing must be fully allocated and aligned");
    }
    return bytes;
}

// st_blocks can include allocations beyond EOF or filesystem metadata. On
// reopen, verify that every byte in the logical range has an allocated extent.
// Unwritten extents are valid: fallocate reserves space before any actual write.
void check_allocated_range(int fd, std::uint64_t bytes) {
    constexpr unsigned batch = 32;
    alignas(fiemap) unsigned char storage[sizeof(fiemap) + batch * sizeof(fiemap_extent)]{};
    auto* map = new (storage) fiemap{};
    std::uint64_t covered = 0;
    while (covered < bytes) {
        map->fm_start = covered;
        map->fm_length = bytes - covered;
        map->fm_extent_count = batch;
        if (::ioctl(fd, FS_IOC_FIEMAP, map) == -1) file_error("FIEMAP(SSD backing allocation)");
        if (!map->fm_mapped_extents) throw std::runtime_error("hole in SSD backing");
        for (unsigned i = 0; i < map->fm_mapped_extents; ++i) {
            const auto& extent = map->fm_extents[i];
            if (extent.fe_logical > covered || extent.fe_length <= covered - extent.fe_logical ||
                (extent.fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC))) {
                throw std::runtime_error("unallocated range in SSD backing");
            }
            if (extent.fe_length >= bytes - extent.fe_logical) return;
            covered = extent.fe_logical + extent.fe_length;
        }
    }
}
} // namespace

struct DirectFile::Impl {
    Descriptor file;
    bool writable;
    Impl(int directory, const fs::path& path, bool create)
        : file(::openat(directory, path.c_str(), O_DIRECT | O_CLOEXEC |
                        (create ? O_TMPFILE | O_RDWR : O_RDONLY), 0600),
               create ? "openat(O_TMPFILE | O_DIRECT)" : "openat(O_RDONLY | O_DIRECT)"),
          writable(create) {
        if (::flock(file.value, (create ? LOCK_EX : LOCK_SH) | LOCK_NB) == -1) {
            file_error("flock(SSD backing)");
        }
    }

    std::size_t transfer(const DirectFileInfo& info, std::uint64_t offset, std::size_t bytes,
                         std::uint8_t* destination, const std::uint8_t* source,
                         ReadTransferProbe* probe = nullptr) const {
        const void* buffer = destination ? destination : source;
        if (!buffer || !bytes || bytes > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max()) ||
            reinterpret_cast<std::uintptr_t>(buffer) % info.memory_alignment_bytes != 0 ||
            bytes % info.offset_alignment_bytes != 0 || offset % info.offset_alignment_bytes != 0) {
            throw std::invalid_argument("misaligned or invalid direct SSD transfer");
        }
        if (offset > info.file_bytes || bytes > info.file_bytes - offset) {
            throw std::out_of_range("SSD transfer exceeds backing capacity");
        }
        ssize_t completed;
        do {
            completed = destination ? ::pread(file.value, destination, bytes, static_cast<off_t>(offset))
                                    : ::pwrite(file.value, source, bytes, static_cast<off_t>(offset));
        } while (completed == -1 && errno == EINTR);
        const int error = completed == -1 ? errno : 0;
        const auto copied = completed == -1 ? std::size_t{0} : static_cast<std::size_t>(completed);
        if (probe) probe->observe({offset, bytes, copied, destination, &file.value, nullptr,
                                   static_cast<unsigned>(error), ReadTransferKind::LinuxSynchronous});
        if (error) file_error(destination ? "pread(SSD backing)" : "pwrite(SSD backing)", error);
        return copied;
    }
};

DirectFile::DirectFile(const fs::path& path, std::uint64_t file_bytes) {
    if (!file_bytes || file_bytes > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        throw std::invalid_argument("invalid SSD file capacity");
    }
    const auto name = path.filename();
    if (name.empty()) throw std::invalid_argument("empty SSD backing filename");
    const auto parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
    Descriptor directory(::open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC), "open(SSD directory)");
    struct stat existing{};
    if (::fstatat(directory.value, name.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        file_error("SSD backing already exists", EEXIST);
    }
    if (errno != ENOENT) file_error("fstatat(SSD backing)");

    // Publish the initialized inode exclusively in the pinned directory. If any
    // step fails (including a racing creator), close reclaims our unnamed file.
    impl_ = std::make_unique<Impl>(directory.value, ".", true);
    const int fd = impl_->file.value;
    info_ = describe_file(fd);
    if (file_bytes % info_.offset_alignment_bytes != 0) {
        throw std::invalid_argument("SSD file capacity is misaligned");
    }
    if (::fallocate(fd, 0, 0, static_cast<off_t>(file_bytes)) == -1) file_error("fallocate(SSD backing)");
    info_.file_bytes = check_capacity(fd, info_);
    if (info_.file_bytes != file_bytes) throw std::runtime_error("SSD capacity mismatch");
    info_.final_path = fs::read_symlink(proc_fd(directory.value)) / name;
    // The procfs form of linkat works for unprivileged owners of O_TMPFILE files.
    const auto source = proc_fd(fd);
    if (::linkat(AT_FDCWD, source.c_str(), directory.value, name.c_str(), AT_SYMLINK_FOLLOW) == -1) {
        file_error("linkat(exclusive SSD backing)");
    }
}

DirectFile::DirectFile(const fs::path& path, DirectFileMode mode) {
    if (mode != DirectFileMode::OpenReadOnly) throw std::invalid_argument("unknown direct file mode");
    // Pin and check the inode before opening it for I/O, even if the name is replaced.
    Descriptor entry(::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC), "open(SSD backing identity)");
    regular_file_status(entry.value);
    impl_ = std::make_unique<Impl>(AT_FDCWD, proc_fd(entry.value), false);
    const int fd = impl_->file.value;
    info_ = describe_file(fd);
    info_.file_bytes = check_capacity(fd, info_);
    check_allocated_range(fd, info_.file_bytes);
    info_.final_path = fs::read_symlink(proc_fd(fd));
}

DirectFile::~DirectFile() = default;

std::size_t DirectFile::read(std::uint64_t offset, std::uint8_t* buffer, std::size_t bytes,
                             ReadTransferProbe* probe) {
    return impl_->transfer(info_, offset, bytes, buffer, nullptr, probe);
}

std::size_t DirectFile::write(std::uint64_t offset, const std::uint8_t* buffer, std::size_t bytes) {
    if (!impl_->writable) throw std::logic_error("SSD backing is read-only");
    return impl_->transfer(info_, offset, bytes, nullptr, buffer);
}
} // namespace hbf_eventlab::data
