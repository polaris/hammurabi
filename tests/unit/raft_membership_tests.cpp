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
#include <cstdint>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// Steps 11.1 and 11.2: the members come from storage and the log, only voters count, and a leader changes the
// members one server at a time (section 5.14).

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

// Node 1 of voters {1, 2, 3} (and maybe learners) leads term 1, and its no-op is committed: it may change the
// configuration now (rule 3).
void elect_and_commit_noop(node& n) {
    elect(n);
    n.receive(envelope{.from = 2,
                       .to = 1,
                       .msg = append_entries_reply{.term = 1, .success = true, .match_index = 1, .last_log_index = 1}});
    REQUIRE(n.commit_index() == 1);
    (void)n.take_output();
}

// A follower of leader n confirms that it has the entries up to match.
void ack(node& n, node_id from, log_index match) {
    n.receive(envelope{.from = from,
                       .to = n.id(),
                       .msg = append_entries_reply{
                           .term = n.current_term(), .success = true, .match_index = match, .last_log_index = match}});
    (void)n.take_output();
}

// Why n refused to change its configuration to next. Fails the test if it did not refuse.
change_refused refusal(node& n, const configuration& next) {
    const auto result = n.propose_configuration(next);
    REQUIRE_FALSE(result.has_value());
    const auto* why = std::get_if<change_refused>(&result.error());
    REQUIRE(why != nullptr);
    return *why;
}

// c without the member id.
configuration without(configuration c, node_id id) {
    std::erase_if(c.members, [id](const member& m) { return m.id == id; });
    return c;
}

// Delivers the messages in flight, dropping those that pass() refuses; returns how many got through. What the
// nodes send in response waits for the next round. Node ids are 1..N in vector order.
std::size_t deliver_round(std::vector<node>& nodes, const std::function<bool(const envelope&)>& pass) {
    std::vector<envelope> in_flight;
    for (auto& n : nodes) {
        std::ranges::copy_if(n.take_output().messages, std::back_inserter(in_flight), pass);
    }
    for (const auto& env : in_flight) {
        nodes[env.to - 1].receive(env);
    }
    return in_flight.size();
}

// Delivers rounds until no message gets through.
void deliver_if(std::vector<node>& nodes, const std::function<bool(const envelope&)>& pass) {
    while (deliver_round(nodes, pass) > 0) {
    }
}

// Only messages within the group get through.
std::function<bool(const envelope&)> among(std::set<node_id> group) {
    return
        [group = std::move(group)](const envelope& env) { return group.contains(env.from) && group.contains(env.to); };
}

