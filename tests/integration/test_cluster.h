#ifndef HAMMURABI_TESTS_INTEGRATION_TEST_CLUSTER_H
#define HAMMURABI_TESTS_INTEGRATION_TEST_CLUSTER_H

#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/host.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <support/temp_dir.h>

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace hammurabi::testing {

// Real hosts on localhost, all in one io_context on this thread, each with its own data directory.
class test_cluster {
public:
    explicit test_cluster(std::size_t size) : stopped_(size, false) {
        // Bind every socket first, to port 0: only then are the ports known that go into everyone's address table.
        std::vector<net::udp_transport> transports;
        std::vector<asio::ip::tcp::acceptor> acceptors;
        for (std::size_t i = 0; i < size; ++i) {
            transports.emplace_back(io_.get_executor(), asio::ip::udp::endpoint{asio::ip::address_v4::loopback(), 0});
            acceptors.emplace_back(io_, asio::ip::tcp::endpoint{asio::ip::address_v4::loopback(), 0});
            nodes_.push_back(net::node_address{.id = static_cast<raft::node_id>(i + 1),
                                               .host = asio::ip::address_v4::loopback(),
                                               .raft_port = transports.back().local_endpoint().port(),
                                               .client_port = acceptors.back().local_endpoint().port()});
        }
        for (std::size_t i = 0; i < size; ++i) {
            dirs_.push_back(std::make_unique<temp_dir>());
            hosts_.push_back(
                std::make_unique<net::host>(io_.get_executor(),
                                            net::host_config{.self = nodes_[i].id,
                                                             .data_dir = dirs_[i]->path(),
                                                             .nodes = nodes_,
                                                             .bootstrap = true,
                                                             .tick_duration = std::chrono::milliseconds{5}},
                                            std::move(transports[i]), std::move(acceptors[i])));
        }
        for (auto& h : hosts_) {
            h->start();
        }
    }
    test_cluster(const test_cluster&) = delete;
    test_cluster& operator=(const test_cluster&) = delete;
    test_cluster(test_cluster&&) = delete;
    test_cluster& operator=(test_cluster&&) = delete;
    ~test_cluster() {
        for (auto& h : hosts_) {
            h->stop();
        }
        io_.restart();
        io_.run_for(std::chrono::milliseconds{20}); // let the loops see the cancellation and end
    }

    // Runs the io_context until condition holds, at most for timeout.
    bool run_until(const std::function<bool()>& condition, std::chrono::milliseconds timeout) {
        io_.restart();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            io_.run_for(std::chrono::milliseconds{5});
            if (condition()) {
                return true;
            }
        }
        return false;
    }

    // The node in the leader role with the highest term, among the running hosts.
    [[nodiscard]] std::optional<raft::node_id> leader() const {
        std::optional<raft::node_id> result;
        raft::term_t best = 0;
        for (std::size_t i = 0; i < hosts_.size(); ++i) {
            const auto& n = hosts_[i]->node();
            if (!stopped_[i] && n.current_role() == raft::role::leader && n.current_term() >= best) {
                result = nodes_[i].id;
                best = n.current_term();
            }
        }
        return result;
    }

    // The leader, or the test fails here.
    [[nodiscard]] raft::node_id require_leader() const {
        if (const auto l = leader()) {
            return *l;
        }
        FAIL("no leader");
        return {}; // unreachable: FAIL throws, but the compiler can't see that
    }

    void stop(raft::node_id id) {
        hosts_.at(id - 1)->stop();
        stopped_[id - 1] = true;
    }

    // Starts one more host, with the next id and without bootstrap: a new server that waits until a leader adds it
    // (section 5.14). Only its own address goes into its host_config.
    net::node_address add_host() {
        net::udp_transport transport{io_.get_executor(), asio::ip::udp::endpoint{asio::ip::address_v4::loopback(), 0}};
        asio::ip::tcp::acceptor acceptor{io_, asio::ip::tcp::endpoint{asio::ip::address_v4::loopback(), 0}};
        const net::node_address node{.id = static_cast<raft::node_id>(nodes_.size() + 1),
                                     .host = asio::ip::address_v4::loopback(),
                                     .raft_port = transport.local_endpoint().port(),
                                     .client_port = acceptor.local_endpoint().port()};
        nodes_.push_back(node);
        stopped_.push_back(false);
        dirs_.push_back(std::make_unique<temp_dir>());
        hosts_.push_back(std::make_unique<net::host>(io_.get_executor(),
                                                     net::host_config{.self = node.id,
                                                                      .data_dir = dirs_.back()->path(),
                                                                      .nodes = {node},
                                                                      .tick_duration = std::chrono::milliseconds{5}},
                                                     std::move(transport), std::move(acceptor)));
        hosts_.back()->start();
        return node;
    }

    [[nodiscard]] const net::host& host(raft::node_id id) const { return *hosts_.at(id - 1); }
    [[nodiscard]] const std::vector<net::node_address>& nodes() const { return nodes_; }
    [[nodiscard]] asio::ip::tcp::endpoint client_endpoint(raft::node_id id) const {
        return nodes_.at(id - 1).client_endpoint();
    }
    // Some node that is up and not the leader.
    [[nodiscard]] raft::node_id require_follower() const {
        const auto l = require_leader();
        for (const auto& n : nodes_) {
            if (n.id != l && !stopped_[n.id - 1]) {
                return n.id;
            }
        }
        FAIL("no follower");
        return {};
    }
    asio::io_context& io() { return io_; }

private:
    std::vector<bool> stopped_; // first: the constructor initializes it before the body runs
    asio::io_context io_;
    std::vector<net::node_address> nodes_;
    std::vector<std::unique_ptr<temp_dir>> dirs_; // temp_dir does not move
    std::vector<std::unique_ptr<net::host>> hosts_;
};

} // namespace hammurabi::testing

#endif // HAMMURABI_TESTS_INTEGRATION_TEST_CLUSTER_H
