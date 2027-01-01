#include "raft_string_makers.h" // IWYU pragma: keep
#include "raft_test_helpers.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/wire/crc32.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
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

// Bytes that differ from piece to piece, so a piece in the wrong place would show.
std::vector<std::byte> pattern(std::size_t size) {
    std::vector<std::byte> data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::byte>(i % 251);
    }
    return data;
}

constexpr std::size_t piece_size = config{}.max_append_bytes;

// What InstallSnapshot carries: the configuration, then the state (step 11.1).
std::vector<std::byte> payload_of(const snapshot& s) {
    auto bytes = encode(s.config);
    bytes.insert(bytes.end(), s.data.begin(), s.data.end());
    return bytes;
}

// Piece k of snapshot s, as the leader of the given term sends it.
install_snapshot piece_of(const snapshot& s, std::size_t k, term_t term = 3) {
    const auto payload = payload_of(s);
    const auto offset = k * piece_size;
    const auto end = std::min(offset + piece_size, payload.size());
    return install_snapshot{
        .term = term,
        .last_index = s.last_index,
        .last_term = s.last_term,
        .offset = offset,
        .data = {payload.begin() + static_cast<std::ptrdiff_t>(offset),
                 payload.begin() + static_cast<std::ptrdiff_t>(end)},
        .done = end == payload.size(),
        .crc = hammurabi::wire::crc32(payload),
    };
}

// Delivers m from node `from` to n and returns n's output.
output deliver(node& n, const install_snapshot& m, node_id from = 1) {
    n.receive(envelope{.from = from, .to = n.id(), .msg = m});
    return n.take_output();
}

// The single install_snapshot_reply in an output.
install_snapshot_reply only_snapshot_reply(const output& out) {
    REQUIRE(out.messages.size() == 1);
    REQUIRE(std::holds_alternative<install_snapshot_reply>(out.messages[0].msg));
    return std::get<install_snapshot_reply>(out.messages[0].msg);
}

// Records the calls that change the log, to check their order.
class recording_storage final : public storage {
public:
    explicit recording_storage(persistent_state initial) : inner_{std::move(initial)} {}

    [[nodiscard]] persistent_state load() override { return inner_.load(); }
    void save_hard_state(const hard_state& state) override { inner_.save_hard_state(state); }
    void append(std::span<const log_entry> entries) override {
        calls_.push_back(std::format("append {}", entries.size()));
        inner_.append(entries);
    }
    void truncate(log_index first_removed) override {
        calls_.push_back(std::format("truncate {}", first_removed));
        inner_.truncate(first_removed);
    }
    void save_snapshot(const snapshot& s) override {
        calls_.push_back(std::format("save_snapshot {}", s.last_index));
        inner_.save_snapshot(s);
    }

    [[nodiscard]] const std::vector<std::string>& calls() const { return calls_; }

private:
    memory_storage inner_;
    std::vector<std::string> calls_;
};

// Node 1 of {1, 2, 3}, restarted from a snapshot up to index 10 (term 1) with no entries after it, then elected
// leader of term 2. Its no-op is at index 11, and next_index is 11 for both followers.
node compacted_leader(memory_storage& store) {
    node n{make_config(1, {1, 2, 3}), &store};
    elect(n); // drops the restore, the request_votes and the first heartbeats
    REQUIRE(n.current_term() == 2);
    REQUIRE(n.last_log_index() == 11);
    return n;
}

persistent_state compacted_state(std::vector<std::byte> data) {
    return persistent_state{
        .hard = {.term = 1},
        .snap = {.last_index = 10, .last_term = 1, .config = voters({1, 2, 3}), .data = std::move(data)}};
}

// Follower 2 rejects the first append_entries: its log is empty, so it needs entry 1, which only the snapshot still
// holds. Returns what the leader sends in response.
std::vector<envelope> follower_2_is_empty(node& leader) {
    return receive_reply(leader, append_entries_reply{.term = 2, .success = false, .last_log_index = 0});
}