// Ticks n until it starts an election in a new term.
void ticks_until_new_term(node& n) {
    const auto term = n.current_term();
    for (int i = 0; i < 10 * max_timeout && n.current_term() == term; ++i) {
        n.tick();
    }
    REQUIRE(n.current_term() > term);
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
    n.receive(
        envelope{.from = 1,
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

TEST_CASE("a learner is sent entries, but counts for neither votes nor commits", "[membership]") {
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
    ack(n, 4, 1);
    CHECK(n.commit_index() == 0);
    ack(n, 2, 1);
    CHECK(n.commit_index() == 1);
}

TEST_CASE("a learner's answer confirms no read", "[membership]") {
    memory_storage store;
    node n{config{.self = 1, .bootstrap = with_learner(voters({1, 2, 3}), 4)}, &store};
    elect_and_commit_noop(n);               // the learner has not caught up, so it stays a learner
    REQUIRE(n.request_read(7).has_value()); // round 1
    (void)n.take_output();

    const auto answer = [&n](node_id from, bool success) {
        const log_index match = success ? 1 : 0;
        n.receive(
            envelope{.from = from,
                     .to = 1,
                     .msg = append_entries_reply{
                         .term = 1, .success = success, .match_index = match, .last_log_index = match, .round = 1}});
        return n.take_output();
    };
    CHECK(answer(4, false).reads_ready.empty()); // an answer in this term, but from a learner
    CHECK(answer(3, true).reads_ready == std::vector<read_id>{7});
}

TEST_CASE("a learner, or a node that never was a member, starts no election", "[membership]") {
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

TEST_CASE("a former voter campaigns until its removal is committed, a former learner never", "[membership]") {
    // Rule 8. Node 3 has the entry that removes it, but has not heard that it is committed.
    const auto [before, campaigns] = GENERATE(table<configuration, bool>({
        {voters({1, 2, 3}), true},                // its vote counted before: it may be needed (dissertation Fig. 4.6)
        {with_learner(voters({1, 2}), 3), false}, // its vote never counted
    }));
    CAPTURE(campaigns);
    memory_storage store;
    node n{config{.self = 3, .bootstrap = before}, &store};
    n.receive(
        envelope{.from = 1, .to = 3, .msg = append_entries{.term = 1, .entries = {config_entry(1, voters({1, 2}))}}});
    REQUIRE(n.current_configuration() == voters({1, 2}));
    REQUIRE(n.commit_index() == 0);
    (void)n.take_output();

    wait_long(n);
    if (campaigns) {
        // It asks the voters of its latest configuration. Its own vote no longer counts.
        CHECK(n.current_role() == role::candidate);
        CHECK(recipients(n.take_output()) == std::set<node_id>{1, 2});
    } else {
        CHECK(n.current_role() == role::follower);
        CHECK(n.current_term() == 1);
    }

    // Once it hears that the change is committed, it waits, like any node outside its configuration.
    const auto term = n.current_term();
    n.receive(
        envelope{.from = 1,
                 .to = 3,
                 .msg = append_entries{.term = term, .prev_log_index = 1, .prev_log_term = 1, .leader_commit = 1}});
    REQUIRE(n.commit_index() == 1);
    (void)n.take_output();
    wait_long(n);
    CHECK(n.current_role() == role::follower);
    CHECK(n.current_term() == term);
    CHECK(n.take_output().messages.empty());
}

TEST_CASE("a leader that removed itself and lost its leadership wins again, to commit its removal", "[membership]") {
    // Rule 8, the example of the dissertation's Figure 4.6: leader 1 of voters {1, 2} removes itself, then restarts
    // before the entry has left it.
    std::vector<memory_storage> stores(2);
    std::vector<node> nodes;
    const auto start_all = [&] {
        nodes.clear();
        for (node_id id = 1; id <= 2; ++id) {
            nodes.emplace_back(make_config(id, {1, 2}, std::uint64_t{id} * 13), &stores[id - 1]);
        }
    };
    start_all();
    REQUIRE(ticks_until_election(nodes[0]) != -1);
    deliver_all(nodes);
    REQUIRE(nodes[0].current_role() == role::leader);
    REQUIRE(nodes[0].commit_index() == 1);
    REQUIRE(nodes[0].propose_configuration(voters({2})) == log_index{2});
    start_all();

    // 2 still counts on {1, 2}: it needs 1's vote, which 1 refuses, because 2's log lacks entry 2. So 1 campaigns,
    // wins with 2's vote alone, commits its removal and steps down (rule 5). Then 2 wins alone.
    for (int i = 0; i < 10 * max_timeout && nodes[1].current_role() != role::leader; ++i) {
        for (auto& n : nodes) {
            n.tick();
        }
        deliver_all(nodes);
    }
    CHECK(nodes[1].current_role() == role::leader);
    CHECK(nodes[1].current_configuration() == voters({2}));
    CHECK(nodes[0].current_role() == role::follower);
    CHECK(nodes[0].commit_index() >= 2); // it led again: nobody else tells it about commits now

    // It never campaigns again, and nobody sends it anything: it waits to be shut down.
    const auto term = nodes[0].current_term();
    wait_long(nodes[0]);
    CHECK(nodes[0].current_role() == role::follower);
    CHECK(nodes[0].current_term() == term);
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

TEST_CASE("a leader refuses a configuration change, and says why", "[membership]") {
    memory_storage store;
    node n{make_config(1, {1, 2, 3}), &store};

    SECTION("not the leader, with a hint") {
        n.receive(envelope{.from = 2, .to = 1, .msg = append_entries{.term = 1}});
        const auto result = n.propose_configuration(voters({1, 2}));
        REQUIRE_FALSE(result.has_value());
        const auto* error = std::get_if<not_leader>(&result.error());
        REQUIRE(error != nullptr);
        CHECK(error->leader_hint == node_id{2});
    }
    SECTION("no entry of this term is committed yet (rule 3)") {
        elect(n);
        CHECK(refusal(n, voters({1, 2})) == change_refused::term_not_committed);
    }
    SECTION("the previous change is not committed yet (rule 2)") {
        elect_and_commit_noop(n);
        REQUIRE(n.propose_configuration(with_learner(voters({1, 2, 3}), 4)).has_value());
        CHECK(refusal(n, with_learner(with_learner(voters({1, 2, 3}), 4), 5)) == change_refused::change_pending);
    }
    SECTION("more than one voter differs") {
        elect_and_commit_noop(n);
        CHECK(refusal(n, voters({1, 2, 3, 4, 5})) == change_refused::invalid); // two in
        CHECK(refusal(n, voters({1})) == change_refused::invalid);             // two out
        CHECK(refusal(n, voters({1, 2, 4})) == change_refused::invalid);       // one out, one in
    }
    SECTION("the ids are not ascending and unique") {
        elect_and_commit_noop(n);
        auto config = with_learner(voters({1, 2, 3}), 4);
        std::ranges::swap(config.members[2], config.members[3]);
        CHECK(refusal(n, config) == change_refused::invalid); // out of order
        config.members[2].id = 3;
        CHECK(refusal(n, config) == change_refused::invalid); // 3 twice
        config.members[2].id = 0;
        CHECK(refusal(n, config) == change_refused::invalid); // 0
    }
    SECTION("the entry would not fit into one append_entries") {
        elect_and_commit_noop(n);
        auto config = with_learner(voters({1, 2, 3}), 4);
        config.members[3].raft_address = std::string(2000, 'x');
        CHECK(refusal(n, config) == change_refused::invalid);
    }
    SECTION("a valid change appends one entry, in effect at once") {
        elect_and_commit_noop(n);
        const auto next = with_learner(voters({1, 2, 3}), 4);
        CHECK(n.propose_configuration(next) == log_index{2});
        CHECK(n.log().back() == config_entry(1, next));
        CHECK(n.current_configuration() == next);
        CHECK(n.configuration_index() == 2);
        CHECK(recipients(n.take_output()) == std::set<node_id>{2, 3, 4}); // the new member gets the log too
    }
}

TEST_CASE("no voter may be left", "[membership]") {
    memory_storage store;
    node n{make_config(1, {1}), &store};
    REQUIRE(ticks_until_election(n) != -1); // alone, it wins at once and commits its no-op
    REQUIRE(n.current_role() == role::leader);
    REQUIRE(n.commit_index() == 1);
    CHECK(refusal(n, configuration{}) == change_refused::invalid);
    auto learner = voters({1});
    learner.members[0].voter = false;
    CHECK(refusal(n, learner) == change_refused::invalid);
}

TEST_CASE("a learner is promoted once it has caught up, and not before", "[membership]") {
    memory_storage store;
    node n{config{.self = 1, .bootstrap = with_learner(with_learner(voters({1, 2, 3}), 4), 5)}, &store};
    elect_and_commit_noop(n);
    REQUIRE(n.propose(std::vector<std::byte>(1)) == log_index{2});
    ack(n, 2, 2);
    REQUIRE(n.commit_index() == 2);

    // Learner 4 is behind the commit index: it stays a learner.
    ack(n, 4, 1);
    CHECK_FALSE(n.current_configuration().is_voter(4));

    // Once it has reached the commit index, the leader appends a configuration in which it votes (rule 4).
    ack(n, 4, 2);
    CHECK(n.current_configuration() == with_learner(voters({1, 2, 3, 4}), 5));
    CHECK(n.configuration_index() == 3);

    // Learner 5 has caught up too, but one change at a time (rule 2): it waits until the entry that made 4 a voter
    // is committed, on three of the four voters now.
    ack(n, 5, 3);
    ack(n, 2, 3);
    CHECK(n.commit_index() == 2);
    CHECK_FALSE(n.current_configuration().is_voter(5));
    ack(n, 4, 3);
    CHECK(n.commit_index() == 3);
    CHECK(n.current_configuration() == voters({1, 2, 3, 4, 5}));
    CHECK(n.configuration_index() == 4);
}

TEST_CASE("a leader that removes itself leads until the change is committed, then steps down", "[membership]") {
    memory_storage store;
    node n{make_config(1, {1, 2, 3}), &store};
    elect_and_commit_noop(n);
    REQUIRE(n.propose_configuration(voters({2, 3})) == log_index{2});

    // It still leads, but no longer counts itself (rule 5): on 1 and 2 the entry is on two of the three old voters,
    // but on only one of the two new ones.
    ack(n, 2, 2);
    CHECK(n.current_role() == role::leader);
    CHECK(n.commit_index() == 1);

    // With the copy on 3 it is committed, and the leader steps down.
    ack(n, 3, 2);
    CHECK(n.commit_index() == 2);
    CHECK(n.current_role() == role::follower);

    // As a non-member it never starts an election again.
    wait_long(n);
    CHECK(n.current_role() == role::follower);
    CHECK(n.current_term() == 1);
}

TEST_CASE("a node that hears from a leader ignores request_vote (rule 6)", "[membership]") {
    // An up-to-date candidate of a later term: without rule 6 it would get the vote.
    const request_vote later{.term = 2, .last_log_index = 5, .last_log_term = 1};
    const auto granted = [](const output& out) {
        REQUIRE(out.messages.size() == 1);
        return std::get<request_vote_reply>(out.messages[0].msg).granted;
    };
    memory_storage store;

    SECTION("a leader") {
        node n{make_config(1, {1, 2, 3}), &store};
        elect(n);
        n.receive(envelope{.from = 3, .to = 1, .msg = later});
        CHECK(n.current_role() == role::leader);
        CHECK(n.current_term() == 1);
        CHECK(n.take_output().messages.empty());
    }
    SECTION("a follower, until the minimum election timeout has passed") {
        node n{make_config(2, {1, 2, 3}, 5), &store};
        n.receive(envelope{.from = 1, .to = 2, .msg = append_entries{.term = 1}});
        (void)n.take_output();
        for (int i = 1; i < min_timeout; ++i) {
            n.tick();
        }
        n.receive(envelope{.from = 3, .to = 2, .msg = later});
        CHECK(n.current_term() == 1);
        CHECK(n.take_output().messages.empty());

        n.tick();                                    // min_timeout ticks without the leader
        REQUIRE(n.current_role() == role::follower); // its own timeout is longer, with this seed
        n.receive(envelope{.from = 3, .to = 2, .msg = later});
        CHECK(n.current_term() == 2);
        CHECK(granted(n.take_output()));
    }
    SECTION("a follower that knows no leader") {
        node n{make_config(2, {1, 2, 3}), &store};
        n.receive(envelope{.from = 3, .to = 2, .msg = later});
        CHECK(n.current_term() == 2);
        CHECK(granted(n.take_output()));
    }
}

TEST_CASE("a removed server cannot depose the leader", "[membership]") {
    std::vector<memory_storage> stores(3);
    std::vector<node> nodes;
    for (node_id id = 1; id <= 3; ++id) {
        nodes.emplace_back(make_config(id, {1, 2, 3}, std::uint64_t{id} * 17), &stores[id - 1]);
    }
    const auto sl = ticks_until_stable_leader(nodes);
    auto& leader = nodes[sl.leader];
    const auto removed = nodes[sl.followers[0]].id();
    const auto term = leader.current_term();
    REQUIRE(leader.propose_configuration(without(leader.current_configuration(), removed)).has_value());
    deliver_all(nodes);
    REQUIRE(leader.commit_index() == leader.last_log_index());

    // The leader no longer sends to the removed server, so it never hears of its removal. It times out again and
    // again and asks for votes in ever higher terms, but the others hear from the leader and ignore it.
    for (int i = 0; i < 10 * max_timeout; ++i) {
        for (auto& n : nodes) {
            n.tick();
        }
        deliver_all(nodes);
    }
    CHECK(nodes[removed - 1].current_term() > term);
    CHECK(leader.current_role() == role::leader);
    CHECK(leader.current_term() == term);
    CHECK(nodes[sl.followers[1]].current_term() == term);
}

TEST_CASE("a new leader changes the configuration only after an entry of its term is committed", "[membership]") {
    // The 2015 bug (section 5.14, rule 3; the example in step 11.2 of PLAN.md). S1 to S4 vote, S5 is a learner.
    const auto first = with_learner(voters({1, 2, 3, 4}), 5);
    std::vector<memory_storage> stores(5);
    std::vector<node> nodes;
    const auto start_all = [&] {
        nodes.clear();
        for (node_id id = 1; id <= 5; ++id) {
            nodes.emplace_back(config{.self = id, .bootstrap = first, .random_seed = std::uint64_t{id} * 11},
                               &stores[id - 1]);
        }
    };
    start_all();

    // S1 leads term 1, and its no-op is committed on S1 to S4.
    REQUIRE(ticks_until_election(nodes[0]) != -1);
    deliver_if(nodes, among({1, 2, 3, 4}));
    REQUIRE(nodes[0].current_role() == role::leader);
    REQUIRE(nodes[0].commit_index() == 1);

    // 1. S1's heartbeat reaches only S5. Once S5 has caught up, S1 makes it a voter (rule 4), and that entry, too,
    //    reaches only S5: it is on two of five voters, not committed.
    for (int i = 0; i < config{}.heartbeat_interval_ticks; ++i) {
        nodes[0].tick();
    }
    deliver_if(nodes, among({1, 5}));
    REQUIRE(nodes[0].current_configuration() == voters({1, 2, 3, 4, 5}));
    REQUIRE(nodes[4].current_configuration() == voters({1, 2, 3, 4, 5}));
    REQUIRE(nodes[0].commit_index() == 1);

    // 2. S2, S3 and S4 hear nothing more. The first of them to time out wins term 2 with the votes of the others.
    std::vector<node_id> candidates;
    for (int i = 0; i < max_timeout && candidates.empty(); ++i) {
        for (node_id id = 2; id <= 4; ++id) {
            nodes[id - 1].tick();
            if (nodes[id - 1].current_role() == role::candidate) {
                candidates.push_back(id);
            }
        }
    }
    REQUIRE(candidates.size() == 1); // with these seeds; two at once would split the vote
    const auto c = candidates.front();
    std::vector<node_id> others;
    std::ranges::copy_if(std::vector<node_id>{2, 3, 4}, std::back_inserter(others),
                         [c](node_id id) { return id != c; });
    auto& leader = nodes[c - 1];
    deliver_round(nodes, among({2, 3, 4})); // the requests
    deliver_round(nodes, among({2, 3, 4})); // the votes
    REQUIRE(leader.current_role() == role::leader);
    REQUIRE(leader.current_term() == 2);

    // Rule 3: until its no-op is committed, the new leader may not change the configuration. Without the rule it
    // would remove a server now, and S1 could later win with the votes of S4 and S5: 3 of its 5 voters.
    CHECK(refusal(leader, without(first, others[1])) == change_refused::term_not_committed);

    SECTION("S1 does not get the no-op: the others refuse its older log") {
        deliver_if(nodes, among({2, 3, 4}));
        REQUIRE(leader.commit_index() == 2);
        // Now the change is allowed. Without others[1], the configuration needs 2 of 3, and two have it.
        REQUIRE(leader.propose_configuration(without(first, others[1])) == log_index{3});
        deliver_if(nodes, among({c, others[0]}));
        REQUIRE(leader.commit_index() == 3);

        // 3. Later nobody hears from a leader (all restart), and S1 asks for votes, counting with its five voters.
        //    Only S5 says yes, in the same term as S1 and in the next: S1 never gets three votes.
        start_all();
        for (int attempt = 0; attempt < 2; ++attempt) {
            ticks_until_new_term(nodes[0]);
            int granted = 0;
            deliver_if(nodes, [&granted](const envelope& env) {
                const auto* reply = std::get_if<request_vote_reply>(&env.msg);
                granted += (env.to == 1 && reply != nullptr && reply->granted) ? 1 : 0;
                return true;
            });
            CHECK(granted == 1);
            CHECK(nodes[0].current_role() == role::candidate);
        }
    }
    SECTION("S1 gets the no-op: it replaces S1's configuration entry") {
        deliver_if(nodes, among({1, c, others[0]}));
        CHECK(leader.commit_index() == 2);
        CHECK(nodes[0].current_role() == role::follower);
        CHECK(nodes[0].current_configuration() == first); // rule 1: the entry is gone, and with it S5's vote
    }
}
