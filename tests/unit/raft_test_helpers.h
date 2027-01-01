#ifndef HAMMURABI_TESTS_RAFT_TEST_HELPERS_H
#define HAMMURABI_TESTS_RAFT_TEST_HELPERS_H

// Helpers shared by the tests of raft::node: building nodes, electing a leader, delivering messages.

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::raft::testing {

// The election timeout is random in [t, 2t).
inline constexpr int min_timeout = config{}.election_timeout_ticks;
inline constexpr int max_timeout = 2 * min_timeout;

// A configuration in which every node votes. The addresses are made up: the core never parses them.
inline configuration voters(const std::vector<node_id>& ids) { // ids in ascending order
    configuration config;
    for (const auto id : ids) {
        config.members.push_back(member{.id = id,
                                        .raft_address = std::format("node-{}:7000", id),
                                        .client_address = std::format("node-{}:8000", id),
                                        .voter = true});
    }
    return config;
}

// The snapshot at index 0 that bootstrapping leaves in storage (section 5.14). A test that starts a node on a
// prepared storage puts it there: the node's bootstrap only counts on an empty storage.
inline snapshot bootstrapped(const std::vector<node_id>& ids) {
    return snapshot{.config = voters(ids)};
}

inline config make_config(node_id self, const std::vector<node_id>& members, std::uint64_t seed = 0) {
    return config{.self = self, .bootstrap = voters(members), .random_seed = seed};
}

inline int ticks_until_election(node& n, int limit = 100) {
    for (int i = 1; i <= limit; ++i) {
        n.tick();
        if (n.current_role() != role::follower) {
            return i;
        }
    }
    return -1;
}

inline log_entry entry(term_t term) {
    return log_entry{.term = term};
}

inline log_entry noop_entry(term_t term) {
    return log_entry{.term = term, .kind = entry_kind::noop};
}

using committed_entries = std::vector<std::pair<log_index, log_entry>>;
using committed_by_node = std::map<node_id, committed_entries>;

inline std::vector<log_entry> log_of(const std::vector<term_t>& terms) {
    std::vector<log_entry> entries;
    entries.reserve(terms.size());
    for (const auto term : terms) {
        entries.push_back(entry(term));
    }
    return entries;
}

// Delivers messages until none are left. Entries the nodes hand out on the way are
// appended to *committed, or dropped if it is null.
inline void deliver_all(std::vector<node>& nodes, committed_by_node* committed = nullptr) {
    while (true) {
        std::vector<envelope> in_flight;
        for (auto& n : nodes) {
            auto output = n.take_output();
            in_flight.insert(in_flight.end(), output.messages.begin(), output.messages.end());
            if (committed != nullptr) {
                auto& entries = (*committed)[n.id()];
                entries.insert(entries.end(), output.committed.begin(), output.committed.end());
            }
        }
        for (const auto& env : in_flight) {
            assert(env.to >= 1 && env.to <= nodes.size()); // node ids are 1..N in vector order
            nodes[env.to - 1].receive(env);
        }
        if (in_flight.empty()) {
            return;
        }
    }
}

// Ticks long enough for the leader to send exactly one heartbeat, delivering after every tick.
inline void heartbeat_round(std::vector<node>& nodes, committed_by_node* committed = nullptr) {
    for (int i = 0; i < config{}.heartbeat_interval_ticks; ++i) {
        for (auto& n : nodes) {
            n.tick();
        }
        deliver_all(nodes, committed);
    }
}

struct stable_leader {
    int ticks = 0;
    std::size_t leader{}; // index into nodes
    std::vector<std::size_t> followers{};
};

// Ticks every node and delivers all messages until there is one leader and
// everyone else is a follower. Fails the test if that doesn't happen within
// the limit. (Not an optional + REQUIRE at the call site: clang-tidy can't see
// that a failed REQUIRE ends the test, so it flags every access after it.)
inline stable_leader ticks_until_stable_leader(std::vector<node>& nodes, committed_by_node* committed = nullptr,
                                               int limit = 100) {
    for (int i = 1; i <= limit; ++i) {
        for (auto& n : nodes) {
            n.tick();
        }
        deliver_all(nodes, committed);
        bool leader_elected = false;
        std::vector<std::size_t> followers;
        std::size_t leader = 0;
        for (std::size_t j = 0; j < nodes.size(); ++j) {
            if (nodes[j].current_role() == role::leader) {
                leader_elected = true;
                leader = j;
            } else if (nodes[j].current_role() == role::follower) {
                followers.push_back(j);
            }
        }
        if (leader_elected && followers.size() == nodes.size() - 1) {
            return stable_leader{.ticks = i, .leader = leader, .followers = followers};
        }
    }
    FAIL("no stable leader within " << limit << " ticks");
    return {}; // unreachable: FAIL throws, but the compiler can't see that either
}

// Makes node 1 of {1, 2, 3} leader of term 1 and drops its output (request_votes, first heartbeats).
inline void elect(node& n) {
    REQUIRE(ticks_until_election(n) != -1);
    n.receive(envelope{.from = 2, .to = 1, .msg = request_vote_reply{.term = n.current_term(), .granted = true}});
    REQUIRE(n.current_role() == role::leader);
    (void)n.take_output(); // take_output is [[nodiscard]]
}

inline log_entry command(std::size_t size, term_t term = 1) {
    return log_entry{.term = term, .kind = entry_kind::command, .data = std::vector<std::byte>(size)};
}

inline std::vector<log_entry> commands(std::size_t count, std::size_t size, term_t term = 1) {
    // Not braced: std::vector{count, entry} reads like a two-element list.
    std::vector<log_entry> entries(count, command(size, term));
    return entries;
}

// Delivers a reply from node 2 to the leader n and returns what n sends in response.
inline std::vector<envelope> receive_reply(node& n, const append_entries_reply& reply) {
    n.receive(envelope{.from = 2, .to = 1, .msg = reply});
    return n.take_output().messages;
}

} // namespace hammurabi::raft::testing

#endif // HAMMURABI_TESTS_RAFT_TEST_HELPERS_H
