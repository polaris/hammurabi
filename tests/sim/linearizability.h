#ifndef HAMMURABI_SIM_LINEARIZABILITY_H
#define HAMMURABI_SIM_LINEARIZABILITY_H

#include "sim/history.h"

#include <optional>
#include <span>
#include <string>

namespace hammurabi::sim {

// Could the history have come from one single, correct copy of the data (section 5.9)? That is: is there an order of
// the operations that
//   (a) respects real time: if A returned before B was called, A comes first, and
//   (b) replayed on a plain map, gives exactly the recorded results?
// An unknown result matches anything, and an operation with an unknown outcome may also never have happened.
//
// Time is counted in ticks, so two events in the same tick cannot be ordered: A precedes B only if A.ret < B.call.
//
// Returns the first key (in key order) whose operations admit no such order, or nullopt if the whole history is
// linearizable. Throws std::invalid_argument for a registration (not an operation on the data), for call > ret, and
// for an unknown result whose ret is not never.
[[nodiscard]] std::optional<std::string> non_linearizable_key(std::span<const recorded_op> history);

[[nodiscard]] inline bool is_linearizable(std::span<const recorded_op> history) {
    return !non_linearizable_key(history).has_value();
}

} // namespace hammurabi::sim

#endif // HAMMURABI_SIM_LINEARIZABILITY_H
