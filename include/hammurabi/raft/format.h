#ifndef HAMMURABI_RAFT_FORMAT_H
#define HAMMURABI_RAFT_FORMAT_H

#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>

#include <format>
#include <string_view>
#include <variant>

namespace hammurabi::raft::detail {

struct no_spec_formatter {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
};

constexpr std::string_view kind_name(entry_kind kind) {
    switch (kind) {
        case entry_kind::noop:
            return "noop";
        case entry_kind::command:
            return "command";
        case entry_kind::configuration:
            return "configuration";
    }
    return "?";
}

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
        return std::format_to(ctx.out(), "term={} kind={} size={}", e.term, hammurabi::raft::detail::kind_name(e.kind),
                              e.data.size());
    }
};

// "{1, 2, 3, 4 (learner)}"; the addresses are left out.
template<>
struct std::formatter<hammurabi::raft::configuration> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::configuration& c, std::format_context& ctx) const {
        auto out = std::format_to(ctx.out(), "{{");
        for (bool first = true; const auto& m : c.members) {
            out = std::format_to(out, "{}{}{}", first ? "" : ", ", m.id, m.voter ? "" : " (learner)");
            first = false;
        }
        return std::format_to(out, "}}");
    }
};

template<>
struct std::formatter<hammurabi::raft::snapshot> : hammurabi::raft::detail::no_spec_formatter {
    auto format(const hammurabi::raft::snapshot& s, std::format_context& ctx) const {
        return std::format_to(ctx.out(), "snapshot={}/{} members={} size={}", s.last_index, s.last_term, s.config,
                              s.data.size());
    }
};

#endif // HAMMURABI_RAFT_FORMAT_H
