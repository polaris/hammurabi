#include "raft_string_makers.h" // IWYU pragma: keep
#include "raft_test_helpers.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <fcntl.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>
#include <hammurabi/storage/file_storage.h>
#include <hammurabi/wire/codec.h>
#include <hammurabi/wire/crc32.h>
#include <support/temp_dir.h>

#include <algorithm>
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

// Changes one byte of a file that ends in a CRC-32, and makes the CRC match again: the file is well formed, but says
// something else.
void patch(const std::filesystem::path& path, std::size_t offset, std::byte value) {
    auto content = read(path);
    content.at(offset) = value;
    hammurabi::wire::writer crc;
    crc.u32(hammurabi::wire::crc32(std::span{content}.first(content.size() - 4)));
    const auto tail = std::move(crc).take();
    std::ranges::copy(tail, content.end() - 4);
    overwrite(path, content);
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
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic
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

namespace {

using hammurabi::raft::entry_kind;
using hammurabi::raft::log_entry;

log_entry command(hammurabi::raft::term_t term, std::string_view text) {
    return {.term = term, .kind = entry_kind::command, .data = bytes_of(text)};
}

log_entry noop(hammurabi::raft::term_t term) {
    return {.term = term, .kind = entry_kind::noop, .data = {}};
}

std::vector<log_entry> reload(const std::filesystem::path& directory) {
    file_storage storage{directory};
    return storage.load().log;
}

} // namespace

TEST_CASE("file_storage: appended entries survive a restart", "[storage]") {
    const temp_dir dir;
    const std::vector entries{noop(1), command(1, "a"), command(2, "bb"), command(2, "")};
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::span{entries}.first(1));
        storage.append(std::span{entries}.subspan(1)); // a batch of three
    }
    CHECK(reload(dir.path()) == entries);
}

TEST_CASE("file_storage: truncate removes an entry and all after it, and append continues there", "[storage]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a"), command(1, "b"), command(1, "c")});
        storage.truncate(2); // a follower found a conflict at index 2
        storage.append(std::vector{command(2, "x")});
    }
    CHECK(reload(dir.path()) == std::vector{command(1, "a"), command(2, "x")});

    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.size() == 2);
        storage.truncate(1); // everything
    }
    CHECK(reload(dir.path()).empty());
}

TEST_CASE("file_storage: a torn tail is cut off at load, and appending continues after it", "[storage]") {
    const temp_dir dir;
    const std::vector entries{command(1, "a"), command(1, "b")};
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(entries);
    }
    const auto log_path = dir.path() / "log";
    const auto good = read(log_path);

    // What a crash in the middle of append() can leave behind.
    auto damaged = good;
    std::size_t junk = 0;
    SECTION("half a record header") {
        damaged.insert(damaged.end(), {std::byte{0}, std::byte{0}, std::byte{0}});
        junk = 3;
    }
    SECTION("a header that announces more bytes than follow") {
        damaged.insert(damaged.end(), {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{50}, std::byte{1},
                                       std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}});
        junk = 9;
    }
    SECTION("a complete record whose payload is wrong: the CRC does not match") {
        {
            file_storage storage{dir.path()};
            REQUIRE(storage.load().log == entries);
            storage.append(std::vector{command(1, "lost")});
        }
        damaged = read(log_path);
        damaged.back() ^= std::byte{0xFF}; // the length made it to disk, the last byte of the data did not
        junk = damaged.size() - good.size();
    }
    overwrite(log_path, damaged);

    {
        file_storage storage{dir.path()};
        CHECK(storage.load().log == entries);
        CHECK(storage.discarded_bytes() == junk);
        CHECK(read(log_path) == good); // cut off on disk too
        storage.append(std::vector{command(2, "c")});
    }
    file_storage storage{dir.path()};
    CHECK(storage.load().log == std::vector{command(1, "a"), command(1, "b"), command(2, "c")});
    CHECK(storage.discarded_bytes() == 0);
}

TEST_CASE("file_storage: a node votes, appends, and comes back with the same state", "[storage]") {
    using namespace hammurabi::raft;

    const temp_dir dir;
    const config cfg{.self = 1, .bootstrap = testing::voters({1}), .random_seed = 1};
    std::vector<log_entry> log_before;
    {
        file_storage storage{dir.path()};
        node n{cfg, &storage};
        for (int i = 0; i < 100 && n.current_role() != role::leader; ++i) {
            n.tick(); // a one-node cluster: it votes for itself and wins, then appends its no-op
        }
        REQUIRE(n.current_role() == role::leader);
        REQUIRE(n.propose(bytes_of("put a 1")).has_value());
        log_before = std::vector(n.log().begin(), n.log().end());
    }

    file_storage storage{dir.path()};
    CHECK(storage.load().hard == hard_state{.term = 1, .voted_for = 1});
    node n{cfg, &storage};
    CHECK(n.current_term() == 1);
    CHECK(std::vector(n.log().begin(), n.log().end()) == log_before);
    CHECK(log_before.size() == 2); // the no-op and the command
}

