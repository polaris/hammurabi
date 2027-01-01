#include "hammurabi/storage/file.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace hammurabi::storage {

namespace {

[[noreturn]] void throw_errno(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

} // namespace

file file::open(const std::filesystem::path& path, int flags, mode_t mode) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic
    const int fd = ::open(path.c_str(), flags | O_CLOEXEC, mode);
    if (fd < 0) {
        throw_errno(std::format("open {}", path.string()));
    }
    return file{fd};
}

file::file(file&& other) noexcept : fd_{std::exchange(other.fd_, -1)} {}

file& file::operator=(file&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

file::~file() {
    close();
}

void file::close() noexcept {
    if (fd_ >= 0) {
        // An error here cannot be reported from a destructor. It does not cost data: what must be durable was
        // synced before, and sync() reports its errors.
        ::close(fd_);
        fd_ = -1;
    }
}

void file::write_all(std::span<const std::byte> data) {
    while (!data.empty()) {
        const auto written = ::write(fd_, data.data(), data.size());
        if (written < 0) {
            if (errno == EINTR) {
                continue; // a signal arrived before anything was written: try again
            }
            throw_errno("write");
        }
        data = data.subspan(static_cast<std::size_t>(written)); // a short write: write the rest
    }
}

std::vector<std::byte> file::read_all() const {
    return read_from(0);
}

std::vector<std::byte> file::read_from(std::uint64_t offset) const {
    const auto end = size();
    std::vector<std::byte> result(end > offset ? end - offset : 0);
    std::size_t done = 0;
    while (done < result.size()) {
        const auto n = ::pread(fd_, result.data() + done, result.size() - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno("pread");
        }
        if (n == 0) {
            result.resize(done); // the file shrank meanwhile
            break;
        }
        done += static_cast<std::size_t>(n);
    }
    return result;
}

void file::sync() {
#ifdef __APPLE__
    // On macOS, fsync only hands the data to the drive, which may keep it in its volatile cache. F_FULLFSYNC asks
    // the drive to write it out (section 5.7). File systems without support for it fall back to fsync.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic
    if (::fcntl(fd_, F_FULLFSYNC) == 0) {
        return;
    }
    if (errno != ENOTSUP && errno != ENOTTY && errno != EINVAL) {
        throw_errno("fcntl(F_FULLFSYNC)");
    }
#endif
    if (::fsync(fd_) != 0) {
        throw_errno("fsync");
    }
}

void file::truncate(std::uint64_t size) {
    if (::ftruncate(fd_, static_cast<off_t>(size)) != 0) {
        throw_errno("ftruncate");
    }
}

std::uint64_t file::size() const {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
        throw_errno("fstat");
    }
    return static_cast<std::uint64_t>(st.st_size);
}

bool file::try_lock() {
    if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        return true;
    }
    if (errno == EWOULDBLOCK) {
        return false;
    }
    throw_errno("flock");
}

void sync_directory(const std::filesystem::path& directory) {
    auto dir = file::open(directory, O_RDONLY | O_DIRECTORY);
    dir.sync();
}

} // namespace hammurabi::storage
