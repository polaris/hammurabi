#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_tostring.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/overloaded.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <sim/client.h>
#include <sim/client_packet.h>
#include <sim/cluster.h>
#include <sim/history.h>
#include <sim/invariant_checker.h>
#include <sim/linearizability.h>
#include <sim/network.h>
#include <sim/random.h>
#include <sim/sim_string_makers.h> // IWYU pragma: keep
#include <sim/types.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace {

struct test_packet {
    std::uint32_t from = 0;
    std::uint32_t to = 0;
    std::uint32_t id = 0;
    bool operator==(const test_packet&) const = default;
};

// The number in environment variable name, if it is set.
std::optional<std::uint64_t> number_from_environment(const char* name) {
    const char* env = std::getenv(name);
    if (env == nullptr) {
        return std::nullopt;
    }
    const std::string_view text{env};
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        throw std::invalid_argument(std::format("{} is not a number: '{}'", name, text));
    }
    return value;
}

// HAMMURABI_SEED=<n> replays a single seed; HAMMURABI_SEEDS=<n> runs seeds 1…n (a long run, step 9.3);
// otherwise seeds 1…count.
std::vector<std::uint64_t> chaos_seeds(std::uint64_t count = 50) {
    if (const auto seed = number_from_environment("HAMMURABI_SEED")) {
        return {*seed};
    }
    const auto last = number_from_environment("HAMMURABI_SEEDS").value_or(count);
    return std::views::iota(std::uint64_t{1}, last + 1) | std::ranges::to<std::vector>();
}

// The options of a chaos run, from its seed:
// - snapshot_every: 0 for one seed in four, so the path without snapshots keeps running;
//   otherwise 5 to 50, so most runs compact their logs and send snapshots.
// - max_append_bytes: 100 instead of 1300 for half the seeds. The states of these tests are
//   small; only so do their snapshots go in several pieces. Entries go in small batches too.
// From a generator of their own: the faults of a seed stay what they were before step 10.4.
hammurabi::sim::cluster_options chaos_options(std::uint64_t seed) {
    std::mt19937_64 rng{seed ^ 0xD1B54A32D192ED03};
    hammurabi::sim::cluster_options options;
    if (rng() % 4 != 0) {
        options.snapshot_every = hammurabi::sim::random_between(rng, 5, 50);
    }
    if (rng() % 2 == 0) {
        options.max_append_bytes = 100;
    }
    return options;
}

// A new fault configuration for one epoch: maybe a partition, plus some loss, duplication and delay. ids are the
// nodes of the cluster (cluster::node_ids), which change when members do.
void apply_random_faults(hammurabi::sim::network<hammurabi::raft::envelope>& net, std::mt19937_64& rng,
                         const std::vector<hammurabi::raft::node_id>& ids) {
    using namespace hammurabi::sim;
    using hammurabi::raft::node_id;

    net.heal();
    const auto layout = rng() % 3;
    if (layout == 1) {
        // Random 2-way split: a coin flip per node. Not std::shuffle, whose result differs between standard libraries.
        std::set<node_id> side;
        for (const auto id : ids) {
            if (rng() % 2 == 0) {
                side.insert(id);
            }
        }
        net.partition({side}); // the nodes not in side form the other half
    } else if (layout == 2) {
        net.isolate(ids[random_between(rng, 0, ids.size() - 1)]);
    } // layout == 0: no partition, so leaders can get elected before the next fault

    net.set_loss(static_cast<int>(random_between(rng, 0, 200)));
    net.set_duplication(static_cast<int>(random_between(rng, 0, 100)));
    net.set_delay(1, random_between(rng, 1, 5)); // well below the election timeout of 15 ticks
}

// Loss, duplication and delay between clients and nodes, and sometimes one node unreachable for every client.
void apply_random_client_faults(hammurabi::sim::network<hammurabi::sim::client_packet>& net, std::mt19937_64& rng,
                                const std::vector<hammurabi::raft::node_id>& ids) {
    using namespace hammurabi::sim;

    net.heal();
    if (rng() % 4 == 0) {
        net.isolate(endpoint::node(ids[random_between(rng, 0, ids.size() - 1)]));
    }
    net.set_loss(static_cast<int>(random_between(rng, 0, 200)));
    net.set_duplication(static_cast<int>(random_between(rng, 0, 200)));
    net.set_delay(1, random_between(rng, 1, 5));
}

// Sometimes crashes a node or restarts a crashed one. At most a minority of the nodes is down at any time, so the
// others can still elect a leader and commit. With members changing, that is a minority of ids, which may hold a
// node not yet added or one removed: the voters' majority may be down for a while, until a restart.
void apply_random_crashes(hammurabi::sim::cluster& c, std::mt19937_64& rng,
                          const std::vector<hammurabi::raft::node_id>& ids) {
    using hammurabi::raft::node_id;
    using hammurabi::sim::random_between;

    std::vector<node_id> up;
    std::vector<node_id> down;
    for (const auto id : ids) {
        (c.is_up(id) ? up : down).push_back(id);
    }
    const auto roll = rng() % 4;
    if (roll == 0 && !down.empty()) {
        c.restart(down[random_between(rng, 0, down.size() - 1)]);
    } else if (roll == 1 && down.size() < (ids.size() - 1) / 2) {
        c.crash(up[random_between(rng, 0, up.size() - 1)]);
    }
}

// Every node that is down, except those stopped for good.
void restart_all(hammurabi::sim::cluster& c) {
    for (const auto id : c.node_ids()) {
        if (!c.is_up(id)) {
            c.restart(id);
        }
    }
}

// Heal everything: partitions, loss, duplication and delay.
template<typename Packet>
void calm(hammurabi::sim::network<Packet>& net) {
    net.heal();
    net.set_loss(0);
    net.set_duplication(0);
    net.set_delay(1, 1);
}

