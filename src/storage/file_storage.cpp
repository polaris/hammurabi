#include "hammurabi/storage/file_storage.h"

#include <fcntl.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>
#include <hammurabi/wire/codec.h>
#include <hammurabi/wire/crc32.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace hammurabi::storage {

namespace {

constexpr std::size_t crc_size = 4;

// Every file starts with a magic number and a version, so that no file is taken for another kind of file, or for
// one written by another version.
constexpr std::uint32_t hard_state_magic = 0x484D4853; // "HMHS": hammurabi hard state
constexpr std::uint8_t hard_state_version = 1;
constexpr std::uint32_t snapshot_magic = 0x484D534E; // "HMSN": hammurabi snapshot
constexpr std::uint8_t snapshot_version = 2;         // 2: with the configuration (step 11.1)
constexpr std::uint32_t log_magic = 0x484D4C47;      // "HMLG": hammurabi log
constexpr std::uint8_t log_version = 1;

constexpr std::size_t snapshot_header_size = 4 + 1 + 8 + 8;   // magic, version, last index, last term
constexpr std::size_t log_header_size = 4 + 1 + 8 + crc_size; // magic, version, first index, crc32

// bytes, followed by their CRC-32.
std::vector<std::byte> with_crc(std::vector<std::byte> bytes) {
    wire::writer crc;
    crc.u32(wire::crc32(bytes));
    const auto tail = std::move(crc).take();
    bytes.insert(bytes.end(), tail.begin(), tail.end());
    return bytes;
}

// The bytes before the CRC-32 at the end, if it matches them.
std::optional<std::span<const std::byte>> checked(std::span<const std::byte> bytes) {
    if (bytes.size() < crc_size) {
        return std::nullopt;
    }
    const auto body = bytes.first(bytes.size() - crc_size);
    wire::reader tail{bytes.last(crc_size)};
    if (tail.u32() != wire::crc32(body)) {
        return std::nullopt;
    }
    return body;
}

// [magic u32][version u8][term u64][has_vote bool][vote u32][crc32 u32 of everything before it]
std::vector<std::byte> encode_hard_state(const raft::hard_state& state) {
    wire::writer w;
    w.u32(hard_state_magic);
    w.u8(hard_state_version);
    w.u64(state.term);
    w.boolean(state.voted_for.has_value());
    w.u32(state.voted_for.value_or(0));
    return with_crc(std::move(w).take());
}

std::optional<raft::hard_state> decode_hard_state(std::span<const std::byte> bytes) {
    const auto body = checked(bytes);
    if (!body) {
        return std::nullopt;
    }
    wire::reader r{*body};
    const auto magic = r.u32();
    const auto version = r.u8();
    const auto term = r.u64();
    const auto has_vote = r.boolean();
    const auto vote = r.u32();
    if (!r.finish() || magic != hard_state_magic || version != hard_state_version) {
        return std::nullopt;
    }
    return raft::hard_state{.term = term, .voted_for = has_vote ? std::optional{vote} : std::nullopt};
}

// [magic u32][version u8][last index u64][last term u64][configuration][data][crc32 u32 of everything before it]
// The configuration is encoded as in a configuration entry; the data are all the bytes between it and the CRC.
std::vector<std::byte> encode_snapshot(const raft::snapshot& s) {
    wire::writer w;
    w.u32(snapshot_magic);
    w.u8(snapshot_version);
    w.u64(s.last_index);
    w.u64(s.last_term);
    auto bytes = std::move(w).take();
    const auto config = raft::encode(s.config);
    bytes.insert(bytes.end(), config.begin(), config.end());
    bytes.insert(bytes.end(), s.data.begin(), s.data.end());
    return with_crc(std::move(bytes));
}

std::optional<raft::snapshot> decode_snapshot(std::span<const std::byte> bytes) {
    const auto body = checked(bytes);
    if (!body || body->size() < snapshot_header_size) {
        return std::nullopt;
    }
    wire::reader r{body->first(snapshot_header_size)};
    const auto magic = r.u32();
    const auto version = r.u8();
    const auto last_index = r.u64();
    const auto last_term = r.u64();
    // Index 0 is the initial configuration (section 5.14): there is no entry before it, so no term either.
    if (!r.finish() || magic != snapshot_magic || version != snapshot_version || (last_index == 0 && last_term != 0)) {
        return std::nullopt;
    }
    const auto payload = raft::decode_snapshot_payload(body->subspan(snapshot_header_size));
    if (!payload) {
        return std::nullopt;
    }
    return raft::snapshot{.last_index = last_index,
                          .last_term = last_term,
                          .config = payload->config,
                          .data = {payload->state.begin(), payload->state.end()}};
}

// [magic u32][version u8][first index u64][crc32 u32 of everything before it]
std::vector<std::byte> encode_log_header(raft::log_index first) {
    wire::writer w;
    w.u32(log_magic);
    w.u8(log_version);
    w.u64(first);
    return with_crc(std::move(w).take());
}

// The index of the first record, from the header at the start of the log. Throws if it is missing or damaged.
raft::log_index read_log_header(std::span<const std::byte> bytes, const std::filesystem::path& path) {
    wire::reader magic{bytes.first(std::min(bytes.size(), std::size_t{4}))};
    if (magic.u32() != log_magic) {
        // Logs of versions before snapshots start with a record, and their indexes start at 1: without a header,
        // nothing says where this one starts. Every node of such a cluster has one, so all of them start over.
        throw std::runtime_error(std::format("{} has no header: an older version of hammurabi wrote it. Start the "
                                             "whole cluster again with empty data directories.",
                                             path.string()));
    }
    const auto header = checked(bytes.first(std::min(bytes.size(), log_header_size)));
    if (!header) {
        throw std::runtime_error(std::format("{} has a corrupt header", path.string()));
    }
    wire::reader r{*header};
    [[maybe_unused]] const auto checked_magic = r.u32();
    const auto version = r.u8();
    const auto first = r.u64();
    if (!r.finish() || version != log_version || first == 0) {
        throw std::runtime_error(std::format("{} has a corrupt header", path.string()));
    }
    return first;
}

// Writes a file so that after a crash there is the old version or the new one, never a mix: rename replaces it
// completely or not at all. Syncing the directory makes the rename itself durable. A temp file that a crash leaves
// behind was never in effect; it is ignored, and overwritten next time.
void replace_file(const std::filesystem::path& directory, std::string_view name, std::span<const std::byte> content) {
    const auto path = directory / name;
    auto tmp = path;
    tmp += ".tmp";
    {
        auto f = file::open(tmp, O_WRONLY | O_CREAT | O_TRUNC);
        f.write_all(content);
        f.sync();
    }
    std::filesystem::rename(tmp, path);
    sync_directory(directory);
}

file open_locked(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    auto lock = file::open(directory / "lock", O_RDWR | O_CREAT);
    if (!lock.try_lock()) {
        throw std::runtime_error(std::format("{} is in use by another server", directory.string()));
    }
    return lock;
}

file open_log(const std::filesystem::path& directory) {
    const auto path = directory / "log";
    if (!std::filesystem::exists(path)) {
        replace_file(directory, "log", encode_log_header(1)); // so there is never a log without its header
    }
    return file::open(path, O_RDWR | O_APPEND);
}

constexpr std::size_t record_header_size = 8; // u32 length, u32 crc32

// [u32 length][u32 crc32 of the payload][payload: the encoded entry]
void append_record(std::vector<std::byte>& out, const raft::log_entry& entry) {
    const auto payload = raft::encode(entry);
    wire::writer header;
    header.u32(wire::wire_length(payload.size()));
    header.u32(wire::crc32(payload));
    const auto h = std::move(header).take();
    out.insert(out.end(), h.begin(), h.end());
    out.insert(out.end(), payload.begin(), payload.end());
}

struct record {
    raft::log_entry entry;
    std::size_t size; // header and payload
};

// The record at the start of bytes, or nullopt if it is incomplete or damaged.
std::optional<record> read_record(std::span<const std::byte> bytes) {
    if (bytes.size() < record_header_size) {
        return std::nullopt;
    }
    wire::reader header{bytes.first(record_header_size)};
    const std::size_t length = header.u32();
    const auto crc = header.u32();
    const auto rest = bytes.subspan(record_header_size);
    if (length > rest.size()) {
        return std::nullopt; // the crash came before all of it was written
    }
    const auto payload = rest.first(length);
    if (wire::crc32(payload) != crc) {
        return std::nullopt; // written only partly, in the wrong order: the length was there, the data not yet
    }
    auto entry = raft::decode_log_entry(payload);
    if (!entry) {
        return std::nullopt;
    }
    return record{.entry = std::move(*entry), .size = record_header_size + length};
}

} // namespace