// Delivers an install_snapshot_reply from node 2 to the leader and returns what the leader sends in response.
std::vector<envelope> snapshot_reply(node& leader, std::uint64_t offset, bool done, log_index last_index = 10) {
    leader.receive(
        envelope{.from = 2,
                 .to = 1,
                 .msg = install_snapshot_reply{.term = 2, .last_index = last_index, .offset = offset, .done = done}});
    return leader.take_output().messages;
}

void send_heartbeat(node& leader) {
    for (int i = 0; i < config{}.heartbeat_interval_ticks; ++i) {
        leader.tick();
    }
}

// Three nodes, and node 3 is far behind: its link to the others is first cut, then lossy. The lossy link drops 3 in
// 10 messages, duplicates 1 in 10 and delays each by 1 to 3 ticks, which also reorders them. Messages between nodes 1
// and 2 arrive at once. Node 3's election timeout is huge: the test is about the transfer, not about elections.
class lagging_cluster {
public:
    explicit lagging_cluster(std::uint64_t seed) : rng_{seed} {
        for (node_id id = 1; id <= 3; ++id) {
            auto cfg = make_config(id, {1, 2, 3}, (seed * 3) + id);
            if (id == 3) {
                cfg.election_timeout_ticks = 1'000'000;
            }
            nodes_.emplace_back(std::move(cfg), &stores_.at(id - 1));
        }
    }
    lagging_cluster(const lagging_cluster&) = delete; // the nodes point into stores_
    lagging_cluster(lagging_cluster&&) = delete;
    lagging_cluster& operator=(const lagging_cluster&) = delete;
    lagging_cluster& operator=(lagging_cluster&&) = delete;
    ~lagging_cluster() = default;

    node& at(node_id id) { return nodes_.at(id - 1); }

    // Ticks every node once, then delivers until only delayed messages are left.
    void step() {
        ++now_;
        for (auto& n : nodes_) {
            n.tick();
        }
        std::vector<envelope> in_flight;
        std::erase_if(delayed_, [&](const auto& d) {
            if (d.first > now_) {
                return false;
            }
            in_flight.push_back(d.second);
            return true;
        });
        while (true) {
            for (auto& n : nodes_) {
                auto out = n.take_output();
                if (n.id() == 3) {
                    record(out);
                }
                for (auto& env : out.messages) {
                    route(std::move(env), in_flight);
                }
            }
            if (in_flight.empty()) {
                return;
            }
            for (const auto& env : std::exchange(in_flight, {})) {
                nodes_.at(env.to - 1).receive(env);
            }
        }
    }

    // Steps until node 1 or 2 is leader. Node 3 never times out, so it is never one.
    node& elect_leader(int limit = 300) {
        for (int i = 0; i < limit; ++i) {
            step();
            for (auto& n : nodes_) {
                if (n.current_role() == role::leader) {
                    return n;
                }
            }
        }
        FAIL("no leader within " << limit << " ticks");
        return nodes_.front(); // unreachable: FAIL throws
    }

    bool node_3_connected = false;
    std::optional<snapshot> restored{}; // the last snapshot node 3 handed out
    committed_entries applied{};        // the entries node 3 handed out after it

private:
    void record(const output& out) {
        if (out.restore) {
            restored = out.restore;
            applied.clear(); // the state machine starts over from the snapshot
        }
        applied.insert(applied.end(), out.committed.begin(), out.committed.end());
    }

    void route(envelope env, std::vector<envelope>& in_flight) {
        if (env.from != 3 && env.to != 3) {
            in_flight.push_back(std::move(env));
            return;
        }
        if (!node_3_connected) {
            return;
        }
        const auto roll = rng_() % 10;
        if (roll < 3) {
            return; // lost
        }
        const int copies = roll == 3 ? 2 : 1;
        for (int i = 0; i < copies; ++i) {
            delayed_.emplace_back(now_ + 1 + static_cast<int>(rng_() % 3), env);
        }
    }

