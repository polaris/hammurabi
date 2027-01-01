#include "kv_string_makers.h" // IWYU pragma: keep
#include "raft_test_helpers.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace hammurabi;

// One client's session: its id and the number of its last request.
struct client_session {
    std::uint64_t id = 0;
    std::uint64_t sequence = 0;

    // The next request of this client, numbered one higher than the last.
    kv::request next(kv::operation op) { return {.client_id = id, .sequence = ++sequence, .op = std::move(op)}; }
};

struct stable_leader {
    int ticks = 0;
    std::size_t leader{}; // index into replicas
    std::vector<std::size_t> followers{};
};

struct test_cluster {
    std::array<raft::memory_storage, 3> stores; // replicas point here: must not move
    std::vector<replica> replicas;
    std::map<request_id, kv::response> responses; // everything any replica answered
    request_id next_id = 1;
    const std::map<raft::node_id, std::string> addresses{{1, "c1"}, {2, "c2"}, {3, "c3"}}; // for clients

    // Voters 1, 2 and 3, with the client addresses that leader hints name.
    [[nodiscard]] raft::configuration configuration() const {
        auto config = raft::testing::voters({1, 2, 3});
        for (auto& m : config.members) {
            m.client_address = addresses.at(m.id);
        }
        return config;
    }

    // Network faults: messages to or from an isolated node, or on a blocked (from, to) link, are dropped.
    std::set<raft::node_id> isolated;
    std::set<std::pair<raft::node_id, raft::node_id>> blocked;

    explicit test_cluster(std::uint64_t snapshot_every = 0) {
        for (raft::node_id id = 1; id <= 3; ++id) {
            replicas.emplace_back(raft::config{.self = id, .bootstrap = configuration(), .random_seed = id},
                                  &stores.at(id - 1), snapshot_every);
        }
    }
    test_cluster(const test_cluster&) = delete;
    test_cluster& operator=(const test_cluster&) = delete;
    test_cluster(test_cluster&&) = delete;
    test_cluster& operator=(test_cluster&&) = delete;
    ~test_cluster() = default;

    void run_for(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            for (auto& r : replicas) {
                r.tick();
            }
            deliver_all();
        }
    }

    // Ticks only replicas[index], delivering after each tick: the others stay quiet.
    void run_one_for(std::size_t index, int ticks) {
        for (int i = 0; i < ticks; ++i) {
            replicas.at(index).tick();
            deliver_all();
        }
    }

    void heal() {
        isolated.clear();
        blocked.clear();
    }

    [[nodiscard]] bool dropped(const raft::envelope& env) const {
        if (env.to < 1 || env.to > replicas.size()) {
            return true; // a member the test has no replica for, such as one just added
        }
        return isolated.contains(env.from) || isolated.contains(env.to) || blocked.contains({env.from, env.to});
    }

    // Delivers messages until none are left (dropping those the faults cut off); collects every response.
    void deliver_all() {
        while (true) {
            std::vector<raft::envelope> in_flight;
            for (auto& r : replicas) {
                auto out = r.take_output();
                in_flight.insert(in_flight.end(), out.messages.begin(), out.messages.end());
                for (auto& [id, resp] : out.responses) {
                    const auto [_, fresh] = responses.try_emplace(id, std::move(resp));
                    REQUIRE(fresh); // every request is answered exactly once
                }
            }
            if (in_flight.empty()) {
                return;
            }
            for (const auto& env : in_flight) {
                if (!dropped(env)) {
                    replicas.at(env.to - 1).receive(env);
                }
            }
        }
    }

    // Ticks and delivers until one replica leads and the others follow. Isolated replicas don't count:
    // an old leader that is cut off still believes it leads.
    stable_leader elect_leader(int limit = 100) {
        for (int i = 1; i <= limit; ++i) {
            for (auto& r : replicas) {
                r.tick();
            }
            deliver_all();
            std::size_t leaders = 0;
            std::vector<std::size_t> followers;
            std::size_t leader = 0;
            for (std::size_t j = 0; j < replicas.size(); ++j) {
                const auto& n = replicas.at(j).node();
                if (isolated.contains(n.id())) {
                    continue;
                }
                if (n.current_role() == raft::role::leader) {
                    ++leaders;
                    leader = j;
                } else if (n.current_role() == raft::role::follower) {
                    followers.push_back(j);
                }
            }
            if (leaders == 1 && followers.size() == replicas.size() - isolated.size() - 1) {
                return stable_leader{.ticks = i, .leader = leader, .followers = followers};
            }
        }
        FAIL("no stable leader within " << limit << " ticks");
        std::unreachable(); // FAIL throws; this tells the compiler too
    }

    // Submits without delivering; the answer arrives in responses once the test delivers.
    request_id submit(replica& r, const kv::request& req) {
        const auto id = next_id++;
        r.submit(id, req);
        return id;
    }

    request_id submit(replica& r, client_session& session, kv::operation op) {
        return submit(r, session.next(std::move(op)));
    }

    request_id submit(replica& r, const kv::admin_request& req) {
        const auto id = next_id++;
        r.submit(id, req);
        return id;
    }

    // Submits, delivers everything, and returns the answer.
    kv::response request(replica& r, const kv::request& req) {
        const auto id = submit(r, req);
        deliver_all();
        REQUIRE(responses.contains(id));
        return responses.at(id);
    }

    kv::response request(replica& r, client_session& session, kv::operation op) {
        return request(r, session.next(std::move(op)));
    }

    kv::response request(replica& r, const kv::admin_request& req) {
        const auto id = submit(r, req);
        deliver_all();
        REQUIRE(responses.contains(id));
        return responses.at(id);
    }

    // Registers a new client at the leader and waits until it is committed.
    client_session register_client(replica& leader) {
        const auto answer = request(leader, kv::request{.op = kv::register_client{}});
        REQUIRE(std::holds_alternative<kv::registered>(answer));
        return client_session{.id = std::get<kv::registered>(answer).client_id};
    }
};

