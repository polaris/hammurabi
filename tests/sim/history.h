#ifndef HAMMURABI_SIM_HISTORY_H
#define HAMMURABI_SIM_HISTORY_H

#include "sim/types.h"

#include <hammurabi/kv/command.h>
#include <hammurabi/kv/format.h>

#include <cstdint>
#include <format>
#include <limits>
#include <optional>

namespace hammurabi::sim {

// The return tick of an operation whose outcome is unknown: it may take effect at any time after its call.
inline constexpr tick_t never = std::numeric_limits<tick_t>::max();

// One data operation as a client saw it. The linearizability checker (step 5.4) works on these.
struct recorded_op {
    std::uint32_t client = 0;
    kv::operation op{};
    std::optional<kv::result> result{}; // nullopt = outcome unknown
    tick_t call = 0;                    // first send
    tick_t ret = 0;                     // answer received; never if unknown
    bool operator==(const recorded_op&) const = default;
};

} // namespace hammurabi::sim

// "c1 Put{"k0", "c1.3"} → Result{ok} [12, 17]" or "c1 Get{"k0"} → unknown [12, ∞)"
template<>
struct std::formatter<hammurabi::sim::recorded_op> {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
    auto format(const hammurabi::sim::recorded_op& r, std::format_context& ctx) const {
        if (!r.result) {
            return std::format_to(ctx.out(), "c{} {} → unknown [{}, ∞)", r.client, r.op, r.call);
        }
        return std::format_to(ctx.out(), "c{} {} → {} [{}, {}]", r.client, r.op, *r.result, r.call, r.ret);
    }
};

#endif // HAMMURABI_SIM_HISTORY_H