namespace {

using hammurabi::raft::snapshot;

// A crash, as the disk would see it: the files as they were at some earlier moment.
struct saved_files {
    std::vector<std::byte> log;
    explicit saved_files(const std::filesystem::path& directory) : log{read(directory / "log")} {}
};

} // namespace

TEST_CASE("file_storage: a snapshot survives a restart, and the log keeps only the entries after it",
          "[storage][snapshot]") {
    const temp_dir dir;
    const snapshot first{.last_index = 2, .last_term = 1, .data = bytes_of("state after 2")};
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a"), command(1, "b"), command(2, "c")});
        storage.save_snapshot(first);
        storage.append(std::vector{command(2, "d")}); // index 4: appending goes on behind the snapshot
    }
    {
        file_storage storage{dir.path()};
        const auto state = storage.load();
        CHECK(state.snap == first);
        CHECK(state.log == std::vector{command(2, "c"), command(2, "d")});
        CHECK_FALSE(std::filesystem::exists(dir.path() / "snapshot.tmp")); // both renamed into place
        CHECK_FALSE(std::filesystem::exists(dir.path() / "log.tmp"));

        storage.truncate(4); // indexes stay absolute: 4 is "d"
        storage.save_snapshot({.last_index = 3, .last_term = 2, .data = bytes_of("state after 3")});
        storage.append(std::vector{command(3, "e")});
    }
    file_storage storage{dir.path()};
    const auto state = storage.load();
    CHECK(state.snap == snapshot{.last_index = 3, .last_term = 2, .data = bytes_of("state after 3")});
    CHECK(state.log == std::vector{command(3, "e")});
}

TEST_CASE("file_storage: a snapshot beyond the end of the log leaves a log that continues after it",
          "[storage][snapshot]") {
    // What installing a leader's snapshot does to a follower whose log is short.
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a"), command(1, "b")});
        storage.save_snapshot({.last_index = 5, .last_term = 3, .data = bytes_of("state after 5")});
        storage.append(std::vector{command(3, "f")}); // index 6
    }
    file_storage storage{dir.path()};
    const auto state = storage.load();
    CHECK(state.snap.last_index == 5);
    CHECK(state.log == std::vector{command(3, "f")});
}

TEST_CASE("file_storage: a crash between saving the snapshot and replacing the log", "[storage][snapshot]") {
    // save_snapshot writes the snapshot file, then replaces the log. The test puts the old log back, as if the
    // crash came before the rename. load skips the records the snapshot covers and replaces the log itself.
    const temp_dir dir;
    snapshot snap;
    std::vector<log_entry> after;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        SECTION("the old log goes on after the snapshot") {
            storage.append(std::vector{command(1, "a"), command(1, "b"), command(2, "c")});
            snap = {.last_index = 2, .last_term = 1, .data = bytes_of("state after 2")};
            after = {command(2, "c")};
        }
        SECTION("the old log ends before the snapshot does, as after an install") {
            // Here only replacing the log in load helps: appended to the old file, the next entry would follow "b"
            // and be read back as index 3.
            storage.append(std::vector{command(1, "a"), command(1, "b")});
            snap = {.last_index = 5, .last_term = 3, .data = bytes_of("state after 5")};
        }
        const saved_files before_rename{dir.path()};
        storage.save_snapshot(snap);
        overwrite(dir.path() / "log", before_rename.log);
    }
    {
        file_storage storage{dir.path()};
        const auto state = storage.load();
        CHECK(state.snap == snap);
        CHECK(state.log == after);
        storage.append(std::vector{command(4, "next")}); // index snap.last_index + after.size() + 1
    }
    after.push_back(command(4, "next"));
    file_storage storage{dir.path()};
    const auto state = storage.load();
    CHECK(state.snap == snap);
    CHECK(state.log == after);
}

TEST_CASE("file_storage: a corrupt snapshot is detected", "[storage][snapshot]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a")});
        storage.save_snapshot({.last_index = 1, .last_term = 1, .data = bytes_of("state")});
    }
    auto content = read(dir.path() / "snapshot");

    SECTION("a flipped byte: the CRC no longer matches") {
        content[10] ^= std::byte{0x01};
    }
    SECTION("cut short") {
        content.resize(content.size() - 1);
    }
    SECTION("empty") {
        content.clear();
    }
    overwrite(dir.path() / "snapshot", content);
    file_storage storage{dir.path()};
    CHECK_THROWS_AS(storage.load(), std::runtime_error);
}

