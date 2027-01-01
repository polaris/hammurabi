#ifndef HAMMURABI_STORAGE_FILE_H
#define HAMMURABI_STORAGE_FILE_H

#include <sys/types.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace hammurabi::storage {

// Owns one POSIX file descriptor. Move-only: exactly one owner closes it, on every path, exceptions included.
//
// std::fstream cannot fsync, so durable storage needs the POSIX calls. Every failure throws std::system_error with
// errno: after a failed write or sync nobody knows what is on disk, so the server must stop (section 5.7).
class file {
public:
    // Opens path with the given open(2) flags; O_CLOEXEC is always added.
    [[nodiscard]] static file open(const std::filesystem::path& path, int flags, mode_t mode = 0644);

    file(file&& other) noexcept;
    file& operator=(file&& other) noexcept;
    file(const file&) = delete;
    file& operator=(const file&) = delete;
    ~file(); // closes the descriptor if this object still owns it

    void write_all(std::span<const std::byte> data);       // at the current position (the end, with O_APPEND)
    [[nodiscard]] std::vector<std::byte> read_all() const; // the whole file, from the start
    [[nodiscard]] std::vector<std::byte> read_from(std::uint64_t offset) const; // from offset to the end
    void sync(); // data and metadata on the disk: fsync, or fcntl(F_FULLFSYNC) on macOS
    void truncate(std::uint64_t size);
    [[nodiscard]] std::uint64_t size() const;
    // An exclusive flock(2), without waiting. False if another open file holds it, even in this process.
    [[nodiscard]] bool try_lock();
    [[nodiscard]] int descriptor() const { return fd_; } // -1 once moved from

private:
    explicit file(int fd) : fd_{fd} {}
    void close() noexcept;

    int fd_ = -1;
};

// Makes changes to the directory's entries durable, for example a rename into it.
void sync_directory(const std::filesystem::path& directory);

} // namespace hammurabi::storage

#endif // HAMMURABI_STORAGE_FILE_H