// The operations on one key, one per line: what a failed linearizability check needs to show.
std::string operations_on(const std::vector<hammurabi::sim::recorded_op>& ops, const std::string& key) {
    std::string result;
    for (const auto& op : ops) {
        const bool on_key = std::visit(hammurabi::overloaded{
                                           [](const hammurabi::kv::register_client&) { return false; },
                                           [&key](const auto& o) { return o.key == key; },
                                       },
                                       op.op);
        if (on_key) {
            result += std::format("{}\n", op);
        }
    }
    return result;
}

// Adds clients and runs until all of them are done and every node has caught up. Then all state machines must be
// equal, and every client must have recorded all its operations.
std::vector<hammurabi::sim::recorded_op> run_clients(hammurabi::sim::cluster& c, std::size_t count,
                                                     const hammurabi::sim::client_config& cfg = {}) {
    for (std::size_t i = 0; i < count; ++i) {
        c.add_client(cfg);
    }
    const bool done = c.run_until([&c]() -> bool { return c.clients_done(); }, 5000);
    UNSCOPED_INFO(c.describe() << c.history());
    REQUIRE(done);
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 200));
    CHECK(c.machines_agree());
    auto ops = c.operations();
    CHECK(ops.size() == count * cfg.operations);
    return ops;
}

// Every operation got an answer, after it was called.
void check_all_completed(const std::vector<hammurabi::sim::recorded_op>& ops) {
    for (const auto& op : ops) {
        CAPTURE(op);
        CHECK(op.result.has_value());
        CHECK(op.call <= op.ret);
    }
}

hammurabi::raft::node_id require_leader(const hammurabi::sim::cluster& c) {
    if (const auto l = c.leader()) {
        return *l;
    }
    FAIL("no leader");
    return {}; // unreachable: FAIL throws, but the compiler can't see that either
}

// Everyone has caught up with a stable leader, and the leader's configuration holds exactly these members, all of
// them voters: every change went through, and every node added was promoted.
bool configured(const hammurabi::sim::cluster& c, const std::vector<hammurabi::raft::node_id>& members) {
    const auto l = c.leader();
    return l && c.caught_up() && c.node(*l).current_configuration() == hammurabi::sim::voters(members);
}

// How many voters the leader's configuration has; 0 without a leader.
std::size_t leader_voters(const hammurabi::sim::cluster& c) {
    const auto l = c.leader();
    return l ? c.node(*l).current_configuration().voter_count() : 0;
}

// One change, as cluster.sh add and remove make it: start a node and add it, or remove a member. Keeps one to five
// members: removing the leader of two is where rule 8 matters. Like an impatient operator, it does not wait until a
// node it added is a voter, so its changes overlap with promotions (rule 2). But it removes nobody while the leader's
// configuration has fewer than two voters: removing the last one is refused. Returns whether it made a change.
// members is what the configuration holds once the admin is done.
bool change_random_member(hammurabi::sim::cluster& c, std::mt19937_64& rng,
                          std::vector<hammurabi::raft::node_id>& members) {
    if (members.size() <= 1 || (members.size() < 5 && rng() % 2 == 0)) {
        const auto id = c.start_node();
        c.add_member(id);
        members.push_back(id); // a new id is the highest: members stays sorted
        return true;
    }
    if (leader_voters(c) < 2) {
        return false; // the learners do not count yet
    }
    const auto gone =
        members.begin() + static_cast<std::ptrdiff_t>(hammurabi::sim::random_between(rng, 0, members.size() - 1));
    c.remove_member(*gone); // the leader too, sometimes (rule 5)
    members.erase(gone);
    return true;
}

} // namespace

template<>
struct Catch::StringMaker<test_packet> {
    static std::string convert(const test_packet& packet) {
        return std::format("{}→{} #{}", packet.from, packet.to, packet.id);
    }
};

TEST_CASE("election within 300 ticks for 1/3/5/7 nodes", "[sim]") {
    using namespace hammurabi::sim;

    auto size = GENERATE(as<std::size_t>{}, 1, 3, 5, 7);
    CAPTURE(size);
    cluster c{size, 42};
    const bool elected = c.run_until([&c]() -> bool { return c.leader() != std::nullopt; }, 300);
    UNSCOPED_INFO(c.history());
    REQUIRE(elected);
}

TEST_CASE("same seed → same leader at the same tick", "[sim]") {
    using namespace hammurabi::sim;

    auto seed = GENERATE(as<std::uint64_t>{}, 42, 67, 123);
    CAPTURE(seed);

    cluster a{3, seed};
    const auto a_elected = a.run_until([&a]() -> bool { return a.leader() != std::nullopt; }, 300);
    UNSCOPED_INFO(a.history());
    REQUIRE(a_elected);

    cluster b{3, seed};
    const auto b_elected = b.run_until([&b]() -> bool { return b.leader() != std::nullopt; }, 300);
    UNSCOPED_INFO(b.history());
    REQUIRE(b_elected);

    UNSCOPED_INFO("a:\n" << a.history());
    UNSCOPED_INFO("b:\n" << b.history());
    CHECK(a.now() == b.now());

    UNSCOPED_INFO("a:\n" << a.history());
    UNSCOPED_INFO("b:\n" << b.history());
    CHECK(a.leader() == b.leader());
}

TEST_CASE("partition: packets only flow inside a group", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.partition({{1, 2}}); // {1, 2} | everyone else

    net.send({.from = 1, .to = 2}, 0);
    net.send({.from = 3, .to = 4}, 0);
    net.send({.from = 1, .to = 3}, 0);

    const auto delivered = net.deliver(1);
    CHECK(delivered == std::vector<test_packet>{{.from = 1, .to = 2}, {.from = 3, .to = 4}});
}

