#include "raft_string_makers.h" // IWYU pragma: keep
#include "raft_test_helpers.h"

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/wire/crc32.h>

#include <algorithm>
#include <cstddef>
#include <set>
#include <utility>
#include <variant>
#include <vector>

// Step 11.1: the members come from storage and the log, and only voters count (section 5.14).

namespace {

using namespace hammurabi::raft;
using namespace hammurabi::raft::testing;

// c with one more member, a learner: how a leader adds a new server (section 5.14, rule 4).
configuration with_learner(configuration c, node_id id) {
    auto learner = voters({id}).members.front();
    learner.voter = false;
    c.members.push_back(std::move(learner));
    std::ranges::sort(c.members, {}, &member::id);
    return c;
}

log_entry config_entry(term_t term, const configuration& c) {
    return log_entry{.term = term, .kind = entry_kind::configuration, .data = encode(c)};
}

// The nodes an output sends messages to.
std::set<node_id> recipients(const output& out) {
    std::set<node_id> to;
    for (const auto& env : out.messages) {
        to.insert(env.to);
    }
    return to;
}

// Ticks far longer than any election timeout.
void wait_long(node& n) {
    for (int i = 0; i < 10 * max_timeout; ++i) {
        n.tick();
    }
}

} // namespace

TEST_CASE("bootstrap writes the first configuration once, as a snapshot at index 0", "[membership]") {
    memory_storage store;
    {
        node n{make_config(1, {1, 2, 3}), &store};
        CHECK(n.current_configuration() == voters({1, 2, 3}));
        CHECK(n.configuration_index() == 0);
        CHECK(n.snapshot_index() == 0);
        CHECK_FALSE(n.take_output().restore.has_value()); // index 0: the state machine starts empty
    }
    CHECK(store.load().snap == bootstrapped({1, 2, 3}));
    CHECK(store.load().log.empty());

    SECTION("a restart with another bootstrap keeps the stored configuration") {
        const node n{make_config(1, {1, 2, 3, 4, 5}), &store};
        CHECK(n.current_configuration() == voters({1, 2, 3}));
        CHECK(store.load().snap == bootstrapped({1, 2, 3}));
    }
    SECTION("so does a restart without one") {
        const node n{config{.self = 1}, &store};
        CHECK(n.current_configuration() == voters({1, 2, 3}));
    }
}

TEST_CASE("bootstrap counts only on an empty storage", "[membership]") {
    // A node with a term or entries is no new cluster: its configuration is the stored one, even if that is none.
    // Such a node joined a cluster and has not yet received the entry that added it.
    const std::vector<persistent_state> used{
        persistent_state{.hard = {.term = 3, .voted_for = 2}},
        persistent_state{.hard = {.term = 1}, .log = {entry(1)}},
    };
    for (std::size_t k = 0; k < used.size(); ++k) {
        CAPTURE(k);
        memory_storage store{used[k]};
        node n{make_config(1, {1}), &store};
        CHECK(n.current_configuration().members.empty());
        wait_long(n);
        CHECK(n.current_role() == role::follower); // a one-node cluster would have elected itself at once
        CHECK(store.load().snap == snapshot{});
    }
}

TEST_CASE("a node without bootstrap has no members, and waits for a leader", "[membership]") {
    memory_storage store;
    node n{config{.self = 4}, &store};
    CHECK(n.current_configuration().members.empty());
    wait_long(n);
    CHECK(n.current_role() == role::follower);
    CHECK(n.current_term() == 0);
    CHECK(n.take_output().messages.empty());
    CHECK(store.load().snap == snapshot{}); // nothing written: a forgotten --bootstrap can still be given

    // It takes entries from a leader it does not know (rule 7). The configuration entry makes it a member.
    const auto with_4 = with_learner(voters({1, 2, 3}), 4);
    n.receive(envelope{
        .from = 1, .to = 4, .msg = append_entries{.term = 1, .entries = {noop_entry(1), config_entry(1, with_4)}}});
    CHECK(n.current_configuration() == with_4);
    CHECK(n.configuration_index() == 2);
    const auto out = n.take_output();
    REQUIRE(out.messages.size() == 1);
    CHECK(std::get<append_entries_reply>(out.messages[0].msg).success);
}

