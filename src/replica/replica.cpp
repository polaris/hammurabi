#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/overloaded.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

namespace hammurabi {

std::size_t payload_bytes(const kv::operation& op) {
    return std::visit(
        overloaded{
            [](const kv::get& o) { return o.key.size(); },
            [](const kv::put& o) { return o.key.size() + o.value.size(); },
            [](const kv::remove& o) { return o.key.size(); },
            [](const kv::cas& o) { return o.key.size() + (o.expected ? o.expected->size() : 0) + o.desired.size(); },
            [](const kv::register_client&) { return std::size_t{0}; },
        },
        op);
}

namespace {

// The session rules of section 5.8. The decoder only checks shape, so these are checked here,
// before anything reaches the log.
bool follows_session_rules(const kv::request& req) {
    const bool sessionless =
        std::holds_alternative<kv::get>(req.op) || std::holds_alternative<kv::register_client>(req.op);
    if (req.client_id == 0) {
        return sessionless && req.sequence == 0;
    }
    // A real client never registers again, and numbers its requests from 1. Whatever else arrives is a client bug;
    // rejecting it here keeps it out of the log.
    return !std::holds_alternative<kv::register_client>(req.op) && req.sequence >= 1;
}

kv::response as_response(const std::expected<kv::reply, kv::rejection>& answer) {
    if (!answer) {
        return answer.error();
    }
    return std::visit([](const auto& r) -> kv::response { return r; }, *answer);
}

// The configuration an admin request asks for, or nothing if it cannot be done at all. A member that is there already
// with the same addresses stays as it is, learner or voter: a retry asks for the configuration we have.
std::optional<raft::configuration> requested(raft::configuration config, const kv::add_member& req) {
    if (const auto* m = config.find(req.id); m != nullptr) {
        if (m->raft_address != req.raft_address || m->client_address != req.client_address) {
            return std::nullopt; // another server under this id: remove it first
        }
        return config;
    }
    const auto at = std::ranges::upper_bound(config.members, req.id, {}, &raft::member::id); // the ids stay ascending
    config.members.insert(at, raft::member{.id = req.id,
                                           .raft_address = req.raft_address,
                                           .client_address = req.client_address,
                                           .voter = false}); // a learner until it has caught up (rule 4)
    return config;
}

std::optional<raft::configuration> requested(raft::configuration config, const kv::remove_member& req) {
    std::erase_if(config.members, [&req](const raft::member& m) { return m.id == req.id; });
    return config;
}

} // namespace

replica::replica(raft::config cfg, raft::storage* store, std::uint64_t snapshot_every)
: node_{std::move(cfg), store}
, snapshot_every_{snapshot_every} {}

void replica::tick() {
    node_.tick();
}

void replica::receive(const raft::envelope& env) {
    node_.receive(env);
}

void replica::submit(request_id id, const kv::request& req) {
    if (!follows_session_rules(req)) {
        out_.responses.emplace_back(id, kv::rejection::malformed);
        return;
    }
    if (payload_bytes(req.op) > max_payload_bytes) { // 1 KiB, section 5.6
        out_.responses.emplace_back(id, kv::rejection::too_large);
        return;
    }
    // A get without a session needs no log entry: ReadIndex confirms that answering it from our own state machine
    // is linearizable (section 5.9). A get inside a session still goes through the log, so that it uses up its
    // sequence number like every other request of that session.
    if (const auto* get = std::get_if<kv::get>(&req.op); get != nullptr && req.client_id == 0) {
        read_then_answer(id, *get);
        return;
    }
    // The log format, not the client format: same fields, but no version byte.
    const auto index =
        node_.propose(kv::encode(kv::command{.client_id = req.client_id, .sequence = req.sequence, .op = req.op}));
    if (!index) {
        out_.responses.emplace_back(id, to_response(index.error()));
        return;
    }
    [[maybe_unused]] const auto [_, inserted] =
        pending_.try_emplace(*index, pending{.term = node_.current_term(), .id = id});
    assert(inserted);
}

void replica::submit(request_id id, const kv::admin_request& req) {
    // Only the leader answers: a follower's configuration may be behind, or ahead with an entry that is cut off later.
    if (node_.current_role() != raft::role::leader) {
        out_.responses.emplace_back(id, to_response(raft::not_leader{.leader_hint = node_.leader_hint()}));
        return;
    }
    std::visit(
        overloaded{
            [this, id](const kv::get_members&) { read_then_answer(id, kv::get_members{}); },
            [this, id](const auto& change) { change_members(id, requested(node_.current_configuration(), change)); },
        },
        req);
}

void replica::read_then_answer(request_id id, read_answer what) {
    const auto read = next_read_id_++;
    if (const auto accepted = node_.request_read(read); !accepted) {
        out_.responses.emplace_back(id, to_response(accepted.error()));
        return;
    }
    reads_.emplace(read, waiting_read{.id = id, .what = std::move(what)});
}

void replica::change_members(request_id id, const std::optional<raft::configuration>& next) {
    if (!next) {
        out_.responses.emplace_back(id, kv::rejection::invalid_change);
        return;
    }
    if (*next == node_.current_configuration()) {
        // Nothing to change: a retry, or a member that is there already. Only a committed configuration can say so for
        // sure; an entry that is not committed yet may still be cut off.
        if (node_.configuration_index() > node_.commit_index()) {
            out_.responses.emplace_back(id, kv::rejection::change_in_progress);
        } else {
            read_then_answer(id, kv::result{}); // ok, once we know that no newer leader has changed it since
        }
        return;
    }
    const auto index = node_.propose_configuration(*next);
    if (!index) {
        out_.responses.emplace_back(id, to_response(index.error()));
        return;
    }
    [[maybe_unused]] const auto [_, inserted] =
        pending_.try_emplace(*index, pending{.term = node_.current_term(), .id = id});
    assert(inserted);
}

replica_output replica::take_output() {
    auto raft_out = node_.take_output();
    out_.messages.insert(out_.messages.end(), std::make_move_iterator(raft_out.messages.begin()),
                         std::make_move_iterator(raft_out.messages.end()));

    const auto redirect = [this] { return to_response(raft::not_leader{.leader_hint = node_.leader_hint()}); };

    // The snapshot first: the committed entries below all follow it (step 10.4).
    if (raft_out.restore) {
        const auto& snap = *raft_out.restore;
        auto restored = kv::state_machine::restore(snap.data);
        if (!restored) {
            // Only snapshot() writes these bytes, so this is corruption, like an invalid log entry below.
            throw std::runtime_error(std::format("the snapshot at index {} is not a valid state", snap.last_index));
        }
        machine_ = std::move(*restored);
        out_.restored = snap.last_index;
        // The entries it replaces are never handed out one by one, so this node cannot tell their clients what became
        // of their requests. Send them to the leader (a retry is safe with sessions, step 5.2).
        while (!pending_.empty() && pending_.begin()->first <= snap.last_index) {
            out_.responses.emplace_back(pending_.begin()->second.id, redirect());
            pending_.erase(pending_.begin());
        }
    }

    // Apply first, then flush: an entry can commit in the same batch in which this node steps down,
    // and its client deserves the real result.
    for (const auto& [index, entry] : raft_out.committed) {
        std::optional<kv::response> result; // stays empty for a no-op
        if (entry.kind == raft::entry_kind::command) {
            const auto cmd = kv::decode_command(entry.data);
            if (!cmd) {
                // Only submit() writes commands, so this is corruption (e.g. a damaged log file), not bad input.
                throw std::runtime_error(std::format("log entry {} is not a valid command", index));
            }
            result = as_response(machine_.apply(index, *cmd));
        } else if (entry.kind == raft::entry_kind::configuration) {
            result = kv::result{}; // the node counts with it already (rule 1); committed, the change is safe
        }

        // Look up no-ops too: a new leader's no-op may have overwritten the entry a client waits for.
        const auto waiting = pending_.find(index);
        if (waiting == pending_.end()) {
            continue;
        }
        if (waiting->second.term == entry.term) {
            // Same term: this is the entry submit() proposed, since one leader per term writes each index only once.
            // submit() proposes commands and configurations, so the entry has a result from above.
            assert(result.has_value());
            out_.responses.emplace_back(waiting->second.id, *result);
        } else {
            out_.responses.emplace_back(waiting->second.id, redirect()); // overwritten by another leader
        }
        pending_.erase(waiting);
    }

    // The next snapshot once snapshot_every entries have been applied since the last one. It may cover every entry
    // handed out so far, and the last of those was applied just now.
    if (snapshot_every_ > 0 && !raft_out.committed.empty()) {
        const auto applied = raft_out.committed.back().first;
        if (applied - node_.snapshot_index() >= snapshot_every_) {
            node_.compact(applied, machine_.snapshot());
            out_.compacted = applied;
        }
    }

    // Reads after the loop above: the node lists a read as ready once the entries up to its read index are handed
    // out, and those have just been applied.
    for (const auto read : raft_out.reads_ready) {
        const auto waiting = reads_.find(read);
        if (waiting == reads_.end()) {
            continue; // cannot happen: every read id comes from submit()
        }
        out_.responses.emplace_back(waiting->second.id, answer(waiting->second.what));
        reads_.erase(waiting);
    }
    for (const auto read : raft_out.reads_failed) { // this node stopped leading before it could confirm them
        const auto waiting = reads_.find(read);
        if (waiting == reads_.end()) {
            continue;
        }
        out_.responses.emplace_back(waiting->second.id, redirect());
        reads_.erase(waiting);
    }

    out_.committed.insert(out_.committed.end(), std::make_move_iterator(raft_out.committed.begin()),
                          std::make_move_iterator(raft_out.committed.end()));

    // No longer leader: whether a pending entry commits is now up to another leader, and its index
    // may never be reached. Send the client there now (a retry is safe with sessions, step 5.2).
    if (node_.current_role() != raft::role::leader) {
        for (const auto& [index, waiting] : pending_) {
            out_.responses.emplace_back(waiting.id, redirect());
        }
        pending_.clear();
    }

    return std::exchange(out_, {});
}

const raft::node& replica::node() const {
    return node_;
}

const kv::state_machine& replica::machine() const {
    return machine_;
}

kv::response replica::answer(const read_answer& what) const {
    return std::visit(overloaded{
                          [this](const kv::get& op) -> kv::response { return machine_.read(op); },
                          [this](const kv::get_members&) -> kv::response { return members(); },
                          [](const kv::result& r) -> kv::response { return r; },
                      },
                      what);
}

kv::members replica::members() const {
    kv::members result{.list = {}, .change_pending = node_.configuration_index() > node_.commit_index()};
    for (const auto& m : node_.current_configuration().members) {
        result.list.push_back(kv::member{
            .id = m.id, .raft_address = m.raft_address, .client_address = m.client_address, .voter = m.voter});
    }
    return result;
}

kv::response replica::to_response(const raft::not_leader& error) const {
    // The leader's client address from the configuration. A leader we don't know as a member yet (our log is behind)
    // gives no hint: the client tries another node.
    const auto address = [this](raft::node_id leader) -> std::optional<std::string> {
        const auto* m = node_.current_configuration().find(leader);
        return m != nullptr ? std::optional{m->client_address} : std::nullopt;
    };
    return kv::not_leader{.leader_address = error.leader_hint.and_then(address)};
}

kv::response replica::to_response(const std::variant<raft::not_leader, raft::command_too_large>& error) const {
    return std::visit(overloaded{
                          [this](const raft::not_leader& e) { return to_response(e); },
                          [](const raft::command_too_large&) -> kv::response { return kv::rejection::too_large; },
                      },
                      error);
}

kv::response replica::to_response(const raft::change_error& error) const {
    return std::visit(overloaded{
                          [this](const raft::not_leader& e) { return to_response(e); },
                          [](raft::change_refused refused) -> kv::response {
                              switch (refused) {
                                  case raft::change_refused::change_pending:
                                  case raft::change_refused::term_not_committed:
                                      return kv::rejection::change_in_progress; // both pass within milliseconds
                                  case raft::change_refused::invalid:
                                      break;
                              }
                              return kv::rejection::invalid_change;
                          },
                      },
                      error);
}

} // namespace hammurabi
