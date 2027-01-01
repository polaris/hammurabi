// Writes one valid encoding of every message kind into a directory: the seed corpus for decode_fuzzer. Starting
// from valid inputs, libFuzzer reaches deep into the decoders within seconds instead of guessing version bytes.
//
//   make_corpus DIR
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <memory>
#include <print>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace hammurabi;

void write_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file{std::fopen(path.c_str(), "wb"), &std::fclose};
    if (!file || std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
        throw std::runtime_error(std::format("cannot write {}", path.string()));
    }
}

std::vector<std::byte> data(std::size_t n) {
    return std::vector<std::byte>(n, std::byte{0x2a});
}

} // namespace

int main(int argc, char** argv) {
    try {
        const std::span args{argv, static_cast<std::size_t>(argc)};
        if (args.size() != 2) {
            std::println(stderr, "usage: make_corpus DIR");
            return 2;
        }
        const std::filesystem::path dir{args[1]};
        std::filesystem::create_directories(dir);
        int n = 0;
        const auto save = [&](std::span<const std::byte> bytes) {
            write_file(dir / std::format("seed-{:02}", n++), bytes);
        };

        const raft::log_entry entry{.term = 3, .kind = raft::entry_kind::command, .data = data(5)};
        const raft::configuration config{
            .members = {
                {.id = 1, .raft_address = "127.0.0.1:7001", .client_address = "127.0.0.1:8001"},
                {.id = 2, .raft_address = "127.0.0.1:7002", .client_address = "127.0.0.1:8002"},
                {.id = 4, .raft_address = "[::1]:7004", .client_address = "[::1]:8004", .voter = false},
            }};
        const raft::log_entry config_entry{
            .term = 3, .kind = raft::entry_kind::configuration, .data = raft::encode(config)};
        save(raft::encode(raft::envelope{
            .from = 1, .to = 2, .msg = raft::request_vote{.term = 3, .last_log_index = 7, .last_log_term = 2}}));
        save(raft::encode(
            raft::envelope{.from = 2, .to = 1, .msg = raft::request_vote_reply{.term = 3, .granted = true}}));
        save(raft::encode(raft::envelope{
            .from = 1,
            .to = 2,
            .msg = raft::append_entries{.term = 3,
                                        .prev_log_index = 6,
                                        .prev_log_term = 2,
                                        .entries = {{.term = 3, .kind = raft::entry_kind::noop}, entry, config_entry},
                                        .leader_commit = 5,
                                        .round = 4}}));
        save(raft::encode(
            raft::envelope{.from = 2,
                           .to = 1,
                           .msg = raft::append_entries_reply{
                               .term = 3, .success = true, .match_index = 8, .last_log_index = 8, .round = 4}}));
        save(raft::encode(raft::envelope{.from = 1,
                                         .to = 2,
                                         .msg = raft::install_snapshot{.term = 3,
                                                                       .last_index = 90,
                                                                       .last_term = 2,
                                                                       .offset = 1300,
                                                                       .data = data(5),
                                                                       .done = true,
                                                                       .crc = 0x12345678,
                                                                       .round = 4}}));
        save(raft::encode(raft::envelope{.from = 2,
                                         .to = 1,
                                         .msg = raft::install_snapshot_reply{
                                             .term = 3, .last_index = 90, .offset = 1305, .done = true, .round = 4}}));
        save(raft::encode(entry));
        save(raft::encode(config_entry));
        save(raft::encode(config));
        auto payload = raft::encode(config); // a snapshot's payload: the configuration, then the state
        const auto state = data(5);
        payload.insert(payload.end(), state.begin(), state.end());
        save(payload);

        const std::vector<kv::operation> ops{
            kv::get{.key = "k"},
            kv::put{.key = "k", .value = "v"},
            kv::remove{.key = "k"},
            kv::cas{.key = "k", .expected = std::nullopt, .desired = "v"},
            kv::cas{.key = "k", .expected = "old", .desired = "new"},
            kv::register_client{},
        };
        for (const auto& op : ops) {
            save(kv::encode(kv::request{.client_id = 7, .sequence = 3, .op = op}));
            save(kv::encode(kv::command{.client_id = 7, .sequence = 3, .op = op}));
        }
        const std::vector<kv::admin_request> admin{
            kv::add_member{.id = 4, .raft_address = "127.0.0.1:7004", .client_address = "127.0.0.1:8004"},
            kv::remove_member{.id = 1},
            kv::get_members{},
        };
        for (const auto& req : admin) {
            save(kv::encode(req));
        }
        const std::vector<kv::response> responses{
            kv::result{.code = kv::status::ok, .value = "v"},
            kv::result{.code = kv::status::cas_failed, .value = std::nullopt},
            kv::registered{.client_id = 7},
            kv::not_leader{.leader_address = "127.0.0.1:8002"},
            kv::not_leader{},
            kv::rejection::too_large,
            kv::rejection::change_in_progress,
            kv::members{
                .list = {{.id = 1, .raft_address = "127.0.0.1:7001", .client_address = "127.0.0.1:8001", .voter = true},
                         {.id = 4, .raft_address = "127.0.0.1:7004", .client_address = "127.0.0.1:8004"}},
                .change_pending = true},
        };
        for (const auto& response : responses) {
            save(kv::encode(response));
        }
        const std::vector<kv::command> history{
            {.op = kv::register_client{}},
            {.client_id = 1, .sequence = 1, .op = kv::put{.key = "k", .value = "v"}},
            {.client_id = 1, .sequence = 2, .op = kv::cas{.key = "k", .expected = "x", .desired = "y"}},
        };
        kv::state_machine sm;
        save(sm.snapshot());
        for (std::uint64_t index = 1; const auto& cmd : history) {
            if (!sm.apply(index++, cmd)) {
                throw std::runtime_error("the state machine rejected the corpus history");
            }
        }
        save(sm.snapshot()); // a key, a session, and a last result with a value (the failed cas)
        std::println("wrote {} seeds to {}", n, dir.string());
        return 0;
    } catch (const std::exception& e) {
        std::fputs("make_corpus: ", stderr); // not println: printing must not throw on the way out of main
        std::fputs(e.what(), stderr);
        std::fputs("\n", stderr);
        return 1;
    }
}