file_storage::file_storage(std::filesystem::path directory)
: directory_{std::move(directory)}
, lock_{open_locked(directory_)}
, log_{open_log(directory_)} {}

raft::persistent_state file_storage::load() {
    raft::persistent_state result;
    // Leftover .tmp files are ignored: the crash came before their rename, so they were never in effect.
    const auto hard_path = directory_ / "hard_state";
    if (std::filesystem::exists(hard_path)) {
        const auto hard = decode_hard_state(file::open(hard_path, O_RDONLY).read_all());
        if (!hard) {
            // The rename makes a torn hard_state impossible, so this is a damaged disk: starting with term 0 and no
            // vote could vote twice in one term (section 5.7, example 1).
            throw std::runtime_error(std::format("{} is corrupt", hard_path.string()));
        }
        result.hard = *hard;
    }
    const auto snapshot_path = directory_ / "snapshot";
    if (std::filesystem::exists(snapshot_path)) {
        auto snap = decode_snapshot(file::open(snapshot_path, O_RDONLY).read_all());
        if (!snap) {
            // Replaced atomically as well, so again a damaged disk. The committed entries it replaced are gone.
            throw std::runtime_error(std::format("{} is corrupt", snapshot_path.string()));
        }
        result.snap = std::move(*snap);
    }
    const auto covered = result.snap.last_index;

    const auto bytes = log_.read_all();
    first_index_ = read_log_header(bytes, directory_ / "log");
    if (first_index_ > covered + 1) {
        throw std::runtime_error(std::format("{} starts at index {}, but the snapshot ends at index {}",
                                             (directory_ / "log").string(), first_index_, covered));
    }

    // Read records up to the first one that is incomplete or damaged, and cut the file there. Such a record can
    // only come from a crash during append(), before its sync returned. Until then nobody was told about the entry:
    // no reply was sent and no vote cast. Dropping it is the same as if the crash had come a moment earlier.
    offsets_.clear();
    std::uint64_t offset = log_header_size;
    while (const auto r = read_record(std::span{bytes}.subspan(offset))) {
        if (first_index_ + offsets_.size() > covered) {
            result.log.push_back(r->entry);
        }
        offsets_.push_back(offset);
        offset += r->size;
    }
    discarded_bytes_ = bytes.size() - offset;
    if (discarded_bytes_ > 0) {
        log_.truncate(offset);
        log_.sync();
    }
    end_ = offset;

    // A crash in save_snapshot between its two steps leaves the new snapshot and the old log. The records the
    // snapshot covers were skipped above; now they go. Appending to this file could otherwise give the next entry
    // the wrong index: the records may end before the snapshot does, after an install.
    if (first_index_ <= covered) {
        replace_log(covered + 1);
    }
    return result;
}

