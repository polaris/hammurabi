#include <catch2/catch_test_macros.hpp>
#include <hammurabi/kv/command.h>
#include <sim/history.h>
#include <sim/linearizability.h>
#include <sim/random.h>
#include <sim/sim_string_makers.h> // IWYU pragma: keep
#include <sim/types.h>

#include <cstdint>
#include <format>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// The checker alone, on hand-written histories. Ticks are in brackets: [call, ret].

namespace {

using namespace hammurabi;
using namespace hammurabi::sim;

const kv::result ok{.code = kv::status::ok, .value = std::nullopt};
const kv::result not_found{.code = kv::status::not_found, .value = std::nullopt};

kv::result value(std::string v) {
    return {.code = kv::status::ok, .value = std::move(v)};
}

kv::result cas_failed(std::optional<std::string> current) {
    return {.code = kv::status::cas_failed, .value = std::move(current)};
}

recorded_op done(std::uint32_t client, kv::operation op, kv::result result, tick_t call, tick_t ret) {
    return {.client = client, .op = std::move(op), .result = std::move(result), .call = call, .ret = ret};
}

recorded_op unknown(std::uint32_t client, kv::operation op, tick_t call) {
    return {.client = client, .op = std::move(op), .result = std::nullopt, .call = call, .ret = never};
}

kv::put put(std::string key, std::string v) {
    return {.key = std::move(key), .value = std::move(v)};
}

kv::get get(std::string key) {
    return {.key = std::move(key)};
}

kv::remove del(std::string key) { // not "remove": that would clash with ::remove from <cstdio>
    return {.key = std::move(key)};
}

kv::cas cas(std::string key, std::optional<std::string> expected, std::string desired) {
    return {.key = std::move(key), .expected = std::move(expected), .desired = std::move(desired)};
}

} // namespace

TEST_CASE("linearizability: a get that overlaps a put may see it, or not", "[linearizability]") {
    // The put can take effect at tick 3, inside both intervals: before the get, or after it.
    CHECK(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 10),
        done(2, get("x"), value("1"), 2, 5),
    }));
    CHECK(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 10),
        done(2, get("x"), not_found, 2, 5),
    }));
}

TEST_CASE("linearizability: a get after a completed put must see it", "[linearizability]") {
    // The put returned at 10, before the get was called at 12: every order puts it first. A stale read.
    CHECK_FALSE(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 10),
        done(2, get("x"), not_found, 12, 13),
    }));
}

TEST_CASE("linearizability: events in the same tick count as concurrent", "[linearizability]") {
    // The put returned in the tick in which the get was called: ticks cannot order them, so both orders are allowed.
    CHECK(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 10),
        done(2, get("x"), not_found, 10, 12),
    }));
}

TEST_CASE("linearizability: a get must return a value that was written", "[linearizability]") {
    CHECK_FALSE(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 10),
        done(2, get("x"), value("2"), 5, 15),
    }));
}

TEST_CASE("linearizability: of two racing cas from the same value, only one can win", "[linearizability]") {
    const auto first = done(1, cas("x", std::nullopt, "a"), ok, 0, 10);

    SECTION("both win: impossible") {
        CHECK_FALSE(is_linearizable(std::vector{first, done(2, cas("x", std::nullopt, "b"), ok, 2, 8)}));
    }
    SECTION("the loser saw the winner's value") {
        CHECK(is_linearizable(std::vector{first, done(2, cas("x", std::nullopt, "b"), cas_failed("a"), 2, 8)}));
    }
    SECTION("the loser saw a value nobody wrote before it") {
        CHECK_FALSE(is_linearizable(std::vector{first, done(2, cas("x", std::nullopt, "b"), cas_failed("b"), 2, 8)}));
    }
}

TEST_CASE("linearizability: an unknown write may never have happened", "[linearizability]") {
    CHECK(is_linearizable(std::vector{
        unknown(1, put("x", "1"), 0),
        done(2, get("x"), not_found, 20, 25),
    }));
}

TEST_CASE("linearizability: an unknown write may take effect long after it was sent", "[linearizability]") {
    // For example, the entry sat in a leader's log and committed after the client had given up.
    CHECK(is_linearizable(std::vector{
        unknown(1, put("x", "1"), 0),
        done(2, get("x"), not_found, 20, 25),
        done(2, get("x"), value("1"), 30, 35),
    }));
}

TEST_CASE("linearizability: an unknown write that was seen must have happened, and stays", "[linearizability]") {
    CHECK_FALSE(is_linearizable(std::vector{
        unknown(1, put("x", "1"), 0),
        done(2, get("x"), value("1"), 20, 25),
        done(2, get("x"), not_found, 30, 35),
    }));
}

