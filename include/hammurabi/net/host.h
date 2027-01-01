#ifndef HAMMURABI_NET_HOST_H
#define HAMMURABI_NET_HOST_H

#include <asio/any_completion_handler.hpp>
#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/frame_stream.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>
#include <hammurabi/storage/file_storage.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <vector>

namespace hammurabi::net {

struct host_config {
    raft::node_id self = 0;
    std::filesystem::path data_dir;
    // This node's addresses, and with bootstrap the other members of the new cluster too. Without bootstrap only this
    // node's entry counts: the members come from storage and the log (section 5.14).
    std::vector<node_address> nodes;
    bool bootstrap = false;                      // a new cluster: nodes is its first configuration
    std::chrono::milliseconds tick_duration{10}; // one Raft tick (section 5.2)
    std::uint64_t snapshot_every = 10'000;       // applied entries between two snapshots; 0: never (section 5.13)
};

// The I/O shell around one replica (section 5.1): a timer turns into tick(), datagrams into receive(), client
// frames into submit(), and the output into datagrams and answers. No Raft logic lives here, only plumbing.
// Everything runs on one thread (section 5.4).
class host {
public:
    // The sockets come in bound: tests bind to port 0 first and build the address table from the ports the OS chose.
    host(asio::any_io_executor executor, host_config cfg, udp_transport transport, asio::ip::tcp::acceptor acceptor);
    host(const host&) = delete; // the coroutines refer to this object
    host& operator=(const host&) = delete;
    host(host&&) = delete;
    host& operator=(host&&) = delete;
    ~host() = default;

    // Starts the loops. An error inside them, such as a failed disk write, ends io_context::run() with an exception.
    void start();
    // Closes all sockets and cancels the timer; the loops end. The storage stays as it is, like after a crash.
    void stop();

    [[nodiscard]] const raft::node& node() const;

private:
    asio::awaitable<void> tick_loop();
    asio::awaitable<void> receive_loop();
    asio::awaitable<void> accept_loop();
    asio::awaitable<void> serve_client(asio::ip::tcp::socket socket);
    // Our own asynchronous operation: hands the request to the replica and completes when flush() finds the answer,
    // possibly many ticks later. The token says how to wait (asio::use_awaitable in serve_client).
    template<typename CompletionToken>
    auto async_submit(kv::client_request request, CompletionToken&& token);
    void spawn(asio::awaitable<void> loop);
    void flush(); // sends what the replica produced and completes the waiting submits
    [[nodiscard]] bool accept_from(raft::node_id id, const asio::ip::udp::endpoint& sender); // remembers strangers
    [[nodiscard]] const asio::ip::udp::endpoint* endpoint_of(raft::node_id id) const;
    void follow_configuration();                 // the members' addresses, whenever the node's configuration changes
    void log_changes(const replica_output& out); // role, term and snapshots

    asio::any_io_executor executor_;
    host_config cfg_;
    raft::configuration members_;                                     // the node's configuration, as last seen
    std::map<raft::node_id, asio::ip::udp::endpoint> raft_endpoints_; // parsed from members_
    // Where nodes outside the configuration last sent from: a leader this node does not know as a member yet, or a
    // removed server. Their answers go there (section 5.14).
    std::map<raft::node_id, asio::ip::udp::endpoint> strangers_;
    // Declared in this order on purpose: members are built top to bottom and destroyed bottom to top, and the
    // replica keeps a pointer to the storage.
    storage::file_storage storage_;
    replica replica_;
    udp_transport transport_;
    asio::ip::tcp::acceptor acceptor_;
    asio::steady_timer timer_;
    std::map<request_id, asio::any_completion_handler<void(kv::response)>> waiting_;
    request_id next_request_id_ = 1;
    // Open client connections, so that stop() can close them. Shared with serve_client.
    std::map<std::uint64_t, std::shared_ptr<frame_stream>> connections_;
    std::uint64_t next_connection_id_ = 1;
    bool stopped_ = false;
    raft::role last_role_ = raft::role::follower;
    raft::term_t last_term_ = 0;
    raft::log_index last_snapshot_ = 0; // the snapshot index logged last: at startup, then on every change
};

} // namespace hammurabi::net

#endif // HAMMURABI_NET_HOST_H
