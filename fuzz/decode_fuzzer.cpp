// libFuzzer target for every decoder that sees bytes from outside: datagrams from peers, frames from clients,
// records from the log file (step 9.1), snapshots (step 10.1) and configurations (step 11.1). libFuzzer calls
// LLVMFuzzerTestOneInput with millions of inputs and mutates the ones that reach new code. Address and UB sanitizers
// turn every out-of-bounds read, overflow or giant allocation into a crash, and so does the round-trip check below.
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {

using namespace hammurabi;

// What decodes must encode back to the same bytes. Otherwise a decoder accepts two spellings of one message,
// or ignores some of the bytes it was given.
template<typename Decode, typename Encode>
void check_round_trip(std::span<const std::byte> input, Decode decode, Encode encode) {
    const auto decoded = decode(input);
    if (!decoded) {
        return; // rejected: fine, as long as it did not crash on the way
    }
    if (!std::ranges::equal(encode(*decoded), input)) {
        std::abort(); // libFuzzer saves the input that got here
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto input = std::as_bytes(std::span{data, size});
    check_round_trip(input, raft::decode_envelope, [](const raft::envelope& e) { return raft::encode(e); });
    check_round_trip(input, raft::decode_log_entry, [](const raft::log_entry& e) { return raft::encode(e); });
    check_round_trip(input, raft::decode_configuration, [](const raft::configuration& c) { return raft::encode(c); });
    check_round_trip(input, raft::decode_snapshot_payload, [](const raft::snapshot_payload& p) {
        auto bytes = raft::encode(p.config);
        bytes.insert(bytes.end(), p.state.begin(), p.state.end());
        return bytes;
    });
    check_round_trip(input, kv::decode_request, [](const kv::client_request& r) { return kv::encode(r); });
    check_round_trip(input, kv::decode_response, [](const kv::response& r) { return kv::encode(r); });
    check_round_trip(input, kv::decode_command, [](const kv::command& c) { return kv::encode(c); });
    check_round_trip(
        input, [](std::span<const std::byte> bytes) { return kv::state_machine::restore(bytes); },
        [](const kv::state_machine& sm) { return sm.snapshot(); });
    return 0;
}