TEST_CASE("linearizability: an unknown write cannot take effect before it was sent", "[linearizability]") {
    CHECK_FALSE(is_linearizable(std::vector{
        done(2, get("x"), value("1"), 0, 5),
        unknown(1, put("x", "1"), 10),
    }));
}

TEST_CASE("linearizability: a lost update is rejected", "[linearizability]") {
    // Two puts one after the other, then a get that sees the first: the second write vanished.
    CHECK_FALSE(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 5),
        done(2, put("x", "2"), ok, 10, 15),
        done(3, get("x"), value("1"), 20, 25),
    }));
}

TEST_CASE("linearizability: a retried write that runs twice is caught once someone saw the first run",
          "[linearizability]") {
    // Section 5.8 without sessions: client 1's put runs, its answer is lost, client 2 writes 2, client 1's retry runs
    // the put again. Client 1 only sees one long put, which may well have taken effect after client 2's.
    std::vector history{
        done(1, put("x", "1"), ok, 0, 30),
        done(2, put("x", "2"), ok, 10, 15),
        done(3, get("x"), value("1"), 40, 45),
    };
    CHECK(is_linearizable(history));

    // But client 3 read x = 1 before client 2 wrote: then the put happened before tick 8, and x = 1 at tick 40 needs a
    // second run of it.
    history.push_back(done(3, get("x"), value("1"), 5, 8));
    CHECK_FALSE(is_linearizable(history));
}

TEST_CASE("linearizability: remove", "[linearizability]") {
    CHECK(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 5),
        done(1, del("x"), ok, 6, 8),
        done(2, get("x"), not_found, 9, 10),
        done(2, del("x"), not_found, 11, 12),
    }));
    CHECK_FALSE(is_linearizable(std::vector{
        done(1, put("x", "1"), ok, 0, 5),
        done(1, del("x"), ok, 6, 8),
        done(2, get("x"), value("1"), 9, 10),
    }));
}

TEST_CASE("linearizability: keys are checked one by one, and the first bad key is reported", "[linearizability]") {
    const std::vector history{
        done(1, put("x", "1"), ok, 0, 5),      done(1, put("y", "1"), ok, 0, 5),
        done(2, get("x"), value("1"), 10, 12), done(2, get("y"), not_found, 10, 12), // stale
        done(3, get("z"), not_found, 0, 1),
    };
    CHECK(non_linearizable_key(history) == "y");
    CHECK(non_linearizable_key(std::vector<recorded_op>{}) == std::nullopt);
}

TEST_CASE("linearizability: malformed histories are rejected", "[linearizability]") {
    CHECK_THROWS_AS(is_linearizable(std::vector{done(1, kv::register_client{}, ok, 0, 5)}), std::invalid_argument);
    CHECK_THROWS_AS(is_linearizable(std::vector{done(1, get("x"), not_found, 5, 4)}), std::invalid_argument);
    const recorded_op unknown_with_ret{.client = 1, .op = get("x"), .result = std::nullopt, .call = 0, .ret = 5};
    CHECK_THROWS_AS(is_linearizable(std::vector{unknown_with_ret}), std::invalid_argument);
}

TEST_CASE("linearizability: a long history with much overlap is checked quickly", "[linearizability]") {
    // Five clients, 400 operations on one key, executed one after the other at ticks 110, 120, …, but each interval
    // stretched by up to 25 ticks to either side: up to five operations overlap. Without memoization the search
    // would explore the same dead ends again and again.
    std::mt19937_64 rng{42};
    std::optional<std::string> x;
    std::vector<recorded_op> history;
    for (std::uint32_t i = 1; i <= 400; ++i) {
        const tick_t at = 100 + (10 * tick_t{i}); // from 100: call = at - 25 must not wrap around
        const auto v = std::format("v{}", i);
        recorded_op op{
            .client = i % 5, .call = at - random_between(rng, 0, 25), .ret = at + random_between(rng, 0, 25)};
        switch (random_between(rng, 0, 3)) {
            case 0:
                op.op = get("x");
                op.result = x ? value(*x) : not_found;
                break;
            case 1:
                op.op = put("x", v);
                op.result = ok;
                x = v;
                break;
            case 2:
                op.op = del("x");
                op.result = x ? ok : not_found;
                x.reset();
                break;
            default:
                op.op = cas("x", x, v); // expects the current value: succeeds
                op.result = ok;
                x = v;
                break;
        }
        history.push_back(std::move(op));
    }
    CHECK(is_linearizable(history));
}
