#ifndef HAMMURABI_NET_FRAME_STREAM_H
#define HAMMURABI_NET_FRAME_STREAM_H

#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <vector>

namespace hammurabi::net {

// The largest frame a reader accepts. Requests are far smaller (max_payload_bytes for key and value); the limit only
// keeps a broken or hostile peer from making us allocate gigabytes.
inline constexpr std::size_t max_frame_bytes = std::size_t{64} * 1024;

enum class frame_error : std::uint8_t {
    closed,    // the peer hung up, the connection broke, or the operation was cancelled (a timeout)
    too_large, // the header announced more than max_frame_bytes; the payload was not read
};

// A TCP connection that carries frames: [u32 length, big-endian][payload] (section 5.6). TCP delivers a stream of
// bytes, not messages; the length prefix puts the message boundaries back.
//
// Socket errors come back as values, not exceptions. A client that goes away is normal, and the caller must be able
// to tell it apart from a disk error, which has to stop the server (section 5.7).
class frame_stream {
public:
    explicit frame_stream(asio::ip::tcp::socket socket);

    // The next frame's payload. At most one read() at a time. After the first error every further read() returns
    // frame_error::closed at once: the stream is gone, or out of step after too_large.
    asio::awaitable<std::expected<std::vector<std::byte>, frame_error>> read();
    // false if the connection is gone. At most one write() at a time.
    asio::awaitable<bool> write(std::vector<std::byte> payload);

    // Ends a waiting read() or write() with frame_error::closed or false.
    void close();
    [[nodiscard]] asio::ip::tcp::endpoint remote_endpoint() const; // a default endpoint if not connected

private:
    asio::ip::tcp::socket socket_;
    bool failed_ = false; // a read() has returned an error
};

} // namespace hammurabi::net

#endif // HAMMURABI_NET_FRAME_STREAM_H