TEST_CASE("a configuration entry takes effect when appended, and the one before when it is truncated away",
          "[membership]") {
    memory_storage store;
    node n{make_config(2, {1, 2, 3, 4, 5}), &store};
    const auto with_6 = with_learner(voters({1, 2, 3, 4, 5}), 6);

    // Leader 1 of term 1 sends its no-op and a configuration entry. Neither is committed.
    n.receive(envelope{
        .from = 1, .to = 2, .msg = append_entries{.term = 1, .entries = {noop_entry(1), config_entry(1, with_6)}}});
    CHECK(n.commit_index() == 0);
    CHECK(n.current_configuration() == with_6); // rule 1: appended is enough
    CHECK(n.configuration_index() == 2);

    // Only 1 and 2 have entry 2, a minority. Leader 3 of term 2, elected by 3, 4 and 5, never had it: its own
    // entry 2 replaces ours, and the bootstrap applies again.
    n.receive(envelope{
        .from = 3,
        .to = 2,
        .msg = append_entries{.term = 2, .prev_log_index = 1, .prev_log_term = 1, .entries = {noop_entry(2)}}});
    CHECK(n.last_log_index() == 2);
    CHECK(n.current_configuration() == voters({1, 2, 3, 4, 5}));
    CHECK(n.configuration_index() == 0);
}

TEST_CASE("of several configuration entries the latest counts, and truncation goes back to the one before",
          "[membership]") {
    memory_storage store;
    node n{make_config(2, {1, 2, 3, 4, 5}), &store};
    const auto with_6 = with_learner(voters({1, 2, 3, 4, 5}), 6);
    const auto with_7 = with_learner(with_6, 7);

    // Entry 2 is committed, so leader 1 may propose the next change; entry 3 reaches only 1 and 2.
    n.receive(envelope{.from = 1,
                       .to = 2,
                       .msg = append_entries{.term = 1,
                                             .entries = {noop_entry(1), config_entry(1, with_6), config_entry(1, with_7)},
                                             .leader_commit = 2}});
    CHECK(n.commit_index() == 2);
    CHECK(n.current_configuration() == with_7);
    CHECK(n.configuration_index() == 3);

    // Leader 3 of term 2 has entry 2 but not entry 3.
    n.receive(envelope{
        .from = 3,
        .to = 2,
        .msg = append_entries{.term = 2, .prev_log_index = 2, .prev_log_term = 1, .entries = {noop_entry(2)}}});
    CHECK(n.current_configuration() == with_6);
    CHECK(n.configuration_index() == 2);

    SECTION("a restart finds the same configuration in the log") {
        const node restarted{make_config(2, {1, 2, 3, 4, 5}), &store};
        CHECK(restarted.current_configuration() == with_6);
        CHECK(restarted.configuration_index() == 2);
    }
}

TEST_CASE("a learner is sent entries, but counts for neither votes, commits nor reads", "[membership]") {
    memory_storage store;
    node n{config{.self = 1, .bootstrap = with_learner(voters({1, 2, 3}), 4)}, &store};

    // Only voters are asked for their vote.
    REQUIRE(ticks_until_election(n) != -1);
    CHECK(recipients(n.take_output()) == std::set<node_id>{2, 3});

    // The learner's vote and the vote of a node outside the configuration do not count.
    const auto vote_from = [&n](node_id from) {
        n.receive(envelope{.from = from, .to = 1, .msg = request_vote_reply{.term = 1, .granted = true}});
    };
    vote_from(4);
    vote_from(5);
    CHECK(n.current_role() == role::candidate);
    vote_from(2);
    REQUIRE(n.current_role() == role::leader);

    // The no-op goes to every member, the learner too.
    CHECK(recipients(n.take_output()) == std::set<node_id>{2, 3, 4});

    // With the learner's copy the no-op is on two of four members, but on only one of three voters.
    const auto ack_from = [&n](node_id from, std::uint64_t round) {
        n.receive(envelope{.from = from,
                           .to = 1,
                           .msg = append_entries_reply{
                               .term = 1, .success = true, .match_index = 1, .last_log_index = 1, .round = round}});
        return n.take_output();
    };
    (void)ack_from(4, 0);
    CHECK(n.commit_index() == 0);
    (void)ack_from(2, 0);
    CHECK(n.commit_index() == 1);

    // The same for the confirmation of a read.
    REQUIRE(n.request_read(7).has_value()); // round 1
    (void)n.take_output();
    CHECK(ack_from(4, 1).reads_ready.empty());
    CHECK(ack_from(3, 1).reads_ready == std::vector<read_id>{7});
}

