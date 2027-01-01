#include "raft_string_makers.h" // IWYU pragma: keep
#include "raft_test_helpers.h"

#include <catch2/catch_test_macros.hpp>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace {

using namespace hammurabi::raft;
using namespace hammurabi::raft::testing;

// Stands in for a state machine's snapshot: the tests only check that the bytes arrive unchanged.
std::vector<std::byte> state(std::size_t size) {
    return std::vector<std::byte>(size, std::byte{0x5a});
}

std::vector<log_entry> as_vector(std::span<const log_entry> entries) {
    return {entries.begin(), entries.end()};
}

// A one-node cluster: node 1 elects itself at term 1 and commits its no-op at index 1, then the given number of
// commands at 2, 3, ... Everything is handed out.
node leader_of_one(memory_storage& store, std::size_t commands) {
    node n{make_config(1, {1}), &store};
    REQUIRE(ticks_until_election(n) != -1);
    REQUIRE(n.current_role() == role::leader);
    for (std::size_t i = 0; i < commands; ++i) {
        REQUIRE(n.propose(std::vector<std::byte>(3)).has_value());
    }
    const auto out = n.take_output();
    REQUIRE(out.committed.size() == commands + 1);
    return n;
}

// The single append_entries_reply in a node's output.
append_entries_reply only_reply(node& n) {
    const auto out = n.take_output();
    REQUIRE(out.messages.size() == 1);
    REQUIRE(std::holds_alternative<append_entries_reply>(out.messages[0].msg));
    return std::get<append_entries_reply>(out.messages[0].msg);
}

} // namespace

TEST_CASE("memory_storage: a snapshot replaces the entries it covers, later entries stay", "[snapshot][storage]") {
    memory_storage store{persistent_state{.log = log_of({1, 1, 2, 2, 3})}};

    store.save_snapshot(snapshot{.last_index = 3, .last_term = 2, .data = state(4)});
    auto loaded = store.load();
    CHECK(loaded.snap == snapshot{.last_index = 3, .last_term = 2, .data = state(4)});
    CHECK(loaded.log == log_of({2, 3})); // entries 4 and 5

    SECTION("truncate keeps taking absolute indexes") {
        store.truncate(5); // removes entry 5
        CHECK(store.load().log == log_of({2}));
    }

    SECTION("a snapshot past the last entry removes them all") {
        store.save_snapshot(snapshot{.last_index = 9, .last_term = 4, .data = state(1)});
        loaded = store.load();
        CHECK(loaded.snap.last_index == 9);
        CHECK(loaded.log.empty());
        store.append(log_of({4}));
        store.truncate(10); // entry 10 is the first after the snapshot
        CHECK(store.load().log.empty());
    }
}

TEST_CASE("compact replaces the handed-out prefix with a snapshot and persists both", "[snapshot]") {
    memory_storage store;
    auto n = leader_of_one(store, 4); // no-op at 1, commands at 2..5, all handed out
    const auto entries = as_vector(n.log());

    n.compact(3, state(10));

    CHECK(n.snapshot_index() == 3);
    CHECK(n.last_log_index() == 5);
    CHECK(as_vector(n.log()) == std::vector(entries.begin() + 3, entries.end())); // entries 4 and 5
    const auto loaded = store.load();
    CHECK(loaded.snap == snapshot{.last_index = 3, .last_term = 1, .data = state(10)});
    CHECK(loaded.log == std::vector(entries.begin() + 3, entries.end()));

    SECTION("a proposal after compaction gets the next index") {
        const auto index = n.propose(std::vector<std::byte>(3));
        REQUIRE(index.has_value());
        CHECK(*index == 6);
        const auto out = n.take_output();
        REQUIRE(out.committed.size() == 1);
        CHECK(out.committed[0].first == 6);
    }

    SECTION("a second snapshot can cover the whole log") {
        n.compact(5, state(20));
        CHECK(n.snapshot_index() == 5);
        CHECK(n.log().empty());
        CHECK(store.load().snap.last_index == 5);
        CHECK(store.load().log.empty());
    }
}

