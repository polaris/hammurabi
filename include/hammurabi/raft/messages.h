#ifndef HAMMURABI_RAFT_MESSAGES_H
#define HAMMURABI_RAFT_MESSAGES_H

#include <hammurabi/raft/types.h>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <variant>
#include <vector>

namespace hammurabi::raft {

struct request_vote {
    term_t term = 0;
    log_index last_log_index = 0;
    term_t last_log_term = 0;
    bool operator==(const request_vote&) const = default;
};

struct request_vote_reply {
    term_t term = 0;
    bool granted = false;
    bool operator==(const request_vote_reply&) const = default;
};

struct append_entries {
    term_t term = 0;
    log_index prev_log_index = 0;
    term_t prev_log_term = 0;
    std::vector<log_entry> entries{};
    log_index leader_commit = 0;
    std::uint64_t round = 0; // the leader's heartbeat round, echoed in the reply (ReadIndex, step 8.1)
    bool operator==(const append_entries&) const = default;
};

struct append_entries_reply {
    term_t term = 0;
    bool success = false;
    log_index match_index = 0;    // on success: last index known to match the leader
    log_index last_log_index = 0; // on failure: helps the leader skip back faster
    std::uint64_t round = 0;      // the round of the append_entries this answers, success or not
    bool operator==(const append_entries_reply&) const = default;
};

// A piece of the leader's snapshot, for a follower that needs entries the leader has compacted (step 10.3). The
// follower collects the pieces in order and installs the snapshot after the last one.
struct install_snapshot {
    term_t term = 0;
    log_index last_index = 0;      // the snapshot's
    term_t last_term = 0;          // the term of the entry at last_index
    std::uint64_t offset = 0;      // where data starts within the snapshot
    std::vector<std::byte> data{}; // at most max_append_bytes, so the message fits in one datagram
    bool done = false;             // the last piece
    std::uint32_t crc = 0;         // CRC-32 of the whole snapshot: tells snapshots apart and checks the reassembly
    std::uint64_t round = 0;       // the leader's heartbeat round, echoed in the reply (ReadIndex, step 8.1)
    bool operator==(const install_snapshot&) const = default;
};

struct install_snapshot_reply {
    term_t term = 0;
    log_index last_index = 0; // the snapshot this answers
    std::uint64_t offset = 0; // how many of its bytes the follower has collected: the next piece starts there
    bool done = false;        // installed, or not needed because the follower has the snapshot's last entry
    std::uint64_t round = 0;  // the round of the install_snapshot this answers
    bool operator==(const install_snapshot_reply&) const = default;
};

using message = std::variant<request_vote, request_vote_reply, append_entries, append_entries_reply, install_snapshot,
                             install_snapshot_reply>;

struct envelope {
    node_id from = 0;
    node_id to = 0;
    message msg{};
    bool operator==(const envelope&) const = default;
};

static_assert(std::equality_comparable<envelope>);

} // namespace hammurabi::raft

#endif // HAMMURABI_RAFT_MESSAGES_H