    std::array<memory_storage, 3> stores_{};
    std::vector<node> nodes_;
    std::mt19937_64 rng_;
    int now_ = 0;
    std::vector<std::pair<int, envelope>> delayed_;
};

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
    CHECK(loaded.snap == snapshot{.last_index = 3, .last_term = 1, .config = voters({1}), .data = state(10)});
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
            persistent_state{.hard = {.term = 2},
                             .snap = {.last_index = 5, .last_term = 2, .config = voters({1, 2, 3}), .data = state(1)}}};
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
    memory_storage store{
        persistent_state{.hard = {.term = 3},
                         .snap = {.last_index = 5, .last_term = 2, .config = voters({1, 2, 3}), .data = state(1)},
                         .log = log_of({2, 2})}};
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
    const snapshot snap{.last_index = 5, .last_term = 2, .config = voters({1, 2, 3}), .data = state(7)};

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
        auto alone = snap;
        alone.config = voters({1});
        memory_storage store{persistent_state{.hard = {.term = 2}, .snap = alone, .log = log_of({2, 2})}};
        node n{make_config(1, {1}), &store};
        REQUIRE(ticks_until_election(n) != -1); // commits its no-op at 8, and with it 6 and 7

        const auto out = n.take_output();
        CHECK(out.restore == alone);
        REQUIRE(out.committed.size() == 3);
        CHECK(out.committed[0].first == 6);
        CHECK(out.committed[2].first == 8);
    }

    SECTION("without a snapshot there is nothing to restore") {
        memory_storage store{
            persistent_state{.hard = {.term = 2}, .snap = bootstrapped({1, 2, 3}), .log = log_of({1, 2})}};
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

TEST_CASE("a follower collects a snapshot piece by piece and installs it after the last one", "[snapshot][install]") {
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3}), .log = log_of({1, 1})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 10, .last_term = 3, .data = pattern(3000)}; // three pieces

    auto out = deliver(n, piece_of(snap, 0));
    CHECK(only_snapshot_reply(out) == install_snapshot_reply{.term = 3, .last_index = 10, .offset = 1300});
    out = deliver(n, piece_of(snap, 1));
    CHECK(only_snapshot_reply(out).offset == 2600);
    CHECK(n.snapshot_index() == 0); // nothing changes before the last piece
    CHECK(n.last_log_index() == 2);
    CHECK(store.load().snap.last_index == 0);

    out = deliver(n, piece_of(snap, 2));
    CHECK(only_snapshot_reply(out) == install_snapshot_reply{.term = 3, .last_index = 10, .done = true});
    CHECK(out.restore == snap);
    CHECK(out.committed.empty());
    CHECK(n.snapshot_index() == 10);
    CHECK(n.last_log_index() == 10);
    CHECK(n.commit_index() == 10);
    CHECK(n.log().empty());
    CHECK(store.load().snap == snap);
    CHECK(store.load().log.empty());

    // The leader goes on with the entries after the snapshot.
    n.receive(envelope{
        .from = 1,
        .to = 2,
        .msg = append_entries{
            .term = 3, .prev_log_index = 10, .prev_log_term = 3, .entries = log_of({3}), .leader_commit = 11}});
    out = n.take_output();
    REQUIRE(out.messages.size() == 1);
    CHECK(std::get<append_entries_reply>(out.messages[0].msg).match_index == 11);
    REQUIRE(out.committed.size() == 1);
    CHECK(out.committed[0].first == 11);
}

TEST_CASE("a piece that does not continue the collected bytes is answered with where to go on", "[snapshot][install]") {
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 10, .last_term = 3, .data = pattern(3000)};

    SECTION("a later piece first: the first one was lost or overtaken") {
        const auto reply = only_snapshot_reply(deliver(n, piece_of(snap, 1)));
        CHECK(reply.offset == 0);
        CHECK_FALSE(reply.done);
        CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 0))).offset == 1300);
    }

    SECTION("a piece twice: duplicated, or sent again by the heartbeat") {
        (void)deliver(n, piece_of(snap, 0));
        CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 0))).offset == 1300);
        CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 1))).offset == 2600); // the duplicate added nothing
    }

    SECTION("the last piece alone installs nothing") {
        const auto out = deliver(n, piece_of(snap, 2));
        CHECK(only_snapshot_reply(out).offset == 0);
        CHECK_FALSE(out.restore.has_value());
        CHECK(n.snapshot_index() == 0);
    }
}