// One operation of each kind whose key and values add up to max_payload_bytes + 1. Each still encodes to
// less than raft's max_append_bytes, so only the replica's own limit can reject it.
std::vector<kv::operation> oversized_operations() {
    constexpr auto over = max_payload_bytes + 1;
    constexpr auto half = over / 2;
    return {
        kv::get{.key = std::string(over, 'k')},
        kv::remove{.key = std::string(over, 'k')},
        kv::put{.key = "k", .value = std::string(over - 1, 'v')},
        kv::cas{.key = "k", .expected = std::nullopt, .desired = std::string(over - 1, 'd')},
        // expected counts too: without it this one would be only about half the limit
        kv::cas{.key = "k", .expected = std::string(half, 'e'), .desired = std::string(over - 1 - half, 'd')},
    };
}

// Ticks a lone replica until it has elected itself: its election timeout is at most 2t ticks.
void single_replica_elect(replica& r, const raft::config& cfg) {
    for (int i = 0; i < 2 * cfg.election_timeout_ticks && r.node().current_role() != raft::role::leader; ++i) {
        r.tick();
    }
    REQUIRE(r.node().current_role() == raft::role::leader);
}

// Registers a client at a lone leader: its entry commits at once, so the answer comes with the next take_output.
client_session single_replica_register(replica& r) {
    r.submit(0, kv::request{.op = kv::register_client{}});
    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    const auto* answer = std::get_if<kv::registered>(&out.responses.front().second);
    REQUIRE(answer != nullptr);
    return client_session{.id = answer->client_id};
}

const kv::response ok{kv::result{.code = kv::status::ok}};
const kv::response change_in_progress{kv::rejection::change_in_progress};
const kv::response invalid_change{kv::rejection::invalid_change};
const kv::add_member add_4{.id = 4, .raft_address = "node-4:7000", .client_address = "c4"};

} // namespace

TEST_CASE("a node that does not know the leader as a member redirects without an address", "[replica][membership]") {
    // A new node: no bootstrap, so no members. It follows node 1, but the entry that adds it has not arrived yet.
    raft::memory_storage store;
    replica r(raft::config{.self = 4}, &store);
    r.receive(raft::envelope{.from = 1, .to = 4, .msg = raft::append_entries{.term = 1}});
    (void)r.take_output();
    REQUIRE(r.node().leader_hint() == 1);

    r.submit(1, kv::request{.op = kv::get{.key = "x"}});
    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().second == kv::response{kv::not_leader{.leader_address = std::nullopt}});
}

TEST_CASE("put then get returns the value", "[replica]") {
    test_cluster c;
    const auto elected = c.elect_leader();
    auto& leader = c.replicas.at(elected.leader);
    auto client = c.register_client(leader);

    REQUIRE(c.request(leader, client, kv::put{.key = "x", .value = "1"}) == ok);
    REQUIRE(c.request(leader, client, kv::get{.key = "x"}) ==
            kv::response{kv::result{.code = kv::status::ok, .value = "1"}});
}

TEST_CASE("followers apply committed entries too", "[replica]") {
    test_cluster c;
    const auto elected = c.elect_leader();
    auto& leader = c.replicas.at(elected.leader);
    auto client = c.register_client(leader);

    REQUIRE(c.request(leader, client, kv::put{.key = "x", .value = "1"}) == ok);

    for (const auto i : elected.followers) {
        const auto& r = c.replicas.at(i);
        CHECK(r.machine().read(kv::get{.key = "x"}) ==
              kv::result{.code = kv::status::not_found, .value = std::nullopt});
    }

    // Followers learn the new commit index from the next append_entries: one heartbeat interval.
    c.run_for(raft::config{}.heartbeat_interval_ticks);

    for (const auto& r : c.replicas) {
        CHECK(r.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::ok, .value = "1"});
    }
}

