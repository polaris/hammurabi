#ifndef HAMMURABI_KV_FORMAT_H
#define HAMMURABI_KV_FORMAT_H

#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>

#include <format>
#include <optional>
#include <string>
#include <utility>
#include <variant>

// std::formatters for operations, commands, requests, replies and responses: readable test failures now, CLI output
// later. Strings are printed in quotes, so an empty value is visible. ("{:?}" would escape them, but GCC 14 lacks it.)
namespace hammurabi::kv::detail {

struct no_spec_formatter {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
};

inline std::string quoted(const std::optional<std::string>& s) {
    return s ? std::format("\"{}\"", *s) : std::string{"absent"};
}

} // namespace hammurabi::kv::detail

template<>
struct std::formatter<hammurabi::kv::get> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::get& op, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Get{{\"{}\"}}", op.key);
    }
};

template<>
struct std::formatter<hammurabi::kv::put> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::put& op, std::format_context& ctx) const {
        return std::format_to(ctx.out(), R"(Put{{"{}"="{}"}})", op.key, op.value);
    }
};

template<>
struct std::formatter<hammurabi::kv::remove> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::remove& op, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Remove{{\"{}\"}}", op.key);
    }
};

template<>
struct std::formatter<hammurabi::kv::cas> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::cas& op, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Cas{{\"{}\": {}→\"{}\"}}", op.key, hammurabi::kv::detail::quoted(op.expected),
                              op.desired);
    }
};

template<>
struct std::formatter<hammurabi::kv::register_client> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::register_client& /*op*/, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "RegisterClient");
    }
};

template<>
struct std::formatter<hammurabi::kv::operation> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::operation& op, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& o) { return std::format_to(ctx.out(), "{}", o); }, op);
    }
};

template<>
struct std::formatter<hammurabi::kv::request> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::request& req, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Request{{client {}, seq {}, {}}}", req.client_id, req.sequence, req.op);
    }
};

template<>
struct std::formatter<hammurabi::kv::add_member> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::add_member& req, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "AddMember{{{}, raft {}, clients {}}}", req.id, req.raft_address,
                              req.client_address);
    }
};

template<>
struct std::formatter<hammurabi::kv::remove_member> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::remove_member& req, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "RemoveMember{{{}}}", req.id);
    }
};

template<>
struct std::formatter<hammurabi::kv::get_members> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::get_members& /*req*/, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "GetMembers");
    }
};

template<>
struct std::formatter<hammurabi::kv::admin_request> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::admin_request& req, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& r) { return std::format_to(ctx.out(), "{}", r); }, req);
    }
};

template<>
struct std::formatter<hammurabi::kv::client_request> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::client_request& req, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& r) { return std::format_to(ctx.out(), "{}", r); }, req);
    }
};

template<>
struct std::formatter<hammurabi::kv::command> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::command& cmd, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Command{{client {}, seq {}, {}}}", cmd.client_id, cmd.sequence, cmd.op);
    }
};

template<>
struct std::formatter<hammurabi::kv::status> : hammurabi::kv::detail::no_spec_formatter {
    auto format(hammurabi::kv::status s, std::format_context& ctx) const {
        using enum hammurabi::kv::status;
        switch (s) {
            case ok:
                return std::format_to(ctx.out(), "ok");
            case not_found:
                return std::format_to(ctx.out(), "not_found");
            case cas_failed:
                return std::format_to(ctx.out(), "cas_failed");
        }
        return std::format_to(ctx.out(), "status({})", std::to_underlying(s)); // a value outside the enum
    }
};

template<>
struct std::formatter<hammurabi::kv::result> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::result& r, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Result{{{}, {}}}", r.code, hammurabi::kv::detail::quoted(r.value));
    }
};

template<>
struct std::formatter<hammurabi::kv::registered> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::registered& r, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "Registered{{{}}}", r.client_id);
    }
};

template<>
struct std::formatter<hammurabi::kv::reply> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::reply& r, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& x) { return std::format_to(ctx.out(), "{}", x); }, r);
    }
};

template<>
struct std::formatter<hammurabi::kv::not_leader> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::not_leader& n, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "NotLeader{{{}}}", hammurabi::kv::detail::quoted(n.leader_address));
    }
};

template<>
struct std::formatter<hammurabi::kv::rejection> : hammurabi::kv::detail::no_spec_formatter {
    auto format(hammurabi::kv::rejection r, std::format_context& ctx) const {
        using enum hammurabi::kv::rejection;
        switch (r) {
            case too_large:
                return std::format_to(ctx.out(), "Rejected{{too_large}}");
            case malformed:
                return std::format_to(ctx.out(), "Rejected{{malformed}}");
            case session_expired:
                return std::format_to(ctx.out(), "Rejected{{session_expired}}");
            case change_in_progress:
                return std::format_to(ctx.out(), "Rejected{{change_in_progress}}");
            case invalid_change:
                return std::format_to(ctx.out(), "Rejected{{invalid_change}}");
        }
        return std::format_to(ctx.out(), "Rejected{{{}}}", std::to_underlying(r)); // a value outside the enum
    }
};

template<>
struct std::formatter<hammurabi::kv::member> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::member& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "{}{{raft {}, clients {}}}{}", m.id, m.raft_address, m.client_address,
                              m.voter ? "" : " (learner)");
    }
};

template<>
struct std::formatter<hammurabi::kv::members> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::members& m, std::format_context& ctx) const {
        auto out = std::format_to(ctx.out(), "Members{{");
        for (bool first = true; const auto& x : m.list) {
            out = std::format_to(out, "{}{}", first ? "" : ", ", x);
            first = false;
        }
        return std::format_to(out, "}}{}", m.change_pending ? " (change pending)" : "");
    }
};

template<>
struct std::formatter<hammurabi::kv::response> : hammurabi::kv::detail::no_spec_formatter {
    auto format(const hammurabi::kv::response& resp, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& r) { return std::format_to(ctx.out(), "{}", r); }, resp);
    }
};

#endif // HAMMURABI_KV_FORMAT_H
