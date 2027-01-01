#ifndef HAMMURABI_SIM_CLIENT_H
#define HAMMURABI_SIM_CLIENT_H

#include "sim/client_packet.h"
#include "sim/history.h"
#include "sim/types.h"

#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <variant>
#include <vector>

namespace hammurabi::sim {

struct client_config {
    tick_t retry_after = 30;      // no answer → send the same request to the next node
    tick_t give_up_after = 500;   // since the first send: record the operation as unknown
    tick_t no_leader_backoff = 5; // not_leader without a hint: wait, then try the next node
    tick_t max_think = 5;         // pause between operations: 0…max_think ticks
    std::size_t operations = 20;  // then the client is done
    std::size_t keys = 3;         // operates on "k0", "k1", …
};

// A simulated client that behaves like the CLI: it registers, then runs random operations one at a time and
// retries each until it gets an answer or gives up. Writes are numbered in its session; gets go without one.
// Without I/O: the cluster ticks it and delivers its packets.
class client {
public:
    // nodes maps the client address of each node ("n1") to its id: leader hints name addresses.
    client(std::uint32_t id, std::map<std::string, raft::node_id> nodes, std::uint64_t seed, client_config cfg);
    // A node started later (step 11.4): from now on the client tries it too, and follows hints to it.
    void learn(const std::string& address, raft::node_id id);

    void tick(tick_t now);
    void receive(const client_packet& packet, tick_t now);
    [[nodiscard]] std::vector<client_packet> take_output();

    [[nodiscard]] const std::vector<recorded_op>& history() const;
    [[nodiscard]] bool done() const;
    [[nodiscard]] std::uint32_t id() const;

private:
    // The operation the client waits for: a registration or a data operation.
    struct in_flight {
        std::uint64_t op_number = 0;
        kv::request request{};
        tick_t call = 0;      // first send
        tick_t resend_at = 0; // move on to the next node then, unless an answer arrives first

        [[nodiscard]] bool registers() const { return std::holds_alternative<kv::register_client>(request.op); }
        [[nodiscard]] bool numbered() const { return request.sequence != 0; } // a write in a session
    };

    // These take the operation in flight as a parameter instead of reading current_, so no access to the optional
    // goes unchecked. complete and abandon end it: op is gone afterwards.
    void start(tick_t now);
    void send(in_flight& op, tick_t now);
    void complete(const in_flight& op, const kv::result& result, tick_t now);
    void abandon(const in_flight& op, tick_t now);
    void observe(const kv::operation& op, const kv::result& result);
    [[nodiscard]] kv::operation random_operation(std::uint64_t op_number);
    [[nodiscard]] raft::node_id next_node() const;

    std::uint32_t id_;
    std::map<std::string, raft::node_id> nodes_;
    std::vector<raft::node_id> ids_; // sorted: "the next node" wraps around in id order
    std::mt19937_64 rng_;
    client_config cfg_;

    raft::node_id target_ = 0;             // where requests go: the last node that looked like the leader
    std::optional<std::uint64_t> session_; // the client id, once registered
    std::uint64_t sequence_ = 0;           // of the last write in this session
    std::uint64_t next_op_number_ = 1;
    std::optional<in_flight> current_;
    tick_t next_start_ = 0;                                  // when the next operation may start
    std::map<std::string, std::optional<std::string>> seen_; // last value seen per key: what cas expects
    std::vector<recorded_op> history_;
    std::vector<client_packet> out_;
};

} // namespace hammurabi::sim

#endif // HAMMURABI_SIM_CLIENT_H