TEST_CASE("results pass through unchanged", "[replica]") {
    test_cluster c;
    const auto elected = c.elect_leader();
    auto& leader = c.replicas.at(elected.leader);
    auto client = c.register_client(leader);

    REQUIRE(c.request(leader, client, kv::put{.key = "x", .value = "1"}) == ok);
    REQUIRE(c.request(leader, client, kv::get{.key = "missing"}) ==
            kv::response{kv::result{.code = kv::status::not_found}});
    REQUIRE(c.request(leader, client, kv::cas{.key = "x", .expected = "2", .desired = "3"}) ==
            kv::response{kv::result{.code = kv::status::cas_failed, .value = "1"}});
    REQUIRE(c.request(leader, client, kv::cas{.key = "missing", .expected = "1", .desired = "3"}) ==
            kv::response{kv::result{.code = kv::status::cas_failed, .value = std::nullopt}});
}

TEST_CASE("a single-node cluster answers at the next take_output", "[replica]") {
    // With one node, propose() commits at once; submit() must register the client in pending_ before
    // the next take_output() hands out that entry, or the answer is lost.
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);

    single_replica_elect(r, cfg);
    const auto startup = r.take_output(); // the leader's committed no-op: nobody waits for it
    REQUIRE(startup.responses.empty());
    auto client = single_replica_register(r);

    r.submit(1, client.next(kv::put{.key = "x", .value = "42"}));
    const auto out = r.take_output();

    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().first == 1);
    CHECK(out.responses.front().second == ok);
    CHECK(out.messages.empty()); // no peers, so nothing to send
    CHECK(r.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::ok, .value = "42"});
}

TEST_CASE("a request to a follower answers not_leader with the leader's client address", "[replica]") {
    // Answered by submit() itself: no proposal, no messages, and nothing executed anywhere.
    test_cluster c;
    const auto elected = c.elect_leader();
    const auto& leader = c.replicas.at(elected.leader);
    auto& follower = c.replicas.at(elected.followers.at(0));
    auto client = c.register_client(c.replicas.at(elected.leader));
    const auto leader_log_before = leader.node().log().size(); // the leader's no-op and the registration

    // take_output() directly instead of request(): deliver_all() would hide whether the answer needed messages.
    const auto id = c.submit(follower, client, kv::put{.key = "x", .value = "1"});
    const auto out = follower.take_output();

    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().first == id);
    CHECK(out.responses.front().second ==
          kv::response{kv::not_leader{.leader_address = c.addresses.at(leader.node().id())}});
    CHECK(out.messages.empty());

    c.deliver_all();
    CHECK(leader.node().log().size() == leader_log_before); // never reached the log
    for (const auto& r : c.replicas) {
        CHECK(r.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::not_found});
    }
}

TEST_CASE("a request at exactly max_payload_bytes is accepted", "[replica]") {
    // Key + value == 1024 bytes: appended to the log and answered with a result.
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);

    single_replica_elect(r, cfg);
    auto client = single_replica_register(r);

    const auto log_before = r.node().log().size(); // the leader's no-op and the registration

    const auto op = kv::put{.key = "x", .value = std::string(max_payload_bytes - 1, 'x')};
    REQUIRE(op.key.size() + op.value.size() == max_payload_bytes);

    const auto req = client.next(op);
    r.submit(1, req);
    REQUIRE(r.node().log().size() == log_before + 1);

    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().second == ok);

    // The log holds the log format (encode(command)), not the client format with its version byte.
    const auto cmd = kv::command{.client_id = req.client_id, .sequence = req.sequence, .op = op};
    const auto& entry = r.node().log().back();
    CHECK(entry ==
          raft::log_entry{.term = r.node().current_term(), .kind = raft::entry_kind::command, .data = kv::encode(cmd)});
}

TEST_CASE("a request over max_payload_bytes answers too_large and adds nothing to the log", "[replica]") {
    // Every operation kind, one byte over the limit: covers each branch of the replica's payload count.
    const auto op = GENERATE(from_range(oversized_operations()));
    CAPTURE(op.index()); // not op itself: it would print over 1 KiB

    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);

    single_replica_elect(r, cfg);
    auto client = single_replica_register(r);

    // A copy: log() returns a span, which would show the live log (or dangle), not the log as it was.
    const auto log_before = r.node().log() | std::ranges::to<std::vector>(); // the no-op and the registration

    r.submit(1, client.next(op));
    REQUIRE(std::ranges::equal(r.node().log(), log_before));

    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().first == 1);
    CHECK(out.responses.front().second == kv::response{kv::rejection::too_large});
}