TEST_CASE("a node whose log is all snapshot still compares logs by the snapshot's last term", "[snapshot]") {
    // Node 1 has snapshot 5/2 and no entries. A candidate's log is at least as up to date if its last term is
    // higher, or the same with an index of at least 5 (section 5.4.1).
    const auto voter = [] {
        return memory_storage{
            persistent_state{.hard = {.term = 2}, .snap = {.last_index = 5, .last_term = 2, .data = state(1)}}};
    };
    const auto ask = [](memory_storage& store, log_index last_index, term_t last_term) {
        node n{make_config(1, {1, 2, 3}), &store};
        n.receive(envelope{.from = 2,
                           .to = 1,
                           .msg = request_vote{.term = 3, .last_log_index = last_index, .last_log_term = last_term}});
        const auto out = n.take_output();
        REQUIRE(out.messages.size() == 1);
        return std::get<request_vote_reply>(out.messages[0].msg).granted;
    };
    auto a = voter();
    CHECK_FALSE(ask(a, 9, 1)); // longer, but an older last term
    auto b = voter();
    CHECK_FALSE(ask(b, 4, 2)); // same last term, shorter
    auto c = voter();
    CHECK(ask(c, 5, 2));
    auto d = voter();
    CHECK(ask(d, 1, 3));
}

TEST_CASE("a follower accepts append_entries whose prev_log_index lies inside its snapshot", "[snapshot]") {
    // Follower 2: snapshot 5/2, then entries 6 and 7 of term 2.
    memory_storage store{persistent_state{
        .hard = {.term = 3}, .snap = {.last_index = 5, .last_term = 2, .data = state(1)}, .log = log_of({2, 2})}};
    node n{make_config(2, {1, 2, 3}), &store};
    (void)n.take_output(); // the restore

    SECTION("entries inside the snapshot are skipped, the ones after it checked as usual") {
        // Entries 4..8 of the leader: 4 and 5 are inside the snapshot, 6 and 7 match, 8 is new.
        n.receive(envelope{.from = 1,
                           .to = 2,
                           .msg = append_entries{.term = 3,
                                                 .prev_log_index = 3,
                                                 .prev_log_term = 1,
                                                 .entries = log_of({1, 2, 2, 2, 3}),
                                                 .leader_commit = 8}});
        const auto reply = only_reply(n);
        CHECK(reply.success);
        CHECK(reply.match_index == 8);
        CHECK(n.last_log_index() == 8);
        CHECK(as_vector(n.log()) == log_of({2, 2, 3}));
        CHECK(n.commit_index() == 8);
    }

    SECTION("a message that ends inside the snapshot confirms the snapshot") {
        n.receive(envelope{
            .from = 1,
            .to = 2,
            .msg = append_entries{
                .term = 3, .prev_log_index = 1, .prev_log_term = 1, .entries = log_of({1, 1}), .leader_commit = 7}});
        const auto reply = only_reply(n);
        CHECK(reply.success);
        CHECK(reply.match_index == 5); // not 3: everything up to 5 is committed, so it is the leader's too
        CHECK(n.last_log_index() == 7);
        CHECK(n.commit_index() == 5); // only verified entries are committed (step 4.3)
    }

    SECTION("the snapshot's last entry is checked like any other") {
        n.receive(
            envelope{.from = 1,
                     .to = 2,
                     .msg = append_entries{.term = 3, .prev_log_index = 5, .prev_log_term = 2, .leader_commit = 5}});
        const auto reply = only_reply(n);
        CHECK(reply.success);
        CHECK(reply.match_index == 5);
    }

    SECTION("a conflict after the snapshot truncates the log, never the snapshot") {
        n.receive(envelope{
            .from = 1,
            .to = 2,
            .msg = append_entries{
                .term = 3, .prev_log_index = 5, .prev_log_term = 2, .entries = log_of({3}), .leader_commit = 5}});
        const auto reply = only_reply(n);
        CHECK(reply.success);
        CHECK(reply.match_index == 6);
        CHECK(as_vector(n.log()) == log_of({3}));
        CHECK(store.load().log == log_of({3}));
        CHECK(store.load().snap.last_index == 5);
    }
}

