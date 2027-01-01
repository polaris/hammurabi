#include <CLI/CLI.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/signal_set.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/host.h>
#include <hammurabi/net/log.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/version.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <print>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace hammurabi;

struct server_options {
    raft::node_id self = 0;
    std::filesystem::path data_dir;
    std::vector<std::string> node_texts;
    bool bootstrap = false;
    int tick_ms = 10;
    std::uint64_t snapshot_every = net::host_config{}.snapshot_every;
    bool verbose = false;
};

// Every --node parses, the ids are unique, and this node is one of them.
std::vector<net::node_address> parse_members(const server_options& options) {
    std::vector<net::node_address> nodes;
    std::set<raft::node_id> ids;
    for (const auto& text : options.node_texts) {
        const auto node = net::parse_node_address(text);
        if (!node) {
            throw CLI::ValidationError("--node", node.error());
        }
        if (!ids.insert(node->id).second) {
            throw CLI::ValidationError("--node", std::format("node {} is given twice", node->id));
        }
        nodes.push_back(*node);
    }
    if (!ids.contains(options.self)) {
        throw CLI::ValidationError("--id", std::format("node {} is not one of the --node entries", options.self));
    }
    return nodes;
}

int run_server(const server_options& options, const std::vector<net::node_address>& nodes) {
    net::log::set_name(std::format("node {}", options.self));
    net::log::set_level(options.verbose ? net::log::level::debug : net::log::level::info);

    const auto me = *std::ranges::find(nodes, options.self, &net::node_address::id);
    asio::io_context io;
    net::udp_transport transport{io.get_executor(), me.raft_endpoint()};
    asio::ip::tcp::acceptor acceptor{io, me.client_endpoint()}; // opens, binds and listens; throws if the port is taken
    net::host host{io.get_executor(),
                   net::host_config{.self = options.self,
                                    .data_dir = options.data_dir,
                                    .nodes = nodes,
                                    .bootstrap = options.bootstrap,
                                    .tick_duration = std::chrono::milliseconds{options.tick_ms},
                                    .snapshot_every = options.snapshot_every},
                   std::move(transport), std::move(acceptor)};

    asio::signal_set signals{io, SIGINT, SIGTERM};
    signals.async_wait([&](const std::error_code& error, int signal) {
        if (!error) {
            net::log::info("signal {}: stopping", signal);
            host.stop();
            io.stop();
        }
    });

    host.start();
    net::log::info("raft on {}, clients on {}", net::to_string(me.raft_endpoint()),
                   net::to_string(me.client_endpoint()));
    io.run(); // returns after a signal; an error in the host's loops leaves it as an exception
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        CLI::App app{"hammurabi-server: one node of a hammurabi cluster"};
        argv = app.ensure_utf8(argv);
        app.add_flag_callback(
            "--version",
            [] {
                std::println("hammurabi-server {}", hammurabi::version);
                throw CLI::Success{};
            },
            "Display program version information and exit");

        server_options options;
        app.add_option("--id", options.self, "This node's id")->required();
        app.add_option("--data-dir", options.data_dir,
                       "Directory for term, vote, snapshot and log; never share or delete it")
            ->required();
        app.add_option("--node", options.node_texts,
                       "A node as ID=HOST:RAFT_PORT:CLIENT_PORT; this node's own entry says where it listens. With "
                       "--bootstrap, repeat it for every member")
            ->required();
        app.add_flag("--bootstrap", options.bootstrap,
                     "Start a new cluster whose members are the --node entries. Counts only on an empty data "
                     "directory; a server that joins a running cluster starts without it");
        app.add_option("--tick-ms", options.tick_ms, "Length of one Raft tick in milliseconds")
            ->check(CLI::Range(1, 1000));
        app.add_option("--snapshot-every", options.snapshot_every,
                       "Applied entries between two snapshots of the state machine; 0: never")
            ->capture_default_str();
        app.add_flag("--verbose", options.verbose, "Also log debug messages");

        std::vector<net::node_address> nodes;
        try {
            app.parse(argc, argv);
            nodes = parse_members(options);
        } catch (const CLI::ParseError& e) {
            return app.exit(e);
        }
        return run_server(options, nodes);
    } catch (const std::exception& e) {
        // Disk errors end up here, as does a port that is taken: stop rather than guess (section 5.7).
        net::log::error("{}", e.what());
        return 1;
    }
}