TEST_CASE("raft's command_too_large answers too_large", "[replica]") {
    // A small max_append_bytes makes propose() reject a command that is well under the replica's 1 KiB limit.
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1}), .max_append_bytes = 100};
    replica r(cfg, &store);

    single_replica_elect(r, cfg);
    auto client = single_replica_register(r);
    const auto log_before = r.node().log().size(); // the leader's no-op and the registration

    r.submit(1, client.next(kv::put{.key = "k", .value = std::string(200, 'v')}));
    CHECK(r.node().log().size() == log_before);

    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().first == 1);
    CHECK(out.responses.front().second == kv::response{kv::rejection::too_large});
}

TEST_CASE("a pending request answers not_leader when the leader steps down", "[replica]") {
    // The old leader only learns that a newer term exists. Nothing commits in that batch, so the step-down
    // flush is what answers the client.
    test_cluster c;
    const auto old = c.elect_leader().leader;
    auto& old_leader = c.replicas.at(old);
    const auto old_term = old_leader.node().current_term();
    auto client = c.register_client(old_leader);

    c.isolated.insert(old_leader.node().id());
    const auto id = c.submit(old_leader, client, kv::put{.key = "x", .value = "1"});
    c.deliver_all();
    REQUIRE_FALSE(c.responses.contains(id)); // cut off, so it can't commit

    c.elect_leader(); // the other two elect a new leader in a newer term

    // Reconnect, but tick only the old leader: its heartbeat is rejected with the newer term.
    c.heal();
    c.run_one_for(old, raft::config{}.heartbeat_interval_ticks);

    CHECK(old_leader.node().current_role() == raft::role::follower);
    CHECK(old_leader.node().current_term() > old_term);
    REQUIRE(c.responses.contains(id));
    // A rejection tells the old leader the newer term, but not who leads it.
    CHECK(c.responses.at(id) == kv::response{kv::not_leader{.leader_address = std::nullopt}});
    // The entry is still in its log: the client was answered without waiting for the entry's fate.
    CHECK(old_leader.node().log().back().term == old_term);
}

TEST_CASE("an entry overwritten by another leader answers not_leader, not that leader's result", "[replica]") {
    // Without the term check, the old leader would apply the new leader's command at our index and send *its*
    // result to our client: "ok" for a write that never happened.
    test_cluster c;
    const auto old = c.elect_leader().leader;
    auto& old_leader = c.replicas.at(old);
    // Both clients register while all nodes are connected: indexes 2 and 3, committed everywhere.
    auto ours = c.register_client(old_leader);
    auto other = c.register_client(old_leader);

    c.isolated.insert(old_leader.node().id());
    const auto first = c.submit(old_leader, ours, kv::put{.key = "x", .value = "1"});  // index 4
    const auto second = c.submit(old_leader, ours, kv::put{.key = "x", .value = "2"}); // index 5
    c.deliver_all();

    const auto elected = c.elect_leader();
    auto& new_leader = c.replicas.at(elected.leader);
    // The new leader's no-op takes index 4, and the other client's put takes index 5.
    REQUIRE(c.request(new_leader, other, kv::put{.key = "y", .value = "9"}) == ok);
    REQUIRE(new_leader.node().log().size() == 5);

    // Reconnect and let only the new leader speak: one append_entries replaces indexes 4 and 5 and commits them.
    c.heal();
    c.run_one_for(elected.leader, raft::config{}.heartbeat_interval_ticks);

    const auto redirect = kv::response{kv::not_leader{.leader_address = c.addresses.at(new_leader.node().id())}};
    CHECK(c.responses.at(first) == redirect);  // index 4 now holds the no-op
    CHECK(c.responses.at(second) == redirect); // index 5 now holds put y=9, whose result would be "ok"
    CHECK(old_leader.machine().read(kv::get{.key = "y"}) == kv::result{.code = kv::status::ok, .value = "9"});
    CHECK(old_leader.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::not_found});
}