void file_storage::save_hard_state(const raft::hard_state& state) {
    replace_file(directory_, "hard_state", encode_hard_state(state));
}

void file_storage::append(std::span<const raft::log_entry> entries) {
    std::vector<std::byte> batch;
    std::vector<std::uint64_t> offsets;
    for (const auto& entry : entries) {
        offsets.push_back(end_ + batch.size());
        append_record(batch, entry);
    }
    log_.write_all(batch); // O_APPEND: at the end of the file
    log_.sync();           // once for the whole batch: the disk, not the CPU, is the limit (section 5.4)
    offsets_.insert(offsets_.end(), offsets.begin(), offsets.end());
    end_ += batch.size();
}

void file_storage::truncate(raft::log_index first_removed) {
    assert(first_removed >= first_index_ && first_removed - first_index_ < offsets_.size());
    const auto kept = first_removed - first_index_;
    const auto offset = offsets_[kept]; // where the first removed record starts
    log_.truncate(offset);
    log_.sync();
    offsets_.resize(kept);
    end_ = offset;
}

void file_storage::save_snapshot(const raft::snapshot& s) {
    // 1. The snapshot: from here on, load finds it, whatever happens next.
    replace_file(directory_, "snapshot", encode_snapshot(s));
    // 2. A log without the entries it covers. A crash before the rename leaves the old log, and load finishes this.
    replace_log(s.last_index + 1);
}

void file_storage::replace_log(raft::log_index first) {
    assert(first >= first_index_);
    // The records from index first on, if the log reaches that far. They are copied byte for byte.
    const auto skipped = std::min<std::uint64_t>(first - first_index_, offsets_.size());
    const auto start = skipped < offsets_.size() ? offsets_[skipped] : end_;
    auto content = encode_log_header(first);
    const auto kept = log_.read_from(start);
    assert(kept.size() == end_ - start);
    content.insert(content.end(), kept.begin(), kept.end());
    replace_file(directory_, "log", content);
    log_ = file::open(directory_ / "log", O_RDWR | O_APPEND); // the old file goes when its descriptor closes

    // The kept records keep their sizes; only the bytes before them change.
    std::vector<std::uint64_t> offsets;
    for (auto k = skipped; k < offsets_.size(); ++k) {
        offsets.push_back(offsets_[k] - start + log_header_size);
    }
    offsets_ = std::move(offsets);
    first_index_ = first;
    end_ = log_header_size + kept.size();
}

} // namespace hammurabi::storage