TEST_CASE("the first piece of another snapshot starts the collection over", "[snapshot][install]") {
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot older{.last_index = 10, .last_term = 3, .data = pattern(3000)};
    const snapshot newer{.last_index = 12, .last_term = 3, .data = state(2000)}; // two pieces

    (void)deliver(n, piece_of(older, 0));
    CHECK(only_snapshot_reply(deliver(n, piece_of(newer, 0))).offset == 1300);
    CHECK(only_snapshot_reply(deliver(n, piece_of(older, 1))).offset == 0); // the older one is gone
    const auto out = deliver(n, piece_of(newer, 1));
    CHECK(only_snapshot_reply(out).done);
    CHECK(out.restore == newer);
}

TEST_CASE("pieces that do not add up to the announced CRC are dropped", "[snapshot][install]") {
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 10, .last_term = 3, .data = pattern(3000)};
    auto damaged = piece_of(snap, 1);
    damaged.data[7] ^= std::byte{0xff};

    (void)deliver(n, piece_of(snap, 0));
    (void)deliver(n, damaged);
    const auto out = deliver(n, piece_of(snap, 2));
    const auto reply = only_snapshot_reply(out);
    CHECK(reply.offset == 0); // start over
    CHECK_FALSE(reply.done);
    CHECK_FALSE(out.restore.has_value());
    CHECK(n.snapshot_index() == 0);
    CHECK(store.load().snap.last_index == 0);
    CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 1))).offset == 0); // nothing was kept
}

TEST_CASE("a follower that has the snapshot's last entry needs no snapshot", "[snapshot][install]") {
    SECTION("the entry is in its log") {
        memory_storage store{
            persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3}), .log = log_of({1, 1, 2, 2})}};
        node n{make_config(2, {1, 2, 3}), &store};
        const snapshot snap{.last_index = 3, .last_term = 2, .data = pattern(3000)};

        const auto out = deliver(n, piece_of(snap, 0));
        CHECK(only_snapshot_reply(out) == install_snapshot_reply{.term = 3, .last_index = 3, .done = true});
        CHECK_FALSE(out.restore.has_value());
        CHECK(n.snapshot_index() == 0);
        CHECK(n.last_log_index() == 4); // entry 4 stays: append_entries will tell whether it is the leader's
    }

    SECTION("the entry is inside its own snapshot") {
        memory_storage store{
            persistent_state{.hard = {.term = 3},
                             .snap = {.last_index = 5, .last_term = 2, .config = voters({1, 2, 3}), .data = state(1)}}};
        node n{make_config(2, {1, 2, 3}), &store};
        (void)n.take_output(); // the restore
        const snapshot snap{.last_index = 4, .last_term = 2, .data = pattern(3000)};

        CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 0))).done);
        CHECK(n.snapshot_index() == 5);
    }
}

TEST_CASE("installing a snapshot drops a conflicting suffix first, then replaces the whole log",
          "[snapshot][install]") {
    // Follower 2: entries 1 and 2 of term 1, then 3 to 5 of term 2 from a leader that never committed them. The
    // leader of term 3 has compacted up to its own entry 4, of term 3.
    recording_storage store{
        persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3}), .log = log_of({1, 1, 2, 2, 2})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 4, .last_term = 3, .data = pattern(1000)}; // one piece

    const auto out = deliver(n, piece_of(snap, 0));
    CHECK(only_snapshot_reply(out).done);
    CHECK(out.restore == snap);
    // Entry 5 follows another history. It goes before the snapshot is saved: a crash in between leaves a shorter
    // log, never the snapshot followed by entry 5.
    CHECK(store.calls() == std::vector<std::string>{"truncate 5", "save_snapshot 4"});
    CHECK(store.load().snap == snap);
    CHECK(store.load().log.empty());
    CHECK(n.last_log_index() == 4);
    CHECK(n.log().empty());
}

TEST_CASE("the collected pieces survive a change of leader", "[snapshot][install]") {
    // A snapshot at the same index holds the same bytes on every server (canonical encoding, section 5.13), so the
    // next leader can go on where the last one stopped.
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 10, .last_term = 3, .data = pattern(3000)};

    (void)deliver(n, piece_of(snap, 0, 3), 1);
    const auto reply = only_snapshot_reply(deliver(n, piece_of(snap, 1, 4), 3)); // node 3, leader of term 4
    CHECK(reply.term == 4);
    CHECK(reply.offset == 2600);
    const auto out = deliver(n, piece_of(snap, 2, 4), 3);
    CHECK(only_snapshot_reply(out).done);
    CHECK(out.restore == snap);
}