TEST_CASE("an entry that commits in the same batch as the step-down answers with the result", "[replica]") {
    // One receive() both demotes the old leader and commits its entry. The replica applies first and flushes
    // second, so the client gets the real result instead of a needless not_leader.
    test_cluster c;
    const auto before = c.elect_leader();
    auto& old_leader = c.replicas.at(before.leader);
    const auto old_id = old_leader.node().id();
    const auto keeper_id = c.replicas.at(before.followers.at(0)).node().id(); // will store the entry
    const auto other_id = c.replicas.at(before.followers.at(1)).node().id();  // won't
    auto client = c.register_client(old_leader);                              // committed on all three

    // The entry reaches keeper, but keeper's reply and everything to other are lost:
    // the old leader never learns that the entry is on a majority.
    c.blocked = {{keeper_id, old_id}, {old_id, other_id}};
    const auto id = c.submit(old_leader, client, kv::put{.key = "x", .value = "1"});
    c.deliver_all();
    REQUIRE_FALSE(c.responses.contains(id));
    REQUIRE(c.replicas.at(keeper_id - 1).node().log().size() == old_leader.node().log().size());

    // Cut the old leader off. Only keeper can win: other's log is behind, so keeper won't vote for it.
    c.heal();
    c.isolated.insert(old_id);
    const auto after = c.elect_leader();
    REQUIRE(c.replicas.at(after.leader).node().id() == keeper_id);

    // Reconnect and let only the new leader speak: its append_entries matches the old leader's log
    // and carries a commit index that covers our entry.
    c.heal();
    c.run_one_for(after.leader, raft::config{}.heartbeat_interval_ticks);

    CHECK(old_leader.node().current_role() == raft::role::follower);
    REQUIRE(c.responses.contains(id));
    CHECK(c.responses.at(id) == ok);
    CHECK(old_leader.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::ok, .value = "1"});
}

TEST_CASE("register_client answers with the log index of its entry", "[replica]") {
    test_cluster c;
    auto& leader = c.replicas.at(c.elect_leader().leader);

    const auto first = c.register_client(leader);
    CHECK(first.id == leader.node().log().size()); // the entry just appended
    const auto second = c.register_client(leader);
    CHECK(second.id == first.id + 1);
}

TEST_CASE("a request that breaks the session rules answers malformed and adds nothing to the log", "[replica]") {
    const auto req = GENERATE(
        kv::request{.client_id = 0, .sequence = 0, .op = kv::put{.key = "x", .value = "1"}}, // put without a session
        kv::request{.client_id = 0, .sequence = 0, .op = kv::remove{.key = "x"}},
        kv::request{.client_id = 0, .sequence = 0, .op = kv::cas{.key = "x", .expected = std::nullopt, .desired = "1"}},
        kv::request{.client_id = 0, .sequence = 1, .op = kv::get{.key = "x"}},   // a sequence without a session
        kv::request{.client_id = 0, .sequence = 1, .op = kv::register_client{}}, // the same for register_client
        kv::request{.client_id = 2, .sequence = 1, .op = kv::register_client{}}, // registering again
        kv::request{.client_id = 2, .sequence = 0, .op = kv::put{.key = "x", .value = "1"}}); // sequence 0
    CAPTURE(req);

    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);
    single_replica_elect(r, cfg);
    REQUIRE(single_replica_register(r).id == 2); // so client id 2 above exists
    const auto log_before = r.node().log().size();

    r.submit(1, req);
    CHECK(r.node().log().size() == log_before);

    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front().second == kv::response{kv::rejection::malformed});
}

TEST_CASE("a get without a session is answered through ReadIndex, without a log entry", "[replica][read_index]") {
    test_cluster c;
    auto& leader = c.replicas.at(c.elect_leader().leader);
    auto client = c.register_client(leader);
    REQUIRE(c.request(leader, client, kv::put{.key = "x", .value = "1"}) == ok);
    const auto log_length = leader.node().log().size();

    for (int i = 0; i < 100; ++i) {
        REQUIRE(c.request(leader, kv::request{.op = kv::get{.key = "x"}}) ==
                kv::response{kv::result{.code = kv::status::ok, .value = "1"}});
    }
    CHECK(c.request(leader, kv::request{.op = kv::get{.key = "missing"}}) ==
          kv::response{kv::result{.code = kv::status::not_found}});
    CHECK(leader.node().log().size() == log_length); // 101 gets, not one entry
}

TEST_CASE("a get inside a session still goes through the log and uses up its sequence number", "[replica]") {
    test_cluster c;
    auto& leader = c.replicas.at(c.elect_leader().leader);
    auto client = c.register_client(leader);
    const auto log_length = leader.node().log().size();

    REQUIRE(c.request(leader, client, kv::get{.key = "x"}) == kv::response{kv::result{.code = kv::status::not_found}});
    CHECK(leader.node().log().size() == log_length + 1);
    // The next number is accepted, so the get really took its sequence number.
    CHECK(c.request(leader, client, kv::put{.key = "x", .value = "1"}) == ok);
}

TEST_CASE("a get at a follower answers not_leader with the leader's client address", "[replica][read_index]") {
    test_cluster c;
    const auto elected = c.elect_leader();
    auto& follower = c.replicas.at(elected.followers.front());
    const auto leader_address = c.addresses.at(c.replicas.at(elected.leader).node().id());

    CHECK(c.request(follower, kv::request{.op = kv::get{.key = "x"}}) ==
          kv::response{kv::not_leader{.leader_address = leader_address}});
}

