#include "sim/linearizability.h"

#include "sim/history.h"
#include "sim/types.h"

#include <hammurabi/kv/command.h>
#include <hammurabi/overloaded.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::sim {

namespace {

using model = std::optional<std::string>; // one key: absent, or its value

struct outcome {
    kv::result result;
    model next;
};

// The specification: what one operation does to one key. Written apart from kv::state_machine on purpose, so that a
// bug there is not repeated here.
outcome apply(const model& current, const kv::operation& op) {
    using kv::status;
    return std::visit(
        overloaded{
            [&](const kv::get&) -> outcome {
                if (!current) {
                    return {.result = {.code = status::not_found, .value = std::nullopt}, .next = current};
                }
                return {.result = {.code = status::ok, .value = current}, .next = current};
            },
            [](const kv::put& o) -> outcome {
                return {.result = {.code = status::ok, .value = std::nullopt}, .next = o.value};
            },
            [&](const kv::remove&) -> outcome {
                if (!current) {
                    return {.result = {.code = status::not_found, .value = std::nullopt}, .next = current};
                }
                return {.result = {.code = status::ok, .value = std::nullopt}, .next = std::nullopt};
            },
            [&](const kv::cas& o) -> outcome {
                if (current != o.expected) {
                    return {.result = {.code = status::cas_failed, .value = current}, .next = current};
                }
                return {.result = {.code = status::ok, .value = std::nullopt}, .next = o.desired};
            },
            [](const kv::register_client&) -> outcome {
                throw std::logic_error("registrations are rejected before the search");
            },
        },
        op);
}

const std::string& key_of(const kv::operation& op) {
    return std::visit(overloaded{
                          [](const kv::register_client&) -> const std::string& {
                              throw std::invalid_argument("a registration is not an operation on the data");
                          },
                          [](const auto& o) -> const std::string& { return o.key; },
                      },
                      op);
}

void validate(const recorded_op& op) {
    if (op.call > op.ret) {
        throw std::invalid_argument(std::format("returned before it was called: {}", op));
    }
    if (!op.result && op.ret != never) {
        throw std::invalid_argument(std::format("an unknown outcome has no return tick: {}", op));
    }
}

// Wing & Gong's search for the operations on one key, with memoization of dead ends.
class key_search {
public:
    // ops must be sorted by call tick.
    explicit key_search(std::vector<const recorded_op*> ops)
    : ops_{std::move(ops)}
    , done_(ops_.size(), false)
    , known_left_{static_cast<std::size_t>(
          std::ranges::count_if(ops_, [](const auto* op) { return op->result.has_value(); }))} {}

    [[nodiscard]] bool linearizable() { return search(std::nullopt); } // every key starts absent

private:
    // Tries to order the remaining operations, starting from the model value current.
    bool search(const model& current) {
        if (known_left_ == 0) {
            return true; // only unknown outcomes are left: they take effect later, or never
        }
        if (dead_ends_.contains(std::pair{done_, current})) {
            return false;
        }
        // An operation may go next only if no remaining operation returned before it was called, that is, if its
        // call is at most the earliest remaining return.
        tick_t earliest_ret = never;
        for (std::size_t i = 0; i < ops_.size(); ++i) {
            if (!done_[i]) {
                earliest_ret = std::min(earliest_ret, ops_[i]->ret);
            }
        }
        for (std::size_t i = 0; i < ops_.size() && ops_[i]->call <= earliest_ret; ++i) {
            if (done_[i]) {
                continue;
            }
            const auto& op = *ops_[i];
            auto [result, next] = apply(current, op.op);
            if (op.result && result != *op.result) {
                continue; // in this position, the operation would have answered differently
            }
            take(i);
            const bool found = search(next);
            put_back(i);
            if (found) {
                return true;
            }
        }
        // The future depends only on what is done and on the model, so this state never needs a second look.
        dead_ends_.emplace(done_, current);
        return false;
    }

    void take(std::size_t i) {
        done_[i] = true;
        if (ops_[i]->result) {
            --known_left_;
        }
    }

    void put_back(std::size_t i) {
        done_[i] = false;
        if (ops_[i]->result) {
            ++known_left_;
        }
    }

    std::vector<const recorded_op*> ops_;
    std::vector<bool> done_;
    std::size_t known_left_;
    std::set<std::pair<std::vector<bool>, model>> dead_ends_;
};

} // namespace

std::optional<std::string> non_linearizable_key(std::span<const recorded_op> history) {
    // Keys never affect each other, and a history is linearizable if and only if the operations on every single key
    // are (Herlihy & Wing: linearizability is local). Checking each key alone keeps the search small.
    std::map<std::string, std::vector<const recorded_op*>> by_key;
    for (const auto& op : history) {
        validate(op);
        by_key[key_of(op.op)].push_back(&op);
    }
    for (auto& [key, ops] : by_key) {
        std::ranges::stable_sort(ops, {}, &recorded_op::call);
        if (!key_search{std::move(ops)}.linearizable()) {
            return key;
        }
    }
    return std::nullopt;
}

} // namespace hammurabi::sim
