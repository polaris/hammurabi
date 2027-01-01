#ifndef HAMMURABI_REPLICA_H
#define HAMMURABI_REPLICA_H

#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi {

using request_id = std::uint64_t; // chosen by the host; identifies the waiting client

// Key and value bytes per request, so every command fits into one UDP datagram (section 5.6).
inline constexpr std::size_t max_payload_bytes = 1024;

// The bytes of an operation that count against max_payload_bytes. Public so that a client can check before sending.
[[nodiscard]] std::size_t payload_bytes(const kv::operation& op);

struct replica_output {
    std::vector<raft::envelope> messages;
    std::vector<std::pair<request_id, kv::response>> responses;
    // The entries applied in this round, passed on from the node. The simulation checks them (State Machine
    // Safety); the host ignores them.
    std::vector<std::pair<raft::log_index, raft::log_entry>> committed;
    // Snapshots in this round, for logs and the simulation's history: the index of the snapshot the state machine
    // started over from (after a restart, or the leader's), and the index up to which the replica compacted.
    std::optional<raft::log_index> restored;
    std::optional<raft::log_index> compacted;
};

class replica {
public:
    // snapshot_every: after how many applied entries the replica takes its next snapshot; 0: never (step 10.4).
    // The client addresses for redirects come from the node's configuration (step 11.1).
    replica(raft::config cfg, raft::storage* store, std::uint64_t snapshot_every = 0);
    void tick();
    void receive(const raft::envelope& env);
    void submit(request_id id, const kv::request& req);
    // Admin requests (section 5.14). add_member and remove_member become a configuration entry and are answered when it
    // commits. get_members, and a change that finds nothing to change, are answered once a heartbeat round has
    // confirmed that this node still leads, as a get is (step 8.2).
    void submit(request_id id, const kv::admin_request& req);
    [[nodiscard]] replica_output take_output();
    [[nodiscard]] const raft::node& node() const;
    [[nodiscard]] const kv::state_machine& machine() const;

private:
    struct pending {
        raft::term_t term;
        request_id id;
    };
    // What a confirmed read answers: a get from the state machine, the members, or the answer to a change that found
    // nothing to change.
    using read_answer = std::variant<kv::get, kv::get_members, kv::result>;
    struct waiting_read {
        request_id id = 0;
        read_answer what;
    };
    raft::node node_;
    kv::state_machine machine_;
    std::map<raft::log_index, pending> pending_;
    std::map<raft::read_id, waiting_read> reads_; // waiting for ReadIndex (step 8.2)
    raft::read_id next_read_id_ = 1;
    std::uint64_t snapshot_every_;
    replica_output out_;

    void read_then_answer(request_id id, read_answer what);
    void change_members(request_id id, const std::optional<raft::configuration>& next);
    [[nodiscard]] kv::response answer(const read_answer& what) const;
    [[nodiscard]] kv::members members() const;
    [[nodiscard]] kv::response to_response(const raft::not_leader& error) const;
    [[nodiscard]] kv::response to_response(const std::variant<raft::not_leader, raft::command_too_large>& error) const;
    [[nodiscard]] kv::response to_response(const raft::change_error& error) const;
};

} // namespace hammurabi

#endif // HAMMURABI_REPLICA_H
