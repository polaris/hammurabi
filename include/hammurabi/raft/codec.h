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
// 4: configuration entries, and a snapshot's payload starts with its configuration (step 11.1).
inline constexpr std::uint8_t wire_version = 4;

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
// The data of a configuration entry must be a valid configuration.
[[nodiscard]] std::vector<std::byte> encode(const log_entry& entry);
[[nodiscard]] std::expected<log_entry, wire::decode_error> decode_log_entry(std::span<const std::byte> bytes);

// A configuration: the data of a configuration entry, and the start of a snapshot's payload (step 11.1).
// [u32 count], then per member [u32 id][string raft address][string client address][bool voter]. The decoder takes
// only ascending ids, each once and none of them 0, so every configuration has one encoding.
[[nodiscard]] std::vector<std::byte> encode(const configuration& config);
[[nodiscard]] std::expected<configuration, wire::decode_error> decode_configuration(std::span<const std::byte> bytes);

// A snapshot as InstallSnapshot sends it and the snapshot file holds it: the encoded configuration, then the state
// machine's bytes. state points into the bytes given to the decoder.
struct snapshot_payload {
    configuration config;
    std::span<const std::byte> state;
};
[[nodiscard]] std::expected<snapshot_payload, wire::decode_error>
decode_snapshot_payload(std::span<const std::byte> bytes);

} // namespace hammurabi::raft

#endif // HAMMURABI_RAFT_CODEC_H
