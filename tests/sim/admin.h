#ifndef HAMMURABI_SIM_ADMIN_H
#define HAMMURABI_SIM_ADMIN_H

#include "sim/client_packet.h"
#include "sim/types.h"

#include <hammurabi/kv/protocol.h>
#include <hammurabi/raft/types.h>

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace hammurabi::sim {

struct admin_config {
    tick_t retry_after = 30;      // no answer → send the same request to the next node
    tick_t no_leader_backoff = 5; // not_leader without a hint: wait, then try the next node
    tick_t pause = 10;            // change_in_progress: ask the same node again then
};

// The operator of the simulation (step 11.4). Like hammurabi-cli add-node and remove-node, it sends one admin
// request at a time, follows leader hints, and waits while another change is in progress. Unlike the CLI it never
// gives up: admin requests are idempotent (section 5.14), so sending one again is always safe, and a test needs
// every change done before it checks the end state. Without I/O: the cluster ticks it and delivers its packets.
class admin {
public:
    explicit admin(admin_config cfg = {});

    // A node to send requests to, and to look up when a hint names its client address ("n4").
    void learn(const std::string& address, raft::node_id id);
    void enqueue(kv::admin_request request);

    void tick(tick_t now);
    void receive(const client_packet& packet, tick_t now);
    [[nodiscard]] std::vector<client_packet> take_output();
    // The requests a leader answered with ok since the last call, in the order they were sent.
    [[nodiscard]] std::vector<kv::admin_request> take_done();
    [[nodiscard]] bool idle() const; // nothing queued, nothing waiting for an answer

private:
    struct in_flight {
        std::uint64_t op_number = 0;
        kv::admin_request request{};
        tick_t resend_at = 0; // unless an answer arrives first
        bool paused = false;  // resend_at comes from change_in_progress: the target is the leader, ask it again
    };

    void send(in_flight& op, tick_t now);
    [[nodiscard]] raft::node_id next_node() const;

    admin_config cfg_;
    std::map<std::string, raft::node_id> nodes_;
    std::vector<raft::node_id> ids_; // sorted: "the next node" wraps around in id order, as for a client
    raft::node_id target_ = 0;       // the last node that looked like the leader; 0: none yet
    std::uint64_t next_op_number_ = 1;
    std::deque<kv::admin_request> queue_;
    std::optional<in_flight> current_;
    std::vector<kv::admin_request> done_;
    std::vector<client_packet> out_;
};

} // namespace hammurabi::sim

#endif // HAMMURABI_SIM_ADMIN_H
