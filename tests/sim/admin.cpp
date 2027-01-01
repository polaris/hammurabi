#include "sim/admin.h"

#include "sim/client_packet.h"
#include "sim/types.h"

#include <hammurabi/kv/command.h>
#include <hammurabi/kv/format.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/overloaded.h>
#include <hammurabi/raft/types.h>

#include <algorithm>
#include <cassert>
#include <format>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::sim {

admin::admin(admin_config cfg) : cfg_{cfg} {}

void admin::learn(const std::string& address, raft::node_id id) {
    nodes_.emplace(address, id);
    ids_.insert(std::ranges::upper_bound(ids_, id), id);
}

void admin::enqueue(kv::admin_request request) {
    queue_.push_back(std::move(request));
}

void admin::tick(tick_t now) {
    if (current_) {
        auto& op = *current_;
        if (now >= op.resend_at) {
            if (!op.paused) {
                target_ = next_node(); // no answer, or no leader known: try the next node
            }
            send(op, now);
        }
        return;
    }
    if (!queue_.empty()) {
        assert(!ids_.empty());
        if (target_ == 0) {
            target_ = ids_.front();
        }
        send(current_.emplace(in_flight{.op_number = next_op_number_++, .request = std::move(queue_.front())}), now);
        queue_.pop_front();
    }
}

void admin::receive(const client_packet& packet, tick_t now) {
    // An answer to a request no longer waiting: a duplicate, or a late answer to an earlier attempt of one already
    // answered. Both are safe to drop; attempts of the same request share its number, and ok from any of them means
    // the change is done.
    if (!current_ || packet.op_number != current_->op_number) {
        return;
    }
    auto& op = *current_;
    std::visit(overloaded{
                   [&](const kv::result&) { // committed, or there was nothing to change
                       done_.push_back(std::move(op.request));
                       current_.reset();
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
                       if (r != kv::rejection::change_in_progress) {
                           throw std::logic_error(std::format("the admin sent a bad request: {}", r));
                       }
                       op.resend_at = now + cfg_.pause;
                       op.paused = true;
                   },
                   [](const auto& r) { // registered or members: answers to requests the admin never sends
                       throw std::logic_error(std::format("the admin got an answer it never asked for: {}", r));
                   },
               },
               std::get<kv::response>(packet.body));
}

std::vector<client_packet> admin::take_output() {
    return std::exchange(out_, {});
}

std::vector<kv::admin_request> admin::take_done() {
    return std::exchange(done_, {});
}

bool admin::idle() const {
    return queue_.empty() && !current_;
}

void admin::send(in_flight& op, tick_t now) {
    out_.push_back(client_packet{
        .from = endpoint::admin(),
        .to = endpoint::node(target_),
        .op_number = op.op_number,
        .body = op.request,
    });
    op.resend_at = now + cfg_.retry_after;
    op.paused = false;
}

raft::node_id admin::next_node() const {
    const auto next = std::ranges::upper_bound(ids_, target_);
    return next == ids_.end() ? ids_.front() : *next;
}

} // namespace hammurabi::sim