TEST_CASE("an install_snapshot from an older term is answered with the current term and dropped",
          "[snapshot][install]") {
    memory_storage store{persistent_state{.hard = {.term = 3}, .snap = bootstrapped({1, 2, 3})}};
    node n{make_config(2, {1, 2, 3}), &store};
    const snapshot snap{.last_index = 10, .last_term = 2, .data = pattern(3000)};

    const auto reply = only_snapshot_reply(deliver(n, piece_of(snap, 0, 2)));
    CHECK(reply.term == 3);
    CHECK_FALSE(reply.done);
    CHECK(only_snapshot_reply(deliver(n, piece_of(snap, 1, 3))).offset == 0); // the old piece was not kept
}

TEST_CASE("a leader sends its snapshot in pieces, one at a time, then the entries after it", "[snapshot][install]") {
    const auto state = compacted_state(pattern(3000));
    memory_storage store{state};
    auto n = compacted_leader(store);
    const auto payload = payload_of(state.snap); // the configuration, then the state: three pieces
    REQUIRE(payload.size() > 2600);

    auto sent = follower_2_is_empty(n);
    REQUIRE(sent.size() == 1);
    auto piece = std::get<install_snapshot>(sent[0].msg);
    CHECK(piece.term == 2);
    CHECK(piece.last_index == 10);
    CHECK(piece.last_term == 1);
    CHECK(piece.offset == 0);
    CHECK(piece.data == std::vector(payload.begin(), payload.begin() + 1300));
    CHECK_FALSE(piece.done);
    CHECK(piece.crc == hammurabi::wire::crc32(payload));

    sent = snapshot_reply(n, 1300, false);
    REQUIRE(sent.size() == 1);
    piece = std::get<install_snapshot>(sent[0].msg);
    CHECK(piece.offset == 1300);
    CHECK(piece.data == std::vector(payload.begin() + 1300, payload.begin() + 2600));

    CHECK(snapshot_reply(n, 1300, false).empty()); // a duplicate reply sends nothing: one piece in flight

    sent = snapshot_reply(n, 2600, false);
    REQUIRE(sent.size() == 1);
    piece = std::get<install_snapshot>(sent[0].msg);
    CHECK(piece.data == std::vector(payload.begin() + 2600, payload.end()));
    CHECK(piece.done);

    // Installed: follower 2 matches up to 10, and the entries after the snapshot follow at once.
    sent = snapshot_reply(n, 0, true);
    REQUIRE(sent.size() == 1);
    const auto append = std::get<append_entries>(sent[0].msg);
    CHECK(append.prev_log_index == 10);
    CHECK(append.prev_log_term == 1);
    CHECK(append.entries == std::vector{noop_entry(2)});
    CHECK(snapshot_reply(n, 0, true).empty()); // a duplicate changes nothing

    // With follower 2 at 11, the no-op is on a majority.
    (void)receive_reply(n, append_entries_reply{.term = 2, .success = true, .match_index = 11, .last_log_index = 11});
    CHECK(n.commit_index() == 11);
}

TEST_CASE("the heartbeat sends again the piece a follower has not confirmed", "[snapshot][install]") {
    memory_storage store{compacted_state(pattern(3000))};
    auto n = compacted_leader(store);
    const auto first = follower_2_is_empty(n);
    REQUIRE(first.size() == 1);

    send_heartbeat(n);
    const auto sent = n.take_output().messages;
    REQUIRE(sent.size() == 2);
    for (const auto& env : sent) {
        CAPTURE(env);
        if (env.to == 2) {
            CHECK(env.msg == first[0].msg); // the same piece again
        } else {
            CHECK(std::holds_alternative<append_entries>(env.msg)); // follower 3 is not behind
        }
    }
}

