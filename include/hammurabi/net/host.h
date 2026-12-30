#ifndef HAMMURABI_NET_HOST_H
#define HAMMURABI_NET_HOST_H

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>
#include <hammurabi/storage/file_storage.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <vector>

namespace hammurabi::net {

struct host_config {
    raft::node_id self = 0;
    std::filesystem::path data_dir;
    std::vector<node_address> nodes;             // every member, this node included
    std::chrono::milliseconds tick_duration{10}; // one Raft tick (section 5.2)
};

// The I/O shell around one replica (section 5.1): a timer turns into tick(), datagrams into receive(), and the output
// into datagrams. No Raft logic lives here, only plumbing. Everything runs on one thread (section 5.4).
class host {
public:
    // The socket comes in bound: tests bind to port 0 first and build the address table from the ports the OS chose.
    host(asio::any_io_executor executor, host_config cfg, udp_transport transport);
    host(const host&) = delete; // the coroutines refer to this object
    host& operator=(const host&) = delete;
    host(host&&) = delete;
    host& operator=(host&&) = delete;
    ~host() = default;

    // Starts the loops. An error inside them, such as a failed disk write, ends io_context::run() with an exception.
    void start();
    // Closes the socket and cancels the timer; the loops end. The storage stays as it is, like after a crash.
    void stop();

    [[nodiscard]] const raft::node& node() const;

private:
    asio::awaitable<void> tick_loop();
    asio::awaitable<void> receive_loop();
    void spawn(asio::awaitable<void> loop);
    void flush(); // sends what the replica produced
    [[nodiscard]] bool from_member(raft::node_id id, const asio::ip::udp::endpoint& sender) const;
    void log_changes();

    asio::any_io_executor executor_;
    host_config cfg_;
    std::map<raft::node_id, asio::ip::udp::endpoint> raft_endpoints_;
    // Declared in this order on purpose: members are built top to bottom and destroyed bottom to top, and the
    // replica keeps a pointer to the storage.
    storage::file_storage storage_;
    replica replica_;
    udp_transport transport_;
    asio::steady_timer timer_;
    bool stopped_ = false;
    raft::role last_role_ = raft::role::follower;
    raft::term_t last_term_ = 0;
};

} // namespace hammurabi::net

#endif // HAMMURABI_NET_HOST_H