TEST_CASE("isolate: cuts nodes off from everyone", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.isolate(1);
    net.isolate(2);

    net.send({.from = 1, .to = 2}, 0);
    net.send({.from = 2, .to = 4}, 0);
    net.send({.from = 3, .to = 4}, 0);
    net.send({.from = 3, .to = 1}, 0);

    const auto delivered = net.deliver(1);
    CHECK(delivered == std::vector<test_packet>{{.from = 3, .to = 4}});
}

TEST_CASE("partition: a packet in flight when it starts still arrives", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_delay(5, 5);
    net.send({.from = 1, .to = 3}, 0);
    net.partition({{1}});

    const auto delivered = net.deliver(5);
    CHECK(delivered == std::vector<test_packet>{{.from = 1, .to = 3}});
}

TEST_CASE("partition: a packet sent during it is lost, even if healed before arrival", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_delay(5, 5);
    net.partition({{1}});
    net.send({.from = 1, .to = 3}, 0);
    net.heal();

    const auto delivered = net.deliver(5);
    CHECK(delivered == std::vector<test_packet>{});
}

TEST_CASE("heal: reconnects everyone", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.partition({{1}});

    net.send({.from = 1, .to = 3}, 0);
    CHECK(net.deliver(1) == std::vector<test_packet>{});

    net.heal();

    net.send({.from = 1, .to = 3}, 1);
    CHECK(net.deliver(2) == std::vector<test_packet>{{.from = 1, .to = 3}});
}

TEST_CASE("isolate: works on top of a partition", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.partition({{1, 2}}); // {1, 2} | {3, 4, 5}
    net.isolate(1);          // out of an explicit group
    net.isolate(3);          // out of the implicit group: {2} | {1} | {3} | {4, 5}

    net.send({.from = 1, .to = 2}, 0);
    net.send({.from = 3, .to = 4}, 0);
    net.send({.from = 1, .to = 3}, 0);
    net.send({.from = 4, .to = 5}, 0);

    const auto delivered = net.deliver(1);
    CHECK(delivered == std::vector<test_packet>{{.from = 4, .to = 5}});
}

TEST_CASE("partition: replaces the previous layout", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.partition({{1}});
    net.partition({{2}});

    net.send({.from = 1, .to = 2}, 0);
    net.send({.from = 3, .to = 1}, 0);

    const auto delivered = net.deliver(1);
    CHECK(delivered == std::vector<test_packet>{{.from = 3, .to = 1}});
}

TEST_CASE("invariant_checker: a second leader in the same term throws", "[sim]") {
    using namespace hammurabi::sim;

    invariant_checker check;
    check.observe_leader(1, 5, {}, 100);
    check.observe_leader(1, 5, {}, 101); // same leader again: fine
    CHECK_THROWS_AS(check.observe_leader(3, 5, {}, 250), invariant_violation);
}

namespace {

// A log with one entry per term; the data byte tells entries of the same term apart.
std::vector<hammurabi::raft::log_entry> make_log(std::initializer_list<hammurabi::raft::term_t> terms,
                                                 std::byte data = std::byte{0}) {
    std::vector<hammurabi::raft::log_entry> log;
    for (const auto term : terms) {
        log.push_back({.term = term, .data = {data}});
    }
    return log;
}

} // namespace

TEST_CASE("invariant_checker: log matching accepts logs that differ only above the anchor", "[sim]") {
    using namespace hammurabi::sim;

    const auto equal = make_log({1, 1, 2});
    const auto longer = make_log({1, 1, 2, 2, 3});
    const auto diverged = make_log({1, 1, 3, 3});
    const auto other_terms = make_log({2, 2}, std::byte{1});

    const auto check = [](const auto& a, const auto& b) {
        invariant_checker::check_log_matching(1, {.entries = a}, 2, {.entries = b});
    };
    CHECK_NOTHROW(check(equal, equal));
    CHECK_NOTHROW(check(equal, longer));      // a follower that lags behind
    CHECK_NOTHROW(check(longer, diverged));   // uncommitted tail from term 3
    CHECK_NOTHROW(check(equal, other_terms)); // no common (index, term) pair
    CHECK_NOTHROW(check(std::vector<hammurabi::raft::log_entry>{}, equal));
}

TEST_CASE("invariant_checker: log matching catches a differing prefix", "[sim]") {
    using namespace hammurabi::sim;

    auto a = make_log({1, 1, 2});
    auto b = a;

    SECTION("an earlier entry differs") {
        b[1].data = {std::byte{1}};
    }
    SECTION("the anchor itself differs") {
        b[2].data = {std::byte{1}};
    }
    SECTION("the only common pair is at index 1") {
        a = make_log({1, 2});
        b = make_log({1, 3}, std::byte{1});
    }
    SECTION("the shorter log is the second one") {
        a = make_log({1, 1, 2, 2});
        b[0].data = {std::byte{1}};
    }
    CHECK_THROWS_AS(invariant_checker::check_log_matching(1, {.entries = a}, 2, {.entries = b}), invariant_violation);
}

TEST_CASE("invariant_checker: log matching compares only the indexes both logs still hold", "[sim][snapshot]") {
    using namespace hammurabi::sim;

    const auto whole = make_log({1, 1, 2, 2});
    // The same log, compacted up to index 2: indexes 3 and 4 are left.
    const std::span<const hammurabi::raft::log_entry> rest{whole.begin() + 2, whole.end()};
    const log_view compacted{.snapshot_index = 2, .snapshot_term = 1, .entries = rest};

    CHECK_NOTHROW(invariant_checker::check_log_matching(1, compacted, 2, {.entries = whole}));
    CHECK_NOTHROW(invariant_checker::check_log_matching(1, compacted, 2, compacted));
    // Index 1 differs, but the compacted log no longer holds it: nothing left to compare there.
    auto other_start = whole;
    other_start[0].data = {std::byte{1}};
    CHECK_NOTHROW(invariant_checker::check_log_matching(1, compacted, 2, {.entries = other_start}));
    // A log that ends before the snapshot does: no index in common.
    CHECK_NOTHROW(invariant_checker::check_log_matching(1, compacted, 2, {.entries = make_log({1})}));

    auto other_rest = whole;
    other_rest[2].data = {std::byte{1}}; // index 3 differs, and both logs hold it; index 4 is the anchor
    CHECK_THROWS_AS(invariant_checker::check_log_matching(1, compacted, 2, {.entries = other_rest}),
                    invariant_violation);
}

