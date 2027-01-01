#ifndef HAMMURABI_SIM_CLUSTER_H
#define HAMMURABI_SIM_CLUSTER_H

#include "sim/admin.h"
#include "sim/client.h"
#include "sim/client_packet.h"
#include "sim/history.h"
#include "sim/invariant_checker.h"
#include "sim/network.h"

#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/replica/replica.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace hammurabi::sim {

// A configuration in which every node votes, at the simulation's addresses: endpoint::node(id), for Raft and clients.
[[nodiscard]] raft::configuration voters(const std::vector<raft::node_id>& ids);

// How the cluster builds its replicas, beyond their ids and seeds (step 10.4).
struct cluster_options {
    std::uint64_t snapshot_every = 0; // after how many applied entries a replica takes its next snapshot; 0: never
    std::size_t max_append_bytes = raft::config{}.max_append_bytes; // per message: entries, or a snapshot's piece
};

// A whole cluster of replicas, the clients that use it and the admin that changes its members, in one process. The
// cluster also plays the host of phase 7: it hands client requests to the replicas and routes their answers back.
class cluster {
public:
    cluster(std::size_t size, std::uint64_t seed, cluster_options options = {});
    // Neither copyable nor movable: replicas hold raw pointers into storages_, and tests never need to move a
    // cluster.
    cluster(const cluster&) = delete;
    cluster& operator=(const cluster&) = delete;
    cluster(cluster&&) = delete;
    cluster& operator=(cluster&&) = delete;
    ~cluster() = default;

    void step();
    void run_for(tick_t ticks);
    [[nodiscard]] bool run_until(const std::function<bool()>& condition, tick_t limit);
    [[nodiscard]] std::optional<raft::node_id> leader() const;
    // Exactly one leader, everyone else a follower, all in the same term: rules out a stale leader.
    [[nodiscard]] bool has_stable_leader() const;
    // A stable leader, and every node has committed (and so applied) its whole log, which ends where the leader's
    // ends. Then all state machines must be equal.
    [[nodiscard]] bool caught_up() const;
    [[nodiscard]] bool machines_agree() const;
    // These need the node to be up.
    [[nodiscard]] const raft::node& node(raft::node_id id) const;
    [[nodiscard]] const kv::state_machine& machine(raft::node_id id) const;
    // Hands a request to a node's replica directly, as if a client had sent it. Nobody waits for the answer.
    void submit(raft::node_id id, const kv::request& req);

    // Crashes a node: its replica and all volatile state are gone, while its storage survives, like a disk. While
    // the node is down, packets to it are lost; requests it had not answered yet are forgotten.
    void crash(raft::node_id id);
    // Starts a crashed node again: a new replica loads from the same storage (section 5.7).
    void restart(raft::node_id id);
    [[nodiscard]] bool is_up(raft::node_id id) const;

    // Starts a node with an empty storage and without a bootstrap, as cluster.sh add does (step 11.4): it knows
    // nothing until a leader adds it and sends it the log. Its id follows every id used so far; the clients and the
    // admin learn its address.
    raft::node_id start_node();
    // Hand an admin request to the admin, which sends it until a leader answers ok.
    void add_member(raft::node_id id);
    void remove_member(raft::node_id id);
    [[nodiscard]] bool admin_done() const;
    // Stops every node whose removal the admin got answered with ok, for good, as cluster.sh remove does once
    // remove-node returns. Until then a removed node runs on. If it missed its removal, it times out and asks for
    // votes: what rule 6 of section 5.14 is there for.
    void stop_removed();
    // Every node started and not stopped for good, up or down, in ascending order.
    [[nodiscard]] std::vector<raft::node_id> node_ids() const;

    // Adds a client and returns its id (1, 2, …). It starts at the next step.
    std::uint32_t add_client(const client_config& cfg);
    [[nodiscard]] bool clients_done() const;
    // The recorded operations of all clients, ordered by call tick.
    [[nodiscard]] std::vector<recorded_op> operations() const;

    network<raft::envelope>& net();
    network<client_packet>& client_net();
    [[nodiscard]] tick_t now() const;
    [[nodiscard]] const invariant_checker& checker() const;
    [[nodiscard]] std::string history() const;
    // Role and term of every node ever started, e.g. "1: follower t=7", "3: down" or "4: stopped".
    [[nodiscard]] std::string describe() const;

private:
    static constexpr std::size_t history_limit = 200;

    // Who waits for the answer to a request a replica has not answered yet: a client or the admin.
    struct route {
        endpoint requester;
        std::uint64_t op_number = 0;
        raft::node_id node = 0; // the replica that has the request: if it crashes, nobody will answer
    };

    tick_t now_ = 0;
    cluster_options options_;
    std::mt19937_64 seeder_;
    network<raft::envelope> net_;
    network<client_packet> client_net_;
    std::vector<raft::node_id> initial_;             // the nodes of the constructor: only they bootstrap
    std::map<raft::node_id, std::string> addresses_; // client address of every node ever started: "n1", "n2", …
    // Declared before replicas_ so it is destroyed after them: each replica holds a raw pointer to its storage.
    std::map<raft::node_id, std::unique_ptr<raft::memory_storage>> storages_; // of every node ever started
    std::map<raft::node_id, std::unique_ptr<replica>> replicas_;              // only the nodes that are up
    std::set<raft::node_id> removed_; // removal answered with ok, not stopped yet
    std::set<raft::node_id> stopped_; // for good: never restarted
    std::vector<client> clients_;     // client id = index + 1
    admin admin_{};
    std::map<request_id, route> routes_;
    request_id next_request_id_ = 1;
    std::deque<std::string> history_;
    invariant_checker invariant_checker_;

    [[nodiscard]] std::unique_ptr<replica> make_replica(raft::node_id id);
    void take_down(raft::node_id id); // the replica and its unanswered requests are gone
    void deliver(const client_packet& packet);
    void distribute(raft::node_id id, replica_output output);
    void record(std::string line);
};

} // namespace hammurabi::sim

#endif // HAMMURABI_SIM_CLUSTER_H
