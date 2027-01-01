#include "sim/client.h"

#include "sim/client_packet.h"
#include "sim/history.h"
#include "sim/random.h"
#include "sim/types.h"

#include <hammurabi/kv/command.h>
#include <hammurabi/kv/format.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/overloaded.h>
#include <hammurabi/raft/types.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <format>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::sim {

client::client(std::uint32_t id, std::map<std::string, raft::node_id> nodes, std::uint64_t seed, client_config cfg)
: id_{id}
, nodes_{std::move(nodes)}
, ids_{nodes_ | std::views::values | std::ranges::to<std::vector>()}
, rng_{seed}
, cfg_{cfg} {
    assert(!ids_.empty() && cfg_.keys > 0);
    std::ranges::sort(ids_);
    target_ = ids_[random_between(rng_, 0, ids_.size() - 1)];
}

void client::learn(const std::string& address, raft::node_id id) {
    nodes_.emplace(address, id);
    ids_.insert(std::ranges::upper_bound(ids_, id), id);
}

void client::tick(tick_t now) {
    if (current_) {
        auto& op = *current_;
        if (now - op.call >= cfg_.give_up_after) {
            abandon(op, now);
        } else if (now >= op.resend_at) {
            target_ = next_node(); // no answer, or no leader known: try the next node
            send(op, now);
        }
        return;
    }
    if (!done() && now >= next_start_) {
        start(now);
    }
}

void client::receive(const client_packet& packet, tick_t now) {
    // An answer to an operation we no longer wait for: a duplicate, or a late answer to an abandoned one.
    if (!current_ || packet.op_number != current_->op_number) {
        return;
    }
    auto& op = *current_;
    std::visit(overloaded{
                   [&](const kv::result& r) {
                       assert(!op.registers());
                       complete(op, r, now);
                   },
                   [&](const kv::registered& r) {
                       assert(op.registers());
                       session_ = r.client_id;
                       sequence_ = 0;
                       current_.reset();
                       next_start_ = now;
                   },
                   [&](const kv::not_leader& r) {
                       if (r.leader_address) {
                           target_ = nodes_.at(*r.leader_address);
                           send(op, now);
                       } else {
                           op.resend_at = now + cfg_.no_leader_backoff;
                       }
                   },
                   [&](kv::rejection r) {
                       if (r != kv::rejection::session_expired) {
                           throw std::logic_error(std::format("client {} sent a bad request: {}", id_, r));
                       }
                       abandon(op, now); // an earlier attempt may have run before the session was evicted
                   },
                   [&](const kv::members& m) {
                       throw std::logic_error(std::format("client {} got members it never asked for: {}", id_, m));
                   },
               },
               std::get<kv::response>(packet.body));
}

std::vector<client_packet> client::take_output() {
    return std::exchange(out_, {});
}

const std::vector<recorded_op>& client::history() const {
    return history_;
}

bool client::done() const {
    return history_.size() >= cfg_.operations && !current_;
}

std::uint32_t client::id() const {
    return id_;
}

void client::start(tick_t now) {
    const auto op_number = next_op_number_++;
    kv::request request{.op = kv::register_client{}};
    if (session_) {
        auto op = random_operation(op_number);
        // A get changes nothing, so it needs no session (section 5.8) and takes no sequence number. Numbering it
        // would leave a gap in the session whenever a read is answered without the log (phase 8).
        request = std::holds_alternative<kv::get>(op)
                      ? kv::request{.op = std::move(op)}
                      : kv::request{.client_id = *session_, .sequence = ++sequence_, .op = std::move(op)};
    }
    send(current_.emplace(in_flight{.op_number = op_number, .request = std::move(request), .call = now}), now);
}

void client::send(in_flight& op, tick_t now) {
    out_.push_back(client_packet{
        .from = endpoint::client(id_),
        .to = endpoint::node(target_),
        .op_number = op.op_number,
        .body = op.request,
    });
    op.resend_at = now + cfg_.retry_after;
}

void client::complete(const in_flight& op, const kv::result& result, tick_t now) {
    observe(op.request.op, result);
    history_.push_back(recorded_op{
        .client = id_,
        .op = op.request.op,
        .result = result,
        .call = op.call,
        .ret = now,
    });
    current_.reset();
    next_start_ = now + random_between(rng_, 0, cfg_.max_think);
}

// The outcome stays unknown. A data operation is recorded as such. A numbered request also ends the session: the
// next sequence number would leave a gap if this request never ran, so the client registers anew.
void client::abandon(const in_flight& op, tick_t now) {
    if (!op.registers()) {
        history_.push_back(recorded_op{
            .client = id_,
            .op = op.request.op,
            .result = std::nullopt,
            .call = op.call,
            .ret = never,
        });
    }
    if (op.numbered()) {
        session_.reset();
    }
    current_.reset();
    next_start_ = now;
}

// Remembers what this client learned about a key, so that its next cas on the key has a fair chance.
void client::observe(const kv::operation& op, const kv::result& result) {
    std::visit(overloaded{
                   [&](const kv::get& o) { seen_[o.key] = result.value; }, // absent if not_found
                   [&](const kv::put& o) { seen_[o.key] = o.value; },
                   [&](const kv::remove& o) { seen_[o.key] = std::nullopt; },
                   [&](const kv::cas& o) {
                       // Success: our value. Failure: the value that was there instead.
                       seen_[o.key] = result.code == kv::status::ok ? std::optional{o.desired} : result.value;
                   },
                   [](const kv::register_client&) {},
               },
               op);
}

kv::operation client::random_operation(std::uint64_t op_number) {
    auto key = std::format("k{}", random_between(rng_, 0, cfg_.keys - 1));
    auto value = std::format("c{}.{}", id_, op_number); // unique: every get points at exactly one write
    switch (random_between(rng_, 0, 3)) {
        case 0:
            return kv::get{.key = std::move(key)};
        case 1:
            return kv::put{.key = std::move(key), .value = std::move(value)};
        case 2:
            return kv::remove{.key = std::move(key)};
        default:
            return kv::cas{.key = key, .expected = seen_[key], .desired = std::move(value)};
    }
}

raft::node_id client::next_node() const {
    const auto next = std::ranges::upper_bound(ids_, target_);
    return next == ids_.end() ? ids_.front() : *next;
}

} // namespace hammurabi::sim
