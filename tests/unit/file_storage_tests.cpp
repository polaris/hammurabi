#include "raft_string_makers.h" // IWYU pragma: keep

#include <catch2/catch_test_macros.hpp>
#include <fcntl.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>
#include <hammurabi/storage/file_storage.h>
#include <support/temp_dir.h>

#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using hammurabi::raft::hard_state;
using hammurabi::storage::file;
using hammurabi::storage::file_storage;
using hammurabi::testing::temp_dir;

std::vector<std::byte> bytes_of(std::string_view text) {
    const auto b = std::as_bytes(std::span{text});
    return {b.begin(), b.end()};
}

void overwrite(const std::filesystem::path& path, std::span<const std::byte> content) {
    auto f = file::open(path, O_WRONLY | O_CREAT | O_TRUNC);
    f.write_all(content);
}

std::vector<std::byte> read(const std::filesystem::path& path) {
    return file::open(path, O_RDONLY).read_all();
}

} // namespace

TEST_CASE("file: write, read back, truncate, size", "[storage]") {
    const temp_dir dir;
    auto f = file::open(dir.path() / "f", O_RDWR | O_CREAT | O_APPEND);
    f.write_all(bytes_of("hello "));
    f.write_all(bytes_of("world"));
    f.sync();
    CHECK(f.size() == 11);
    CHECK(f.read_all() == bytes_of("hello world"));
    f.truncate(5);
    CHECK(f.read_all() == bytes_of("hello"));
}

TEST_CASE("file: opening a missing file throws std::system_error", "[storage]") {
    const temp_dir dir;
    CHECK_THROWS_AS(file::open(dir.path() / "missing", O_RDONLY), std::system_error);
}

TEST_CASE("file: exactly one owner closes the descriptor", "[storage]") {
    const temp_dir dir;
    int fd = -1;
    {
        auto first = file::open(dir.path() / "f", O_RDWR | O_CREAT);
        fd = first.descriptor();
        REQUIRE(fd >= 0);
        file second = std::move(first);
        CHECK(first.descriptor() == -1); // NOLINT(bugprone-use-after-move): the moved-from state is the point
        CHECK(second.descriptor() == fd);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic
        CHECK(::fcntl(fd, F_GETFD) != -1); // still open: second owns it now
    }
    errno = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    CHECK(::fcntl(fd, F_GETFD) == -1); // closed when second was destroyed; the moved-from first did not close it
    CHECK(errno == EBADF);
}

TEST_CASE("file_storage: a fresh directory is created and starts empty", "[storage]") {
    const temp_dir dir;
    file_storage storage{dir.path() / "node" / "1"};
    const auto state = storage.load();
    CHECK(state.hard == hard_state{});
    CHECK(state.log.empty());
    CHECK(std::filesystem::is_directory(dir.path() / "node" / "1"));
}

TEST_CASE("file_storage: the hard state survives a restart", "[storage]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        storage.save_hard_state({.term = 7, .voted_for = 3});
        storage.save_hard_state({.term = 8, .voted_for = std::nullopt}); // the latest save wins
    }
    file_storage storage{dir.path()};
    CHECK(storage.load().hard == hard_state{.term = 8, .voted_for = std::nullopt});
    CHECK_FALSE(std::filesystem::exists(dir.path() / "hard_state.tmp")); // renamed into place
}

TEST_CASE("file_storage: a corrupt hard state is detected", "[storage]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        storage.save_hard_state({.term = 7, .voted_for = 3});
    }
    auto content = read(dir.path() / "hard_state");

    SECTION("a flipped byte: the CRC no longer matches") {
        content[8] ^= std::byte{0x01};
    }
    SECTION("cut short") {
        content.resize(content.size() - 1);
    }
    SECTION("empty") {
        content.clear();
    }
    overwrite(dir.path() / "hard_state", content);
    file_storage storage{dir.path()};
    CHECK_THROWS_AS(storage.load(), std::runtime_error);
}

TEST_CASE("file_storage: a leftover hard_state.tmp is ignored", "[storage]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        storage.save_hard_state({.term = 7, .voted_for = 3});
    }
    // A crash between writing the temp file and the rename leaves it behind, half-written or not.
    overwrite(dir.path() / "hard_state.tmp", bytes_of("garbage"));
    file_storage storage{dir.path()};
    CHECK(storage.load().hard == hard_state{.term = 7, .voted_for = 3});
}

TEST_CASE("file_storage: a directory is used by one storage at a time", "[storage]") {
    const temp_dir dir;
    {
        const file_storage first{dir.path()};
        CHECK_THROWS_AS(file_storage{dir.path()}, std::runtime_error);
    }
    CHECK_NOTHROW(file_storage{dir.path()}); // released with the first
}