TEST_CASE("a node restarted from a snapshot hands it out first, then only the entries after it", "[snapshot]") {
    const snapshot snap{.last_index = 5, .last_term = 2, .data = state(7)};

    SECTION("as a follower") {
        memory_storage store{persistent_state{.hard = {.term = 2}, .snap = snap, .log = log_of({2, 2})}};
        node n{make_config(2, {1, 2, 3}), &store};
        CHECK(n.snapshot_index() == 5);
        CHECK(n.commit_index() == 5);
        CHECK(n.last_log_index() == 7);

        auto out = n.take_output();
        CHECK(out.restore == snap);
        CHECK(out.committed.empty());

        n.receive(
            envelope{.from = 1,
                     .to = 2,
                     .msg = append_entries{.term = 2, .prev_log_index = 7, .prev_log_term = 2, .leader_commit = 7}});
        out = n.take_output();
        CHECK_FALSE(out.restore.has_value()); // only once
        REQUIRE(out.committed.size() == 2);
        CHECK(out.committed[0].first == 6);
        CHECK(out.committed[1].first == 7);
    }

    SECTION("as the leader of a one-node cluster: restore and entries in the same output, restore first") {
        memory_storage store{persistent_state{.hard = {.term = 2}, .snap = snap, .log = log_of({2, 2})}};
        node n{make_config(1, {1}), &store};
        REQUIRE(ticks_until_election(n) != -1); // commits its no-op at 8, and with it 6 and 7

        const auto out = n.take_output();
        CHECK(out.restore == snap);
        REQUIRE(out.committed.size() == 3);
        CHECK(out.committed[0].first == 6);
        CHECK(out.committed[2].first == 8);
    }

    SECTION("without a snapshot there is nothing to restore") {
        memory_storage store{persistent_state{.hard = {.term = 2}, .log = log_of({1, 2})}};
        node n{make_config(2, {1, 2, 3}), &store};
        CHECK(n.snapshot_index() == 0);
        CHECK(n.commit_index() == 0);
        CHECK_FALSE(n.take_output().restore.has_value());
    }
}

TEST_CASE("a leader with a compacted log still replicates and commits", "[snapshot]") {
    std::vector<node> nodes;
    std::vector<memory_storage> stores(3);
    for (node_id id = 1; id <= 3; ++id) {
        nodes.emplace_back(make_config(id, {1, 2, 3}, id), &stores[id - 1]);
    }
    committed_by_node committed;
    const auto leader = ticks_until_stable_leader(nodes, &committed).leader;
    auto& l = nodes[leader];
    for (int i = 0; i < 3; ++i) {
        REQUIRE(l.propose(std::vector<std::byte>(3)).has_value());
        deliver_all(nodes, &committed);
    }
    heartbeat_round(nodes, &committed); // the followers learn the commit index
    const auto last = l.last_log_index();
    REQUIRE(committed[l.id()].back().first == last);

    l.compact(last, state(5));
    REQUIRE(l.log().empty());
    for (int i = 0; i < 2; ++i) {
        REQUIRE(l.propose(std::vector<std::byte>(3)).has_value());
        deliver_all(nodes, &committed);
    }
    heartbeat_round(nodes, &committed);

    for (const auto& n : nodes) {
        CAPTURE(n.id());
        CHECK(n.commit_index() == last + 2);
        CHECK(committed[n.id()].back().first == last + 2);
    }
}

TEST_CASE("a leader sends no entries it has compacted", "[snapshot]") {
    // Until step 10.3 a follower that needs compacted entries gets nothing; then it gets the snapshot.
    memory_storage store;
    node n{make_config(1, {1, 2, 3}), &store};
    elect(n); // term 1, no-op at 1
    REQUIRE(n.propose(std::vector<std::byte>(3)).has_value());
    (void)n.take_output();
    n.receive(envelope{
        .from = 2,
        .to = 1,
        .msg = append_entries_reply{.term = 1, .success = true, .match_index = 2, .last_log_index = 2, .round = 0}});
    REQUIRE(n.commit_index() == 2);
    (void)n.take_output();
    n.compact(2, state(1));

    // Node 3 never answered: its next_index is still 1, inside the snapshot. Node 2 is up to date.
    for (int i = 0; i < config{}.heartbeat_interval_ticks; ++i) {
        n.tick();
    }
    const auto out = n.take_output();
    for (const auto& env : out.messages) {
        CHECK(env.to == 2);
    }
    CHECK_FALSE(out.messages.empty());
}
