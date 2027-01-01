#include "hammurabi/storage/file_storage.h"

#include <fcntl.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/storage/file.h>
#include <hammurabi/wire/codec.h>
#include <hammurabi/wire/crc32.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace hammurabi::storage {

namespace {

constexpr std::uint32_t hard_state_magic = 0x484D4853; // "HMHS": hammurabi hard state
constexpr std::uint8_t hard_state_version = 1;
constexpr std::size_t crc_size = 4;

// [magic u32][version u8][term u64][has_vote bool][vote u32][crc32 u32 of everything before it]
std::vector<std::byte> encode_hard_state(const raft::hard_state& state) {
    wire::writer w;
    w.u32(hard_state_magic);
    w.u8(hard_state_version);
    w.u64(state.term);
    w.boolean(state.voted_for.has_value());
    w.u32(state.voted_for.value_or(0));
    auto bytes = std::move(w).take();
    wire::writer crc;
    crc.u32(wire::crc32(bytes));
    const auto tail = std::move(crc).take();
    bytes.insert(bytes.end(), tail.begin(), tail.end());
    return bytes;
}

std::optional<raft::hard_state> decode_hard_state(std::span<const std::byte> bytes) {
    if (bytes.size() < crc_size) {
        return std::nullopt;
    }
    const auto body = bytes.first(bytes.size() - crc_size);
    wire::reader tail{bytes.last(crc_size)};
    if (tail.u32() != wire::crc32(body)) {
        return std::nullopt;
    }
    wire::reader r{body};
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

file open_locked(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    auto lock = file::open(directory / "lock", O_RDWR | O_CREAT);
    if (!lock.try_lock()) {
        throw std::runtime_error(std::format("{} is in use by another server", directory.string()));
    }
    return lock;
}

file open_log(const std::filesystem::path& directory) {
    auto log = file::open(directory / "log", O_RDWR | O_CREAT | O_APPEND);
    sync_directory(directory); // a new file must not vanish in a crash, together with the entries synced into it
    return log;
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
    // A leftover hard_state.tmp is ignored: the crash came before its rename, so it was never in effect.
    const auto path = directory_ / "hard_state";
    if (std::filesystem::exists(path)) {
        const auto hard = decode_hard_state(file::open(path, O_RDONLY).read_all());
        if (!hard) {
            // The rename makes a torn hard_state impossible, so this is a damaged disk: starting with term 0 and no
            // vote could vote twice in one term (section 5.7, example 1).
            throw std::runtime_error(std::format("{} is corrupt", path.string()));
        }
        result.hard = *hard;
    }

    // Read records up to the first one that is incomplete or damaged, and cut the file there. Such a record can
    // only come from a crash during append(), before its sync returned. Until then nobody was told about the entry:
    // no reply was sent and no vote cast. Dropping it is the same as if the crash had come a moment earlier.
    const auto bytes = log_.read_all();
    offsets_.clear();
    std::uint64_t offset = 0;
    while (const auto r = read_record(std::span{bytes}.subspan(offset))) {
        offsets_.push_back(offset);
        result.log.push_back(r->entry);
        offset += r->size;
    }
    discarded_bytes_ = bytes.size() - offset;
    if (discarded_bytes_ > 0) {
        log_.truncate(offset);
        log_.sync();
    }
    end_ = offset;
    return result;
}

void file_storage::save_hard_state(const raft::hard_state& state) {
    // rename either happens completely or not at all, so after a crash there is the old hard_state or the new one,
    // never a mix. Syncing the directory makes the rename itself durable.
    const auto tmp = directory_ / "hard_state.tmp";
    {
        auto f = file::open(tmp, O_WRONLY | O_CREAT | O_TRUNC);
        f.write_all(encode_hard_state(state));
        f.sync();
    }
    std::filesystem::rename(tmp, directory_ / "hard_state");
    sync_directory(directory_);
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
    assert(first_removed >= 1 && first_removed <= offsets_.size());
    const auto offset = offsets_[first_removed - 1]; // where the first removed record starts
    log_.truncate(offset);
    log_.sync();
    offsets_.resize(first_removed - 1);
    end_ = offset;
}

void file_storage::save_snapshot(const raft::snapshot& /*s*/) {
    throw std::logic_error("file_storage: snapshots are not stored on disk yet (step 10.5)");
}

} // namespace hammurabi::storage