TEST_CASE("invariant_checker: consecutive configurations in a log differ in at most one voter", "[sim][membership]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::configuration;
    using hammurabi::raft::entry_kind;
    using hammurabi::raft::log_entry;

    const auto entry_of = [](const configuration& config, hammurabi::raft::term_t term) {
        return log_entry{.term = term, .kind = entry_kind::configuration, .data = hammurabi::raft::encode(config)};
    };
    const auto three = voters({1, 2, 3});
    auto learner = voters({1, 2, 3, 4});
    learner.members.back().voter = false;
    const std::vector<log_entry> log{
        entry_of(learner, 1), entry_of(voters({1, 2, 3, 4}), 1), {.term = 1}, entry_of(voters({2, 3, 4}), 1)};

    invariant_checker check;
    // Snapshot {1, 2, 3}, then a learner, its promotion, a command, and a removal: one voter at a time.
    CHECK_NOTHROW(check.check_configurations(1, {.snapshot_config = &three, .entries = log}));

    // The logs below hold other entries at the same indexes, so they carry term 2: an entry with the same index and
    // term counts as checked already, by Log Matching.
    SECTION("two voters at once are caught, right after the snapshot too") {
        const std::vector<log_entry> jump{entry_of(voters({1, 2, 3, 4, 5}), 2)};
        CHECK_THROWS_AS(check.check_configurations(2, {.snapshot_config = &three, .entries = jump}),
                        invariant_violation);
    }
    SECTION("a node that joined has nothing to compare its first configuration with") {
        const configuration none;
        const std::vector<log_entry> joined{entry_of(voters({1, 2, 3, 4, 5}), 2)};
        CHECK_NOTHROW(check.check_configurations(4, {.snapshot_config = &none, .entries = joined}));
        const std::vector<log_entry> jump{entry_of(voters({1, 2, 3, 4, 5}), 2), entry_of(voters({1, 2}), 2)};
        CHECK_THROWS_AS(check.check_configurations(5, {.snapshot_config = &none, .entries = jump}),
                        invariant_violation); // the second one is compared with the first
    }
}

TEST_CASE("invariant_checker: the same index handed out twice must be the same entry", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::log_entry;

    invariant_checker check;
    check.observe_committed(1, {{1, log_entry{.term = 1}}, {2, log_entry{.term = 1, .data = {std::byte{7}}}}});
    check.observe_committed(2, {{1, log_entry{.term = 1}}}); // another node, same entry: fine
    CHECK_THROWS_AS(check.observe_committed(3, {{2, log_entry{.term = 1, .data = {std::byte{8}}}}}),
                    invariant_violation);
}

TEST_CASE("invariant_checker: a new leader must hold every committed entry", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::log_entry;

    invariant_checker check;
    const auto log = make_log({1, 1, 2});
    check.observe_committed(1, {{1, log[0]}, {2, log[1]}});

    CHECK_NOTHROW(check.observe_leader(1, 3, {.entries = log}, 100));
    // Index 2 missing, then index 2 different.
    CHECK_THROWS_AS(check.observe_leader(2, 4, {.entries = make_log({1})}, 200), invariant_violation);
    CHECK_THROWS_AS(check.observe_leader(3, 5, {.entries = make_log({1, 1}, std::byte{1})}, 300), invariant_violation);
}

TEST_CASE("invariant_checker: a new leader's snapshot counts for the indexes it covers", "[sim][snapshot]") {
    using namespace hammurabi::sim;

    invariant_checker check;
    const auto log = make_log({1, 1, 2});
    check.observe_committed(1, {{1, log[0]}, {2, log[1]}, {3, log[2]}});
    const std::span<const hammurabi::raft::log_entry> after_2{log.begin() + 2, log.end()};

    // Compacted up to index 2, of term 1: the entries below are gone, index 2 is checked by its term.
    CHECK_NOTHROW(check.observe_leader(1, 3, {.snapshot_index = 2, .snapshot_term = 1, .entries = after_2}, 100));
    CHECK_NOTHROW(check.observe_leader(2, 4, {.snapshot_index = 3, .snapshot_term = 2}, 200));
    // A snapshot of another term at a committed index.
    CHECK_THROWS_AS(check.observe_leader(3, 5, {.snapshot_index = 3, .snapshot_term = 1}, 300), invariant_violation);
    // A snapshot whose log ends before the last committed index.
    CHECK_THROWS_AS(check.observe_leader(1, 6, {.snapshot_index = 2, .snapshot_term = 1}, 400), invariant_violation);
}

TEST_CASE("invariant_checker: leader completeness is checked only when a term's leader is first seen", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::log_entry;

    invariant_checker check;
    check.observe_leader(1, 3, {}, 100);
    check.observe_committed(1, {{1, log_entry{.term = 3}}});
    // Same leader, same term: not rechecked, so the empty log passes. Checking every step would cost O(committed).
    CHECK_NOTHROW(check.observe_leader(1, 3, {}, 101));
}

