#include <CLI/CLI.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/use_future.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/client.h>
#include <hammurabi/net/log.h>
#include <hammurabi/replica/replica.h>
#include <hammurabi/version.h>

#include <chrono>
#include <cstdio>
#include <exception>
#include <format>
#include <optional>
#include <print>
#include <ranges>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace hammurabi;

// Exit codes, so that scripts can tell the cases apart. CLI11 uses its own codes (100 and up) for usage errors.
constexpr int exit_ok = 0;
constexpr int exit_negative = 1; // executed, but the answer is no: not found, or the cas did not match
constexpr int exit_failed = 2;   // not executed, or nobody knows: no server answered, or the answer was lost

struct cli_options {
    std::string servers = "127.0.0.1:8001,127.0.0.1:8002,127.0.0.1:8003"; // the cluster of scripts/cluster.sh
    int timeout_ms = 5000;
    bool verbose = false;
    std::string key;
    std::string value; // put: the value; cas: the new value
    std::optional<std::string> expected;
    bool expect_absent = false;
};

std::vector<asio::ip::tcp::endpoint> parse_servers(std::string_view text) {
    std::vector<asio::ip::tcp::endpoint> servers;
    for (const auto part : text | std::views::split(',')) {
        const auto endpoint = net::parse_endpoint(std::string_view{part});
        if (!endpoint) {
            throw CLI::ValidationError("--servers", endpoint.error());
        }
        servers.push_back(*endpoint);
    }
    return servers;
}

int report(const kv::operation& op, const std::expected<kv::result, net::client_error>& outcome) {
    if (!outcome) {
        std::println(stderr, "error: {}", net::describe(outcome.error()));
        return exit_failed;
    }
    switch (outcome->code) {
        case kv::status::ok:
            if (std::holds_alternative<kv::get>(op)) {
                std::println("{}", outcome->value.value_or(""));
            } else {
                std::println("ok");
            }
            return exit_ok;
        case kv::status::not_found:
            std::println(stderr, "not found");
            return exit_negative;
        case kv::status::cas_failed:
            if (const auto& current = outcome->value) {
                std::println(stderr, "cas failed: the current value is \"{}\"", *current);
            } else {
                std::println(stderr, "cas failed: the key does not exist");
            }
            return exit_negative;
    }
    return exit_failed;
}

int run(const cli_options& options, const std::vector<asio::ip::tcp::endpoint>& servers, const kv::operation& op) {
    net::log::set_name("cli");
    net::log::set_level(options.verbose ? net::log::level::debug : net::log::level::warning);
    asio::io_context io;
    net::client client{io.get_executor(), servers,
                       net::client_options{.timeout = std::chrono::milliseconds{options.timeout_ms}}};
    auto outcome = asio::co_spawn(io, client.execute(op), asio::use_future);
    io.run();
    return report(op, outcome.get());
}

} // namespace

int main(int argc, char** argv) {
    try {
        CLI::App app{"hammurabi-cli: read and write keys in a hammurabi cluster"};
        argv = app.ensure_utf8(argv);
        app.add_flag_callback(
            "--version",
            [] {
                std::println("hammurabi-cli {}", hammurabi::version);
                throw CLI::Success{};
            },
            "Display program version information and exit");

        cli_options options;
        app.add_option("--servers", options.servers, "Client addresses of the nodes, comma-separated HOST:PORT")
            ->capture_default_str();
        app.add_option("--timeout-ms", options.timeout_ms, "Give up after this long, retries included")
            ->capture_default_str()
            ->check(CLI::Range(1, 600'000));
        app.add_flag("--verbose", options.verbose, "Log every attempt");
        app.require_subcommand(1);

        auto* get = app.add_subcommand("get", "Print the value of KEY");
        get->add_option("key", options.key, "The key")->required();

        auto* put = app.add_subcommand("put", "Set KEY to VALUE");
        put->add_option("key", options.key, "The key")->required();
        put->add_option("value", options.value, "The new value")->required();

        auto* del = app.add_subcommand("delete", "Remove KEY");
        del->add_option("key", options.key, "The key")->required();

        auto* cas = app.add_subcommand("cas", "Set KEY to NEW, but only if its value is the expected one");
        cas->add_option("key", options.key, "The key")->required();
        cas->add_option("new", options.value, "The new value")->required();
        auto* expect = cas->add_option("--expect", options.expected, "The value KEY must have now");
        auto* absent = cas->add_flag("--expect-absent", options.expect_absent, "KEY must not exist now");
        expect->excludes(absent);

        kv::operation op;
        std::vector<asio::ip::tcp::endpoint> servers;
        try {
            app.parse(argc, argv);
            servers = parse_servers(options.servers);
            if (get->parsed()) {
                op = kv::get{.key = options.key};
            } else if (put->parsed()) {
                op = kv::put{.key = options.key, .value = options.value};
            } else if (del->parsed()) {
                op = kv::remove{.key = options.key};
            } else {
                if (!options.expected && !options.expect_absent) {
                    throw CLI::RequiredError("cas: --expect VALUE or --expect-absent");
                }
                op = kv::cas{.key = options.key, .expected = options.expected, .desired = options.value};
            }
            // Checked here too, so that a typo does not cost a round trip and a session (section 5.6).
            if (payload_bytes(op) > max_payload_bytes) {
                throw CLI::ValidationError(std::format("key and values have {} bytes, at most {} are allowed",
                                                       payload_bytes(op), max_payload_bytes));
            }
        } catch (const CLI::ParseError& e) {
            return app.exit(e);
        }
        return run(options, servers, op);
    } catch (const std::exception& e) {
        // fputs, not println: printing must not throw again here, on the way out of main.
        std::fputs("error: ", stderr);
        std::fputs(e.what(), stderr);
        std::fputs("\n", stderr);
        return exit_failed;
    }
}