TEST_CASE("a new snapshot in the middle of a transfer starts it over", "[snapshot][install]") {
    memory_storage store{compacted_state(pattern(3000))};
    auto n = compacted_leader(store);
    (void)follower_2_is_empty(n);
    (void)snapshot_reply(n, 1300, false); // piece 2 of 3 on its way

    // Follower 3 confirms the no-op. It is committed and handed out, and the leader compacts up to it.
    n.receive(
        envelope{.from = 3,
                 .to = 1,
                 .msg = append_entries_reply{.term = 2, .success = true, .match_index = 11, .last_log_index = 11}});
    REQUIRE(n.take_output().committed.size() == 1);
    const auto newer = state(500);
    n.compact(11, newer);

    CHECK(snapshot_reply(n, 2600, false).empty()); // about the old snapshot: ignored
    send_heartbeat(n);
    const auto sent = n.take_output().messages;
    const auto to_2 = std::ranges::find(sent, node_id{2}, &envelope::to);
    REQUIRE(to_2 != sent.end());
    const auto& piece = std::get<install_snapshot>(to_2->msg);
    CHECK(piece.last_index == 11);
    CHECK(piece.last_term == 2);
    CHECK(piece.offset == 0);
    CHECK(piece.data ==
          payload_of(snapshot{.last_index = 11, .last_term = 2, .config = voters({1, 2, 3}), .data = newer}));
    CHECK(piece.done);
}

TEST_CASE("a reply to a snapshot piece confirms the leader for reads like any other answer", "[snapshot][install]") {
    memory_storage store{compacted_state(pattern(3000))};
    auto n = compacted_leader(store);
    (void)follower_2_is_empty(n);
    n.receive(
        envelope{.from = 3,
                 .to = 1,
                 .msg = append_entries_reply{.term = 2, .success = true, .match_index = 11, .last_log_index = 11}});
    (void)n.take_output(); // the no-op is committed: reads may start

    REQUIRE(n.request_read(7).has_value()); // round 1 goes out: a piece to node 2, append_entries to node 3
    CHECK(n.take_output().reads_ready.empty());
    n.receive(envelope{
        .from = 2, .to = 1, .msg = install_snapshot_reply{.term = 2, .last_index = 10, .offset = 1300, .round = 1}});
    CHECK(n.take_output().reads_ready == std::vector<read_id>{7}); // the leader and node 2: a majority
}

TEST_CASE("a follower far behind catches up through the snapshot over a lossy link", "[snapshot][install]") {
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        CAPTURE(seed);
        lagging_cluster c{seed};

        // Nodes 1 and 2 elect a leader, commit 30 commands and compact; node 3 sees none of it.
        auto& leader = c.elect_leader();
        for (int i = 0; i < 30; ++i) {
            REQUIRE(leader.propose(std::vector<std::byte>(100)).has_value());
            c.step();
        }
        REQUIRE(leader.commit_index() == leader.last_log_index());
        const auto compacted = leader.last_log_index();
        const auto data = pattern(5000); // four pieces
        leader.compact(compacted, data);
        for (int i = 0; i < 5; ++i) {
            REQUIRE(leader.propose(std::vector<std::byte>(100)).has_value());
            c.step();
        }

        // Node 3 comes back, over the lossy link.
        c.node_3_connected = true;
        auto& lagging = c.at(3);
        for (int i = 0; i < 2000 && lagging.commit_index() < leader.commit_index(); ++i) {
            c.step();
        }
        REQUIRE(lagging.commit_index() == leader.commit_index());
        CHECK(lagging.snapshot_index() == compacted);
        CHECK(std::ranges::equal(lagging.log(), leader.log()));
        // Every entry up to the snapshot is of the leader's term: there was no leader before it.
        // The snapshot brings the configuration along (step 11.1).
        CHECK(c.restored == snapshot{.last_index = compacted,
                                     .last_term = leader.current_term(),
                                     .config = voters({1, 2, 3}),
                                     .data = data});
        CHECK(lagging.current_configuration() == voters({1, 2, 3}));
        // After the snapshot, node 3 applied exactly the entries that follow it, in order.
        REQUIRE(c.applied.size() == leader.log().size());
        for (std::size_t k = 0; k < c.applied.size(); ++k) {
            CHECK(c.applied[k].first == compacted + 1 + k);
            CHECK(c.applied[k].second == leader.log()[k]);
        }
    }
}