TEST_CASE("a get waiting for its confirmation answers not_leader when the leader loses its majority",
          "[replica][read_index]") {
    test_cluster c;
    const auto elected = c.elect_leader();
    auto& old_leader = c.replicas.at(elected.leader);
    const auto old_id = old_leader.node().id();

    // Cut the leader off: its get cannot be confirmed, and the others elect a new leader.
    c.isolated.insert(old_id);
    const auto id = c.submit(old_leader, kv::request{.op = kv::get{.key = "x"}});
    c.run_for(100);
    CHECK_FALSE(c.responses.contains(id)); // no answer at all is fine; a stale one would not be

    // Healed, the old leader hears the new term, steps down and sends the client to the new leader.
    c.heal();
    c.run_for(20);
    REQUIRE(c.responses.contains(id));
    const auto* redirect = std::get_if<kv::not_leader>(&c.responses.at(id));
    REQUIRE(redirect != nullptr);
    CHECK(redirect->leader_address != c.addresses.at(old_id));
}

TEST_CASE("a single-node cluster answers a get at the next take_output", "[replica][read_index]") {
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);
    single_replica_elect(r, cfg);
    (void)r.take_output();
    auto client = single_replica_register(r);
    r.submit(1, client.next(kv::put{.key = "x", .value = "42"}));
    (void)r.take_output();

    r.submit(2, kv::request{.op = kv::get{.key = "x"}});
    const auto out = r.take_output();
    REQUIRE(out.responses.size() == 1);
    CHECK(out.responses.front() ==
          std::pair<request_id, kv::response>{2, kv::result{.code = kv::status::ok, .value = "42"}});
}

TEST_CASE("a retried cas at the new leader answers ok, not cas_failed", "[replica]") {
    // The example of section 5.8: the cas commits, but its answer never reaches the client. The client
    // retries the same request at the new leader, which has the session and answers from it.
    test_cluster c;
    const auto old = c.elect_leader().leader;
    auto& old_leader = c.replicas.at(old);
    auto client = c.register_client(old_leader);

    REQUIRE(c.request(old_leader, client, kv::put{.key = "balance", .value = "100"}) == ok);

    const auto cas = client.next(kv::cas{.key = "balance", .expected = "100", .desired = "50"});
    REQUIRE(c.request(old_leader, cas) == ok); // committed and applied, but this answer never reaches the client

    c.isolated.insert(old_leader.node().id());
    auto& new_leader = c.replicas.at(c.elect_leader().leader);

    CHECK(c.request(new_leader, cas) == ok); // the same request; without sessions: cas_failed, balance is 50
    CHECK(new_leader.machine().read(kv::get{.key = "balance"}) == kv::result{.code = kv::status::ok, .value = "50"});

    // The session goes on: the next number runs normally.
    CHECK(c.request(new_leader, client, kv::get{.key = "balance"}) ==
          kv::response{kv::result{.code = kv::status::ok, .value = "50"}});
}

TEST_CASE("an unknown client id answers session_expired on every node and executes nothing", "[replica]") {
    // What an evicted client sees (the eviction itself is tested in [kv]): the request reaches the log, and
    // every node refuses it alike instead of running it a second time.
    test_cluster c;
    auto& leader = c.replicas.at(c.elect_leader().leader);

    CHECK(c.request(leader, kv::request{.client_id = 99, .sequence = 1, .op = kv::put{.key = "x", .value = "1"}}) ==
          kv::response{kv::rejection::session_expired});
    c.run_for(raft::config{}.heartbeat_interval_ticks);
    for (const auto& r : c.replicas) {
        CHECK(r.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::not_found});
    }
}

TEST_CASE("a replica takes a snapshot every snapshot_every applied entries", "[replica][snapshot]") {
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store, 3);

    single_replica_elect(r, cfg);
    (void)r.take_output();                    // index 1: the leader's no-op
    auto client = single_replica_register(r); // index 2
    CHECK(r.node().snapshot_index() == 0);

    const auto put = [&r, &client](const std::string& key) {
        r.submit(0, client.next(kv::put{.key = key, .value = "v"}));
        return r.take_output();
    };
    CHECK(put("a").compacted == 3); // index 3: three entries applied
    CHECK(r.node().snapshot_index() == 3);
    CHECK(r.node().log().empty());
    CHECK(store.load().snap.data == r.machine().snapshot()); // the state after index 3

    CHECK_FALSE(put("b").compacted.has_value());
    CHECK_FALSE(put("c").compacted.has_value());
    CHECK(r.node().snapshot_index() == 3);
    CHECK(put("d").compacted == 6); // index 6: three more since the snapshot
    CHECK(r.node().snapshot_index() == 6);
}