TEST_CASE("cluster: an isolated leader is replaced, and steps down after heal", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::role;

    cluster c{5, 42};
    REQUIRE(c.run_until([&c]() -> bool { return c.leader() != std::nullopt; }, 300));
    const auto old_leader = require_leader(c);
    const auto old_term = c.node(old_leader).current_term();

    // Phase 1: isolate → the others elect a new leader in a higher term
    c.net().isolate(old_leader);
    REQUIRE(c.run_until([&]() -> bool { return c.leader() && c.leader() != old_leader; }, 500));
    CHECK(c.node(require_leader(c)).current_term() > old_term);
    CHECK(c.node(old_leader).current_role() == role::leader); // still thinks it leads!

    // Phase 2: heal → the old leader hears the higher term and steps down
    c.net().heal();
    REQUIRE(c.run_until([&]() -> bool { return c.node(old_leader).current_role() != role::leader; }, 500));
}

TEST_CASE("cluster: in a 2/3 split only the majority elects a leader", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::role;

    cluster c{5, 42};
    c.net().partition({{1, 2}}); // {1, 2} | {3, 4, 5}, before any election
    c.run_for(1000);
    REQUIRE(c.leader());
    CHECK(require_leader(c) >= 3); // the leader is on the majority side
    CHECK(c.node(1).current_role() != role::leader);
    CHECK(c.node(2).current_role() != role::leader);
}

TEST_CASE("loss: 1000 drops everything", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_loss(1000);

    for (int i = 0; i < 100; ++i) {
        net.send({.from = 1, .to = 2}, 0);
    }

    const auto delivered = net.deliver(1);
    CHECK(delivered.empty());
}

TEST_CASE("loss: 500 drops about half", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_loss(500);

    for (int i = 0; i < 1000; ++i) {
        net.send({.from = 1, .to = 2}, 0);
    }

    const auto delivered = net.deliver(1);
    CHECK(delivered.size() >= 400);
    CHECK(delivered.size() <= 600);
}

TEST_CASE("duplication: 1000 doubles everything", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_duplication(1000);

    for (int i = 0; i < 10; ++i) {
        net.send({.from = 1, .to = 2}, 0);
    }

    const auto delivered = net.deliver(1);
    CHECK(delivered.size() == 20);
}

TEST_CASE("delay: within the range", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_delay(3, 7);

    for (int i = 0; i < 100; ++i) {
        net.send({.from = 1, .to = 2}, 0);
    }

    {
        const auto delivered = net.deliver(2);
        CHECK(delivered.empty());
    }
    {
        const auto delivered = net.deliver(7);
        CHECK(delivered.size() == 100);
    }
}

TEST_CASE("delay: reorders", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> net{42};
    net.set_delay(1, 10);

    for (int i = 0; i < 100; ++i) {
        net.send({.from = 1, .to = 2, .id = static_cast<std::uint32_t>(i)}, 0);
    }

    const auto delivered = net.deliver(10);
    CHECK_FALSE(std::ranges::is_sorted(delivered, {}, &test_packet::id));
}

TEST_CASE("same seed → same delivery", "[sim]") {
    using namespace hammurabi::sim;

    network<test_packet> a{42};
    a.set_delay(2, 5);
    a.set_loss(250);
    a.set_duplication(250);

    network<test_packet> b{42};
    b.set_delay(2, 5);
    b.set_loss(250);
    b.set_duplication(250);

    for (int i = 0; i < 100; ++i) {
        const test_packet p{.from = 1, .to = 2, .id = static_cast<std::uint32_t>(i)};
        a.send(p, 0);
        b.send(p, 0);
    }
    const auto a_delivered = a.deliver(5);
    const auto b_delivered = b.deliver(5);
    CHECK_FALSE(a_delivered.empty());
    CHECK(a_delivered == b_delivered);
}

TEST_CASE("cluster: chaos, then heal → a stable leader", "[sim][chaos]") {
    using namespace hammurabi::sim;

    constexpr std::size_t size = 5;
    constexpr tick_t chaos_ticks = 5000;

    const auto seed = GENERATE(from_range(chaos_seeds()));
    const auto options = chaos_options(seed);
    CAPTURE(seed, options.snapshot_every, options.max_append_bytes);

    cluster c{size, seed, options};
    // Not seeded with seed itself: the cluster's seeder would then produce the same stream.
    std::mt19937_64 chaos{seed ^ 0x9E3779B97F4A7C15};

    while (c.now() < chaos_ticks) {
        apply_random_faults(c.net(), chaos, c.node_ids());
        apply_random_crashes(c, chaos, c.node_ids());
        // Epochs, not single ticks: a fault must last long enough for elections to happen.
        c.run_for(std::min(random_between(chaos, 50, 300), chaos_ticks - c.now()));
    }

    calm(c.net());
    restart_all(c);
    const bool stable = c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 500);
    UNSCOPED_INFO(c.describe() << c.history());
    REQUIRE(stable);
}

