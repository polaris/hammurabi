#ifndef HAMMURABI_RAFT_FORMAT_H
#define HAMMURABI_RAFT_FORMAT_H

#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>

#include <format>
#include <variant>

namespace hammurabi::raft::detail {

struct no_spec_formatter {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
};

} // namespace hammurabi::raft::detail

template<>
struct std::formatter<hammurabi::raft::request_vote> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::request_vote& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "RequestVote{{term={}, last={}/{}}}", m.term, m.last_log_index,
                              m.last_log_term);
    }
};

template<>
struct std::formatter<hammurabi::raft::request_vote_reply> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::request_vote_reply& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "RequestVoteReply{{term={}, {}}}", m.term, m.granted ? "granted" : "denied");
    }
};

template<>
struct std::formatter<hammurabi::raft::append_entries> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::append_entries& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "AppendEntries{{term={}, prev={}/{}, entries={}, commit={}, round={}}}",
                              m.term, m.prev_log_index, m.prev_log_term, m.entries.size(), m.leader_commit, m.round);
    }
};

template<>
struct std::formatter<hammurabi::raft::append_entries_reply> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::append_entries_reply& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "AppendEntriesReply{{term={}, {}, match={}, last={}, round={}}}", m.term,
                              m.success ? "ok" : "rejected", m.match_index, m.last_log_index, m.round);
    }
};

template<>
struct std::formatter<hammurabi::raft::install_snapshot> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::install_snapshot& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "InstallSnapshot{{term={}, snapshot={}/{}, offset={}, size={}, {}, round={}}}",
                              m.term, m.last_index, m.last_term, m.offset, m.data.size(), m.done ? "done" : "more",
                              m.round);
    }
};

template<>
struct std::formatter<hammurabi::raft::install_snapshot_reply> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::install_snapshot_reply& m, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "InstallSnapshotReply{{term={}, snapshot={}, offset={}, {}, round={}}}",
                              m.term, m.last_index, m.offset, m.done ? "done" : "more", m.round);
    }
};

template<>
struct std::formatter<hammurabi::raft::message> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::message& m, std::format_context& ctx) const {
        return std::visit([&ctx](const auto& msg) { return std::format_to(ctx.out(), "{}", msg); }, m);
    }
};

template<>
struct std::formatter<hammurabi::raft::envelope> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::envelope& env, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "{}→{} {}", env.from, env.to, env.msg);
    }
};

template<>
struct std::formatter<hammurabi::raft::log_entry> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::log_entry& e, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "term={} kind={} size={}", e.term,
                              e.kind == hammurabi::raft::entry_kind::noop ? "noop" : "command", e.data.size());
    }
};

template<>
struct std::formatter<hammurabi::raft::snapshot> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::snapshot& s, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "snapshot={}/{} size={}", s.last_index, s.last_term, s.data.size());
    }
};

#endif // HAMMURABI_RAFT_FORMAT_H