TEST_CASE("only a voter starts an election", "[membership]") {
    const auto members = with_learner(voters({1, 2, 3}), 4);
    const auto self = GENERATE(node_id{4}, node_id{5}); // a learner, and a node outside its configuration
    CAPTURE(self);
    memory_storage store;
    node n{config{.self = self, .bootstrap = members}, &store};
    wait_long(n);
    CHECK(n.current_role() == role::follower);
    CHECK(n.current_term() == 0);
    CHECK(n.take_output().messages.empty());
}

TEST_CASE("a snapshot carries the configuration as of its last index", "[membership][snapshot]") {
    memory_storage store;
    node n{make_config(2, {1, 2, 3}), &store};
    const auto with_4 = with_learner(voters({1, 2, 3}), 4);
    // Leader 1 sends four entries and commits them; the third is a configuration entry.
    n.receive(envelope{.from = 1,
                       .to = 2,
                       .msg = append_entries{.term = 1,
                                             .entries = {noop_entry(1), entry(1), config_entry(1, with_4), entry(1)},
                                             .leader_commit = 4}});
    REQUIRE(n.take_output().committed.size() == 4);

    SECTION("before the configuration entry") {
        n.compact(2, {});
        CHECK(store.load().snap.config == voters({1, 2, 3}));
        CHECK(n.current_configuration() == with_4); // its entry is still in the log
        CHECK(n.configuration_index() == 3);
    }
    SECTION("at it or after it") {
        const auto up_to = GENERATE(log_index{3}, log_index{4});
        CAPTURE(up_to);
        n.compact(up_to, {});
        CHECK(store.load().snap.config == with_4);
        CHECK(n.current_configuration() == with_4);
        CHECK(n.configuration_index() == up_to); // from the snapshot now, as after a restart

        const node restarted{make_config(2, {1, 2, 3}), &store};
        CHECK(restarted.current_configuration() == with_4);
        CHECK(restarted.configuration_index() == up_to);
    }
}

TEST_CASE("a follower takes the configuration from the leader's snapshot", "[membership][snapshot]") {
    memory_storage store;
    node n{make_config(3, {1, 2, 3}), &store};
    const auto send = [&n](const std::vector<std::byte>& payload) {
        n.receive(envelope{.from = 1,
                           .to = 3,
                           .msg = install_snapshot{.term = 1,
                                                   .last_index = 10,
                                                   .last_term = 1,
                                                   .data = payload,
                                                   .done = true,
                                                   .crc = hammurabi::wire::crc32(payload)}});
        return n.take_output();
    };

    SECTION("the configuration comes before the state") {
        const snapshot snap{
            .last_index = 10, .last_term = 1, .config = with_learner(voters({1, 2, 3}), 4), .data = {std::byte{1}}};
        auto payload = encode(snap.config);
        payload.insert(payload.end(), snap.data.begin(), snap.data.end());
        const auto out = send(payload);
        CHECK(out.restore == snap);
        CHECK(n.current_configuration() == snap.config);
        CHECK(n.configuration_index() == 10);
    }
    SECTION("a payload whose configuration cannot be read is refused like a damaged one") {
        const std::vector<std::byte> payload(8, std::byte{0xff}); // a member count of four billion
        const auto out = send(payload);
        CHECK_FALSE(out.restore.has_value());
        REQUIRE(out.messages.size() == 1);
        const auto reply = std::get<install_snapshot_reply>(out.messages[0].msg);
        CHECK(reply.offset == 0);
        CHECK_FALSE(reply.done);
        CHECK(n.snapshot_index() == 0);
        CHECK(n.current_configuration() == voters({1, 2, 3}));
    }
}