TEST_CASE("cluster: chaos with proposals keeps every safety invariant", "[sim][chaos]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::role;

    constexpr std::size_t size = 5;
    constexpr tick_t chaos_ticks = 5000;

    // Fewer seeds than the election chaos test, to keep the suite fast: with Log Matching checked after every step, a
    // seed takes about 0.3 s in a Debug build and 0.9 s with sanitizers. HAMMURABI_SEEDS runs more (step 9.3).
    const auto seed = GENERATE(from_range(chaos_seeds(20)));
    const auto options = chaos_options(seed);
    CAPTURE(seed, options.snapshot_every, options.max_append_bytes);

    cluster c{size, seed, options};
    std::mt19937_64 chaos{seed ^ 0x9E3779B97F4A7C15};
    // Every command is distinct, so two entries of the same term at the same index differ if Raft mixes them up.
    std::uint64_t next_key = 0;

    // The cluster checks the invariants after every step and throws on a violation, with the history attached.
    while (c.now() < chaos_ticks) {
        apply_random_faults(c.net(), chaos, c.node_ids());
        apply_random_crashes(c, chaos, c.node_ids());
        const auto epoch_end = std::min(c.now() + random_between(chaos, 50, 300), chaos_ticks);
        while (c.now() < epoch_end) {
            // Every node in the leader role, so stale leaders in a minority also append entries that must be
            // overwritten later. One proposal per leader every 50 ticks or so leaves 50 to 120 commands in the final
            // log, and keeps the logs short enough to check Log Matching after every step.
            for (hammurabi::raft::node_id id = 1; id <= size; ++id) {
                if (c.is_up(id) && c.node(id).current_role() == role::leader && random_between(chaos, 0, 49) == 0) {
                    // A put on a key never used before, so its entry is unlike any other. Its session was never
                    // registered: every state machine answers session_expired, and only the entry matters here. A
                    // get without a session would not do, because ReadIndex answers it without a log entry.
                    const hammurabi::kv::put op{.key = std::to_string(next_key++), .value = ""};
                    c.submit(id, hammurabi::kv::request{.client_id = 1, .sequence = 1, .op = op});
                }
            }
            c.step();
        }
    }

    calm(c.net());
    restart_all(c);
    const bool stable = c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 500);
    UNSCOPED_INFO(c.describe() << c.history());
    REQUIRE(stable);
    // Commands, not only no-ops, were committed. This test once went on passing with no-ops alone, after step 8.2
    // had turned the gets it submitted into ReadIndex reads. The checker counts them: with snapshots, the log itself
    // may hold none of them any more.
    CHECK(c.checker().committed_count(hammurabi::raft::entry_kind::command) > 0);
}

TEST_CASE("cluster: three clients without faults complete every operation", "[sim]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(10)));
    CAPTURE(seed);

    cluster c{3, seed};
    check_all_completed(run_clients(c, 3));
}

TEST_CASE("cluster: clients retry through a lossy, duplicating client network", "[sim]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(10)));
    CAPTURE(seed);

    cluster c{3, seed};
    // Only the client network: Raft itself runs undisturbed, so every request eventually gets through.
    c.client_net().set_loss(100);
    c.client_net().set_duplication(200);
    c.client_net().set_delay(1, 3);
    check_all_completed(run_clients(c, 3));
}

TEST_CASE("cluster: the same seed gives the same recorded history", "[sim]") {
    using namespace hammurabi::sim;

    const auto run = [] {
        cluster c{3, 7};
        c.client_net().set_loss(100);
        c.client_net().set_duplication(200);
        c.client_net().set_delay(1, 3);
        return run_clients(c, 2);
    };
    const auto first = run();
    CHECK_FALSE(first.empty());
    CHECK(first == run());
}

TEST_CASE("cluster: under chaos, the clients' history stays linearizable", "[sim][chaos]") {
    using namespace hammurabi::sim;

    constexpr std::size_t size = 5;
    constexpr tick_t chaos_ticks = 3000;

    const auto seed = GENERATE(from_range(chaos_seeds(20)));
    const auto options = chaos_options(seed);
    CAPTURE(seed, options.snapshot_every, options.max_append_bytes);

    cluster c{size, seed, options};
    std::mt19937_64 chaos{seed ^ 0x9E3779B97F4A7C15};
    // The think time spreads each client's operations over the whole chaos phase. Clients give up sooner than by
    // default, so faults leave operations with unknown outcomes, which the checker must handle. Two keys and 100
    // operations keep the history per key at a few dozen operations, so the check stays fast.
    const client_config cfg{.retry_after = 20, .give_up_after = 150, .max_think = 150, .operations = 25, .keys = 2};
    for (int i = 0; i < 4; ++i) {
        c.add_client(cfg);
    }

    while (c.now() < chaos_ticks) {
        apply_random_faults(c.net(), chaos, c.node_ids());
        apply_random_client_faults(c.client_net(), chaos, c.node_ids());
        apply_random_crashes(c, chaos, c.node_ids());
        c.run_for(std::min(random_between(chaos, 50, 300), chaos_ticks - c.now()));
    }

    calm(c.net());
    calm(c.client_net());
    restart_all(c);
    const bool done = c.run_until([&c]() -> bool { return c.clients_done(); }, 10'000);
    UNSCOPED_INFO(c.describe() << c.history());
    REQUIRE(done);

    const auto ops = c.operations();
    const auto bad = non_linearizable_key(ops);
    if (bad) {
        UNSCOPED_INFO("not linearizable on key " << *bad << ":\n" << operations_on(ops, *bad));
    }
    CHECK_FALSE(bad.has_value());
}

TEST_CASE("cluster: a restarted follower catches up", "[sim]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    REQUIRE(c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 300));
    const auto leader = require_leader(c);
    const hammurabi::raft::node_id follower = leader % 3 + 1;

    run_clients(c, 1); // some data the follower has in its own log already
    c.crash(follower);
    c.add_client({});
    REQUIRE(c.run_until([&c]() -> bool { return c.clients_done(); }, 5000)); // two of three nodes still commit

    c.restart(follower);
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 500));
    CHECK(c.machines_agree()); // rebuilt by replaying the log from index 1
    CHECK(c.node(follower).log().size() == c.node(require_leader(c)).log().size());
}

TEST_CASE("cluster: a restarted leader is replaced, and rejoins as a follower", "[sim]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::role;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    run_clients(c, 1);
    const auto old_leader = require_leader(c);

    c.crash(old_leader);
    REQUIRE(c.run_until([&]() -> bool { return c.leader().has_value(); }, 500));
    c.restart(old_leader);
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 500));
    CHECK(c.node(old_leader).current_role() == role::follower);
    CHECK(c.machines_agree());
}