TEST_CASE("file_storage: a snapshot keeps its configuration, the first one at index 0 too",
          "[storage][snapshot][membership]") {
    using namespace hammurabi::raft;

    const temp_dir dir;
    const snapshot initial{.config = testing::voters({1, 2, 3})}; // what bootstrapping writes
    auto with_4 = testing::voters({1, 2, 3, 4});
    with_4.members.back().voter = false;
    const snapshot later{.last_index = 1, .last_term = 1, .config = with_4, .data = bytes_of("state after 1")};
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().snap == snapshot{});
        storage.save_snapshot(initial);
        storage.append(std::vector{command(1, "a")});
    }
    {
        file_storage storage{dir.path()};
        const auto state = storage.load();
        CHECK(state.snap == initial);
        CHECK(state.log == std::vector{command(1, "a")}); // the log goes on at index 1
        storage.save_snapshot(later);
    }
    file_storage storage{dir.path()};
    CHECK(storage.load().snap == later);
}

TEST_CASE("file_storage: a well-formed snapshot file with impossible content is rejected",
          "[storage][snapshot][membership]") {
    using namespace hammurabi::raft;

    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.save_snapshot({.config = testing::voters({1})});
    }
    SECTION("version 1, from before the configuration was in it") {
        patch(dir.path() / "snapshot", 4, std::byte{1}); // after the magic number
    }
    SECTION("a term for index 0, before the first entry") {
        patch(dir.path() / "snapshot", 4 + 1 + 8 + 7, std::byte{1}); // the last byte of the term
    }
    SECTION("a configuration that does not decode") {
        patch(dir.path() / "snapshot", 4 + 1 + 8 + 8, std::byte{0xff}); // the member count: four billion
    }
    file_storage storage{dir.path()};
    CHECK_THROWS_WITH(storage.load(), Catch::Matchers::ContainsSubstring("corrupt"));
}

TEST_CASE("file_storage: a log without a valid header is rejected", "[storage][snapshot]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a"), command(1, "b")});
    }
    auto content = read(dir.path() / "log");

    SECTION("records only, as older versions wrote them") {
        content.erase(content.begin(), content.begin() + 17); // the header
        overwrite(dir.path() / "log", content);
        file_storage storage{dir.path()};
        CHECK_THROWS_WITH(storage.load(), Catch::Matchers::ContainsSubstring("no header"));
    }
    SECTION("an empty file") {
        overwrite(dir.path() / "log", {});
        file_storage storage{dir.path()};
        CHECK_THROWS_WITH(storage.load(), Catch::Matchers::ContainsSubstring("no header"));
    }
    SECTION("a damaged header: the CRC no longer matches") {
        content[8] ^= std::byte{0x01}; // inside the first index
        overwrite(dir.path() / "log", content);
        file_storage storage{dir.path()};
        CHECK_THROWS_WITH(storage.load(), Catch::Matchers::ContainsSubstring("corrupt header"));
    }
}

TEST_CASE("file_storage: a log that starts after the snapshot ends is rejected", "[storage][snapshot]") {
    const temp_dir dir;
    {
        file_storage storage{dir.path()};
        REQUIRE(storage.load().log.empty());
        storage.append(std::vector{command(1, "a"), command(1, "b")});
        storage.save_snapshot({.last_index = 1, .last_term = 1, .data = bytes_of("state")});
    }
    std::filesystem::remove(dir.path() / "snapshot"); // the log starts at 2, and entry 1 is nowhere
    file_storage storage{dir.path()};
    CHECK_THROWS_AS(storage.load(), std::runtime_error);
}

TEST_CASE("file_storage: a node compacts, and comes back from its snapshot", "[storage][snapshot]") {
    using namespace hammurabi::raft;

    const temp_dir dir;
    const config cfg{.self = 1, .bootstrap = testing::voters({1}), .random_seed = 1};
    std::vector<log_entry> log_before;
    {
        file_storage storage{dir.path()};
        node n{cfg, &storage};
        for (int i = 0; i < 100 && n.current_role() != role::leader; ++i) {
            n.tick();
        }
        REQUIRE(n.current_role() == role::leader);
        REQUIRE(n.propose(bytes_of("put a 1")).has_value()); // a one-node cluster commits at once
        REQUIRE(n.propose(bytes_of("put b 2")).has_value());
        REQUIRE(n.take_output().committed.size() == 3); // the no-op and both commands
        n.compact(2, bytes_of("state after 2"));
        log_before = std::vector(n.log().begin(), n.log().end());
    }

    file_storage storage{dir.path()};
    node n{cfg, &storage};
    CHECK(n.snapshot_index() == 2);
    CHECK(std::vector(n.log().begin(), n.log().end()) == log_before);
    CHECK(n.take_output().restore ==
          snapshot{.last_index = 2, .last_term = 1, .config = testing::voters({1}), .data = bytes_of("state after 2")});
}
