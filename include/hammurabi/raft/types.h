#ifndef HAMMURABI_RAFT_TYPES_H
#define HAMMURABI_RAFT_TYPES_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hammurabi::raft {

using node_id = std::uint32_t;
using term_t = std::uint64_t;
using log_index = std::uint64_t; // first entry has index 1; index 0 means "before the first entry"

// One server of the cluster (section 5.14). The addresses are for the host and for leader hints; the core never
// parses them.
struct member {
    node_id id = 0;
    std::string raft_address;   // "HOST:PORT", UDP between the servers
    std::string client_address; // "HOST:PORT", TCP for clients
    bool voter = true;          // false: a learner, which gets the log but neither votes nor counts
    bool operator==(const member&) const = default;
};

// Who belongs to the cluster. Only voters count: for elections, commits and read confirmations.
struct configuration {
    std::vector<member> members{}; // ascending ids, each once
    bool operator==(const configuration&) const = default;

    [[nodiscard]] const member* find(node_id id) const {
        const auto it = std::ranges::find(members, id, &member::id);
        return it == members.end() ? nullptr : &*it;
    }
    [[nodiscard]] bool is_voter(node_id id) const {
        const auto* m = find(id);
        return m != nullptr && m->voter;
    }
    [[nodiscard]] std::size_t voter_count() const {
        return static_cast<std::size_t>(std::ranges::count(members, true, &member::voter));
    }
};

// configuration: the data is an encoded configuration, which takes effect as soon as the entry is appended.
enum class entry_kind : std::uint8_t { noop = 1, command = 2, configuration = 3 };

struct log_entry {
    term_t term = 0;
    entry_kind kind = entry_kind::command;
    std::vector<std::byte> data{}; // the encoded kv command or configuration; empty for noop
    bool operator==(const log_entry&) const = default;
};

// The state machine's state after the entry at last_index, as bytes only the state machine understands. It
// replaces all entries up to last_index (section 5.13). The configuration is the one as of last_index: the entry
// that held it may be among the ones replaced (section 5.14).
struct snapshot {
    log_index last_index = 0; // 0: no snapshot yet, or only the initial configuration
    term_t last_term = 0;     // the term of the entry at last_index
    configuration config{};
    std::vector<std::byte> data{};
    bool operator==(const snapshot&) const = default;
};

} // namespace hammurabi::raft

#endif // HAMMURABI_RAFT_TYPES_H