TEST_CASE("cluster: after all nodes restart, the committed data is still there", "[sim]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    run_clients(c, 2);
    const auto before = c.machine(1); // a copy: the replica it belongs to is destroyed next

    for (hammurabi::raft::node_id id = 1; id <= 3; ++id) {
        c.crash(id);
    }
    restart_all(c);
    // Commit index and state machines start from zero; a new leader commits its no-op, and everyone replays.
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 500));
    CHECK(c.machine(1) == before); // data and sessions
    CHECK(c.machines_agree());
}

TEST_CASE("cluster: a follower that missed compacted entries catches up through InstallSnapshot", "[sim][snapshot]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed, {.snapshot_every = 5}};
    REQUIRE(c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 300));
    const hammurabi::raft::node_id follower = require_leader(c) % 3 + 1;

    run_clients(c, 1);
    const auto follower_last = c.node(follower).last_log_index();
    c.crash(follower);
    c.add_client({});
    REQUIRE(c.run_until([&c]() -> bool { return c.clients_done(); }, 5000)); // two of three nodes still commit
    // The leader no longer holds the entry the follower needs next: only its snapshot can bring it up to date.
    REQUIRE(c.node(require_leader(c)).snapshot_index() > follower_last);

    c.restart(follower);
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 500));
    CHECK(c.machines_agree());
}

TEST_CASE("cluster: after all nodes restart from their snapshots, the committed data is still there",
          "[sim][snapshot]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed, {.snapshot_every = 5}};
    run_clients(c, 2);
    const auto before = c.machine(1);

    for (hammurabi::raft::node_id id = 1; id <= 3; ++id) {
        REQUIRE(c.node(id).snapshot_index() > 0);
        c.crash(id);
    }
    restart_all(c);
    // Each state machine starts from its snapshot and replays the entries after it, once a new leader commits.
    REQUIRE(c.run_until([&c]() -> bool { return c.caught_up(); }, 500));
    CHECK(c.machine(1) == before);
    CHECK(c.machines_agree());
}

TEST_CASE("cluster: a node started later is added, catches up through a snapshot and becomes a voter",
          "[sim][membership]") {
    using namespace hammurabi::sim;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed, {.snapshot_every = 5}};
    run_clients(c, 1); // the leader has compacted its log: the new node can only start from the snapshot
    const auto added = c.start_node();
    CHECK(added == 4);
    c.add_member(added);
    // ok comes once node 4 is in a committed configuration, as a learner; the leader promotes it when it has caught
    // up (rule 4).
    REQUIRE(c.run_until([&c]() -> bool { return c.admin_done(); }, 500));
    REQUIRE(c.run_until([&c]() -> bool { return configured(c, {1, 2, 3, 4}); }, 500));
    CHECK(c.node(added).snapshot_index() > 0);
    CHECK(c.machines_agree());

    c.add_client({});
    REQUIRE(c.run_until([&c]() -> bool { return c.clients_done(); }, 5000)); // now four voters commit
    check_all_completed(c.operations());
}

TEST_CASE("cluster: a removed follower is stopped, and the others go on", "[sim][membership]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::node_id;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    REQUIRE(c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 300));
    const node_id follower = require_leader(c) % 3 + 1;
    c.remove_member(follower);
    REQUIRE(c.run_until([&c]() -> bool { return c.admin_done(); }, 500));
    c.stop_removed();
    CHECK_FALSE(c.is_up(follower));

    std::vector<node_id> rest{1, 2, 3};
    std::erase(rest, follower);
    CHECK(c.node_ids() == rest);
    check_all_completed(run_clients(c, 1)); // two voters of two commit
    CHECK(configured(c, rest));
}

TEST_CASE("cluster: a removed leader steps down, and the others elect a new one", "[sim][membership]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::node_id;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    REQUIRE(c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 300));
    const auto old_leader = require_leader(c);
    c.remove_member(old_leader);
    REQUIRE(c.run_until([&c]() -> bool { return c.admin_done(); }, 500));
    // Rule 5: it led until the removal was committed, then stepped down. The answer came after that.
    CHECK(c.node(old_leader).current_role() == hammurabi::raft::role::follower);

    c.stop_removed();
    std::vector<node_id> rest{1, 2, 3};
    std::erase(rest, old_leader);
    REQUIRE(c.run_until([&]() -> bool { return configured(c, rest); }, 500));
    CHECK(require_leader(c) != old_leader);
}

TEST_CASE("cluster: a removed node that missed its removal cannot depose the leader", "[sim][membership]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::node_id;

    const auto seed = GENERATE(from_range(chaos_seeds(5)));
    CAPTURE(seed);

    cluster c{3, seed};
    REQUIRE(c.run_until([&c]() -> bool { return c.has_stable_leader(); }, 300));
    const auto leader = require_leader(c);
    const node_id removed = leader % 3 + 1;
    c.net().isolate(removed); // it never hears of its removal, and the leader stops sending to it once it is out
    c.remove_member(removed);
    REQUIRE(c.run_until([&c]() -> bool { return c.admin_done(); }, 500));
    c.net().heal();

    // Not stopped: it times out again and again and asks for votes in ever higher terms. Rule 6: the leader and the
    // follower that hears from it ignore those requests, so nobody takes up the higher terms.
    const auto term = c.node(leader).current_term();
    c.run_for(500);
    CHECK(c.node(removed).current_term() > term);
    CHECK(require_leader(c) == leader);
    CHECK(c.node(leader).current_term() == term);
}

