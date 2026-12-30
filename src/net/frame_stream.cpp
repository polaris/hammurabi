#include "hammurabi/net/frame_stream.h"

#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/buffer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <hammurabi/net/log.h>
#include <hammurabi/wire/codec.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <system_error>
#include <utility>
#include <vector>

namespace hammurabi::net {

frame_stream::frame_stream(asio::ip::tcp::socket socket) : socket_{std::move(socket)} {}

asio::awaitable<std::expected<std::vector<std::byte>, frame_error>> frame_stream::read() {
    if (failed_) {
        // Don't touch the socket again. On Linux a second read after end-of-file would wait forever: Asio's epoll
        // reactor takes a read of 0 bytes as "nothing left" and waits for the next readiness event, which never comes.
        co_return std::unexpected(frame_error::closed);
    }
    const auto fail = [this](frame_error error) {
        failed_ = true;
        return std::unexpected(error);
    };
    // as_tuple: errors arrive as values. async_read completes only when the whole buffer is full, or on an error.
    std::array<std::byte, sizeof(std::uint32_t)> header{};
    const auto [header_error, header_bytes] =
        co_await asio::async_read(socket_, asio::buffer(header), asio::as_tuple(asio::use_awaitable));
    if (header_error) {
        co_return fail(frame_error::closed);
    }
    wire::reader reader{header};
    const std::size_t length = reader.u32();
    if (length > max_frame_bytes) {
        // Checked before allocating: a header that announces 1 GB costs us nothing.
        co_return fail(frame_error::too_large);
    }
    std::vector<std::byte> payload(length);
    const auto [payload_error, payload_bytes] =
        co_await asio::async_read(socket_, asio::buffer(payload), asio::as_tuple(asio::use_awaitable));
    if (payload_error) {
        co_return fail(frame_error::closed);
    }
    co_return payload;
}

asio::awaitable<bool> frame_stream::write(std::vector<std::byte> payload) {
    wire::writer header;
    header.u32(wire::wire_length(payload.size()));
    const auto header_bytes = std::move(header).take();
    // Header and payload in one call (a "gather" write): no copy into a combined buffer.
    const std::array<asio::const_buffer, 2> buffers{asio::buffer(header_bytes), asio::buffer(payload)};
    const auto [error, written] = co_await asio::async_write(socket_, buffers, asio::as_tuple(asio::use_awaitable));
    co_return !error;
}

void frame_stream::close() {
    std::error_code error;
    if (socket_.close(error)) {
        log::debug("close: {}", error.message()); // harmless: the socket is unusable either way
    }
}

asio::ip::tcp::endpoint frame_stream::remote_endpoint() const {
    std::error_code error;
    auto endpoint = socket_.remote_endpoint(error);
    return error ? asio::ip::tcp::endpoint{} : endpoint;
}

} // namespace hammurabi::net