TEST_CASE("with snapshot_every 0 a replica never takes a snapshot", "[replica][snapshot]") {
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    replica r(cfg, &store);

    single_replica_elect(r, cfg);
    (void)r.take_output();
    auto client = single_replica_register(r);
    for (int i = 0; i < 20; ++i) {
        r.submit(0, client.next(kv::put{.key = "x", .value = "v"}));
        (void)r.take_output();
    }
    CHECK(r.node().snapshot_index() == 0);
    CHECK(r.node().log().size() == 22);
}

TEST_CASE("a restarted replica starts from its snapshot and replays the entries after it", "[replica][snapshot]") {
    raft::memory_storage store;
    const raft::config cfg{.self = 1, .bootstrap = raft::testing::voters({1})};
    kv::state_machine before;
    {
        replica r(cfg, &store, 3);
        single_replica_elect(r, cfg);
        (void)r.take_output();
        auto client = single_replica_register(r);
        r.submit(1, client.next(kv::put{.key = "x", .value = "1"})); // index 3: the snapshot ends here
        (void)r.take_output();
        r.submit(2, client.next(kv::put{.key = "y", .value = "2"})); // index 4: in the log after it
        (void)r.take_output();
        REQUIRE(r.node().snapshot_index() == 3);
        before = r.machine();
    } // the replica is gone, its storage stays

    replica restarted(cfg, &store, 3);
    CHECK(restarted.take_output().restored == 3); // the first output hands over the snapshot
    CHECK(restarted.machine().read(kv::get{.key = "x"}) == kv::result{.code = kv::status::ok, .value = "1"});
    // Index 4 is in the log, but the restarted node does not know yet that it is committed.
    CHECK(restarted.machine().read(kv::get{.key = "y"}) == kv::result{.code = kv::status::not_found});

    single_replica_elect(restarted, cfg);
    (void)restarted.take_output(); // its no-op commits, and index 4 with it
    CHECK(restarted.machine() == before);
}

TEST_CASE("a snapshot that is not a valid state throws", "[replica][snapshot]") {
    // Only state_machine::snapshot() writes these bytes, so this is corruption, like a log entry that is not a command.
    raft::memory_storage store{raft::persistent_state{
        .hard = {.term = 1}, .snap = {.last_index = 5, .last_term = 1, .data = {std::byte{0xFF}}}}};
    replica r(raft::config{.self = 1, .bootstrap = raft::testing::voters({1})}, &store);
    CHECK_THROWS_AS(r.take_output(), std::runtime_error);
}

TEST_CASE("a follower behind the leader's snapshot gets the leader's state from it", "[replica][snapshot]") {
    test_cluster c{3};
    const auto elected = c.elect_leader();
    auto& leader = c.replicas.at(elected.leader);
    auto& lagging = c.replicas.at(elected.followers.front());
    c.isolated.insert(lagging.node().id());

    auto client = c.register_client(leader);
    for (const auto* key : {"a", "b", "c", "d"}) {
        REQUIRE(c.request(leader, client, kv::put{.key = key, .value = "v"}) == ok);
    }
    // The leader has compacted the entries the lagging follower needs next: AppendEntries can't bring them.
    REQUIRE(leader.node().snapshot_index() > lagging.node().last_log_index());

    c.heal();
    c.run_for(raft::config{}.heartbeat_interval_ticks);
    CHECK(lagging.node().snapshot_index() == leader.node().snapshot_index());
    CHECK(lagging.machine() == leader.machine());
}

TEST_CASE("a pending request whose entry a snapshot replaces answers not_leader", "[replica][snapshot]") {
    // The old leader learns of the new leader through its snapshot: it steps down and installs in one batch.
    test_cluster c{3};
    const auto old = c.elect_leader().leader;
    auto& old_leader = c.replicas.at(old);
    auto client = c.register_client(old_leader); // index 2, on all three

    c.isolated.insert(old_leader.node().id());
    const auto id = c.submit(old_leader, client, kv::put{.key = "x", .value = "1"}); // index 3, cut off
    c.deliver_all();

    const auto elected = c.elect_leader(); // the new leader's no-op takes index 3, and its snapshot covers it
    auto& new_leader = c.replicas.at(elected.leader);
    REQUIRE(new_leader.node().snapshot_index() >= 3);

    c.heal();
    c.run_one_for(elected.leader, raft::config{}.heartbeat_interval_ticks);

    CHECK(old_leader.node().snapshot_index() == new_leader.node().snapshot_index());
    REQUIRE(c.responses.contains(id));
    CHECK(c.responses.at(id) == kv::response{kv::not_leader{.leader_address = c.addresses.at(new_leader.node().id())}});
    CHECK(old_leader.machine() == new_leader.machine()); // without x: the put never happened
}

