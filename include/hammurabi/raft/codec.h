#ifndef HAMMURABI_RAFT_CODEC_H
#define HAMMURABI_RAFT_CODEC_H

#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/wire/codec.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace hammurabi::raft {

// 2: append_entries and its reply carry a round (step 8.1). 3: install_snapshot and its reply (step 10.3).
inline constexpr std::uint8_t wire_version = 3;

enum class message_type : std::uint8_t {
    request_vote = 1,
    request_vote_reply = 2,
    append_entries = 3,
    append_entries_reply = 4,
    install_snapshot = 5,
    install_snapshot_reply = 6
};

[[nodiscard]] std::vector<std::byte> encode(const envelope& env);
[[nodiscard]] std::expected<envelope, wire::decode_error> decode_envelope(std::span<const std::byte> datagram);

[[nodiscard]] std::size_t encoded_size(const log_entry& entry); // used for batching in step 4.4

// One log entry on its own, in the same layout as inside AppendEntries. The log file stores these (step 6.4).
[[nodiscard]] std::vector<std::byte> encode(const log_entry& entry);
[[nodiscard]] std::expected<log_entry, wire::decode_error> decode_log_entry(std::span<const std::byte> bytes);

} // namespace hammurabi::raft

#endif // HAMMURABI_RAFT_CODEC_H