TEST_CASE("cluster: members change under chaos, and the history stays linearizable", "[sim][chaos][membership]") {
    using namespace hammurabi::sim;
    using hammurabi::raft::node_id;

    constexpr tick_t chaos_ticks = 3000;

    const auto seed = GENERATE(from_range(chaos_seeds(20)));
    auto options = chaos_options(seed);
    // A configuration entry must fit into one message, or propose_configuration refuses it and the admin gets
    // invalid_change. Five members with addresses like "n12" take 112 bytes: 13 for the entry, 4 for the count and
    // 19 per member. With 150, snapshots, which start with the configuration, still go in several pieces.
    options.max_append_bytes = std::max<std::size_t>(options.max_append_bytes, 150);
    CAPTURE(seed, options.snapshot_every, options.max_append_bytes);

    cluster c{3, seed, options};
    std::mt19937_64 chaos{seed ^ 0x9E3779B97F4A7C15};
    const client_config cfg{.retry_after = 20, .give_up_after = 150, .max_think = 150, .operations = 25, .keys = 2};
    for (int i = 0; i < 3; ++i) {
        c.add_client(cfg);
    }
    std::vector<node_id> members = c.node_ids(); // what the configuration holds once the admin is done
    std::size_t changes = 0;

    // The cluster checks every invariant after every step, the configurations in every log included.
    while (c.now() < chaos_ticks) {
        // A removed node runs on until the next epoch: long enough to miss its removal and ask for votes.
        c.stop_removed();
        apply_random_faults(c.net(), chaos, c.node_ids());
        apply_random_client_faults(c.client_net(), chaos, c.node_ids());
        apply_random_crashes(c, chaos, c.node_ids());
        const auto epoch_end = std::min(c.now() + random_between(chaos, 50, 300), chaos_ticks);
        while (c.now() < epoch_end) {
            // One change at a time, as an operator makes them: about every 100 ticks once the last one is done.
            if (c.admin_done() && random_between(chaos, 0, 99) == 0 && change_random_member(c, chaos, members)) {
                ++changes;
            }
            c.step();
        }
    }

    c.stop_removed();
    calm(c.net());
    calm(c.client_net());
    restart_all(c);
    const bool done = c.run_until([&c]() -> bool { return c.clients_done() && c.admin_done(); }, 10'000);
    UNSCOPED_INFO(c.describe() << c.history());
    REQUIRE(done);
    c.stop_removed();
    REQUIRE(c.run_until([&]() -> bool { return configured(c, members); }, 1000));
    CHECK(c.machines_agree());
    // Every change ended as a committed configuration entry at least; an added node's promotion is one more.
    CHECK(c.checker().committed_count(hammurabi::raft::entry_kind::configuration) >= changes);

    const auto ops = c.operations();
    const auto bad = non_linearizable_key(ops);
    if (bad) {
        UNSCOPED_INFO("not linearizable on key " << *bad << ":\n" << operations_on(ops, *bad));
    }
    CHECK_FALSE(bad.has_value());
}

namespace {

// Ticks n until its election timer fires, and returns the RequestVote it sends to peer.
hammurabi::raft::envelope campaign(hammurabi::raft::node& n, hammurabi::raft::node_id peer) {
    using hammurabi::raft::role;
    for (int i = 0; i < 100 && n.current_role() != role::candidate; ++i) {
        n.tick();
    }
    REQUIRE(n.current_role() == role::candidate);
    for (const auto& env : n.take_output().messages) {
        if (env.to == peer) {
            return env;
        }
    }
    FAIL("no RequestVote to " << peer);
    return {}; // unreachable: FAIL throws
}

// Hands env to n, and returns n's only answer.
hammurabi::raft::envelope answer_of(hammurabi::raft::node& n, const hammurabi::raft::envelope& env) {
    n.receive(env);
    auto out = n.take_output();
    REQUIRE(out.messages.size() == 1);
    return out.messages.front();
}

} // namespace

TEST_CASE("persistence: a node that forgets its vote lets two leaders win the same term", "[sim]") {
    // Example 1 of section 5.7, scripted message by message.
    using namespace hammurabi::raft;
    using hammurabi::sim::invariant_checker;
    using hammurabi::sim::invariant_violation;
    using hammurabi::sim::view_of;

    const std::vector<node_id> members{1, 2, 3}; // A, B, C
    const auto config_for = [&members](node_id self) {
        return config{.self = self, .bootstrap = hammurabi::sim::voters(members), .random_seed = self};
    };
    // All three are in term 4, so the next election is in term 5.
    const persistent_state term_4{
        .hard = {.term = 4, .voted_for = std::nullopt}, .snap = {.config = hammurabi::sim::voters(members)}, .log = {}};
    memory_storage a_disk{term_4};
    memory_storage b_disk{term_4};
    memory_storage c_disk{term_4};
    node b{config_for(2), &b_disk};
    node c{config_for(3), &c_disk};
    invariant_checker check;

    {
        // 1. A votes for B in term 5. With its own vote, B has a majority and leads term 5.
        node a{config_for(1), &a_disk};
        b.receive(answer_of(a, campaign(b, 1)));
        REQUIRE(b.current_role() == role::leader);
        REQUIRE(b.current_term() == 5);
        check.observe_leader(2, 5, view_of(b), 1);
    } // 2. A crashes.

    SECTION("A restarts from its disk: it remembers its vote and refuses C") {
        node a{config_for(1), &a_disk};
        c.receive(answer_of(a, campaign(c, 1)));
        CHECK(c.current_role() == role::candidate);
    }
    SECTION("A restarts with an empty disk: it votes again, and the checker sees two leaders in term 5") {
        memory_storage empty_disk;
        node a{config_for(1), &empty_disk};
        c.receive(answer_of(a, campaign(c, 1))); // 3. C asks A for a vote in term 5
        REQUIRE(c.current_role() == role::leader);
        REQUIRE(c.current_term() == 5);
        CHECK_THROWS_AS(check.observe_leader(3, 5, view_of(c), 2), invariant_violation);
    }
}