TEST_CASE("an admin request at a follower is sent to the leader", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& follower = c.replicas.at(s.followers.front());
    const kv::response redirect{kv::not_leader{.leader_address = c.addresses.at(c.replicas.at(s.leader).node().id())}};

    CHECK(c.request(follower, kv::get_members{}) == redirect);
    CHECK(c.request(follower, add_4) == redirect);
    CHECK(c.request(follower, kv::remove_member{.id = 1}) == redirect);
    CHECK(follower.node().current_configuration() == c.configuration());
}

TEST_CASE("add_member adds a learner, and is answered once its entry is committed", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);

    const auto id = c.submit(leader, add_4);
    const auto* added = leader.node().current_configuration().find(4);
    REQUIRE(added != nullptr); // in effect at once (rule 1)
    CHECK_FALSE(added->voter);
    CHECK(added->raft_address == "node-4:7000");
    CHECK(added->client_address == "c4");
    CHECK_FALSE(c.responses.contains(id));

    c.deliver_all(); // the followers store the entry; the messages to node 4 go nowhere in this test
    CHECK(c.responses.at(id) == ok);
    CHECK(leader.node().commit_index() >= leader.node().configuration_index());
}

TEST_CASE("get_members answers once a heartbeat round has confirmed the leader", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);
    kv::members expected;
    for (const auto& m : c.configuration().members) {
        expected.list.push_back(kv::member{
            .id = m.id, .raft_address = m.raft_address, .client_address = m.client_address, .voter = m.voter});
    }

    CHECK(c.request(leader, kv::get_members{}) == kv::response{expected});

    // Cut off from its followers, the leader cannot know whether another one has changed the members since.
    for (const auto f : s.followers) {
        c.isolated.insert(c.replicas.at(f).node().id());
    }
    const auto id = c.submit(leader, kv::get_members{});
    c.run_one_for(s.leader, 5);
    CHECK_FALSE(c.responses.contains(id));
    c.heal();
    c.run_one_for(s.leader, 5); // the next heartbeat confirms it
    CHECK(c.responses.at(id) == kv::response{expected});
}

TEST_CASE("a change that finds nothing to change answers ok without an entry", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);
    const auto last = leader.node().last_log_index();

    CHECK(c.request(leader, kv::add_member{.id = 2, .raft_address = "node-2:7000", .client_address = "c2"}) == ok);
    CHECK(c.request(leader, kv::remove_member{.id = 9}) == ok);
    CHECK(leader.node().last_log_index() == last);

    // Another server under a member's id: the old one must be removed first.
    CHECK(c.request(leader, kv::add_member{.id = 2, .raft_address = "elsewhere:7000", .client_address = "c2"}) ==
          invalid_change);
    CHECK(leader.node().last_log_index() == last);
}

TEST_CASE("while a change is not committed, the next one is refused with change_in_progress", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);
    for (const auto f : s.followers) {
        c.isolated.insert(c.replicas.at(f).node().id());
    }

    const auto first = c.submit(leader, add_4);
    c.deliver_all();
    CHECK_FALSE(c.responses.contains(first));
    // A retry would change nothing, but the entry it finds may still be cut off.
    CHECK(c.request(leader, add_4) == change_in_progress);
    // Another change: rule 2.
    CHECK(c.request(leader, kv::remove_member{.id = 4}) == change_in_progress);

    c.heal();
    c.run_one_for(s.leader, 5); // the next heartbeat carries the entry
    CHECK(c.responses.at(first) == ok);
    CHECK(c.request(leader, add_4) == ok); // committed now: nothing to change
}

TEST_CASE("removing the last voter is an invalid change", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);

    for (const auto f : s.followers) {
        CHECK(c.request(leader, kv::remove_member{.id = c.replicas.at(f).node().id()}) == ok);
    }
    CHECK(leader.node().current_configuration().voter_count() == 1);
    CHECK(c.request(leader, kv::remove_member{.id = leader.node().id()}) == invalid_change);
    CHECK(leader.node().current_role() == raft::role::leader);
}

TEST_CASE("a leader that removes itself answers ok, then steps down", "[replica][membership]") {
    test_cluster c;
    const auto s = c.elect_leader();
    auto& leader = c.replicas.at(s.leader);
    const auto self = leader.node().id();

    CHECK(c.request(leader, kv::remove_member{.id = self}) == ok);
    CHECK(leader.node().current_role() == raft::role::follower);
    CHECK(leader.node().current_configuration().find(self) == nullptr);

    const auto next = c.elect_leader(); // the other two; the removed node never starts an election
    CHECK(c.replicas.at(next.leader).node().id() != self);
    CHECK(c.replicas.at(next.leader).node().current_configuration().find(self) == nullptr);
}
