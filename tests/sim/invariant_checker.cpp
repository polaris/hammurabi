#include "sim/invariant_checker.h"

#include <hammurabi/raft/format.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <map>
#include <ranges>

namespace hammurabi::sim {

log_view view_of(const raft::node& n) {
    return {.snapshot_index = n.snapshot_index(), .snapshot_term = n.snapshot_term(), .entries = n.log()};
}

void invariant_checker::observe_leader(raft::node_id id, raft::term_t term, const log_view& log, tick_t now) {
    const auto [it, inserted] = leader_of_term_.try_emplace(term, leadership{.id = id, .since = now});
    if (!inserted && it->second.id != id) {
        throw invariant_violation(std::format("Election Safety violated: node {} is leader in term {} at t={}, "
                                              "but node {} has been leader in term {} since t={}",
                                              id, term, now, it->second.id, term, it->second.since));
    }
    if (inserted) {
        check_leader_completeness(id, term, log);
    }
}

void invariant_checker::observe_committed(raft::node_id id,
                                          const std::vector<std::pair<raft::log_index, raft::log_entry>>& committed) {
    for (const auto& [index, entry] : committed) {
        const auto [it, inserted] = committed_.try_emplace(index, handout{.by = id, .entry = entry});
        if (!inserted && it->second.entry != entry) {
            throw invariant_violation(std::format("State Machine Safety violated: node {} hands out {} at index {}, "
                                                  "but node {} handed out {} there",
                                                  id, entry, index, it->second.by, it->second.entry));
        }
    }
}

void invariant_checker::check_log_matching(raft::node_id a, const log_view& a_log, raft::node_id b,
                                           const log_view& b_log) {
    // Only the indexes both logs still hold. Below a snapshot the entries are gone; they were all committed, and
    // State Machine Safety covers those.
    const auto first = std::max(a_log.snapshot_index, b_log.snapshot_index) + 1;
    // The highest index at which both logs hold an entry of the same term. The property is inductive, so comparing
    // everything from first up to this one index covers every lower matching pair as well.
    auto anchor = std::min(a_log.last_index(), b_log.last_index());
    while (anchor >= first && a_log.at(anchor).term != b_log.at(anchor).term) {
        --anchor;
    }
    for (auto i = first; i <= anchor; ++i) {
        if (a_log.at(i) != b_log.at(i)) {
            throw invariant_violation(std::format("Log Matching violated: nodes {} and {} both have term {} at index "
                                                  "{}, but differ at index {}: {} vs. {}",
                                                  a, b, a_log.at(anchor).term, anchor, i, a_log.at(i), b_log.at(i)));
        }
    }
}

std::size_t invariant_checker::committed_count(raft::entry_kind kind) const {
    return static_cast<std::size_t>(
        std::ranges::count(committed_ | std::views::values, kind, [](const handout& h) { return h.entry.kind; }));
}

void invariant_checker::check_leader_completeness(raft::node_id id, raft::term_t term, const log_view& log) const {
    // Entries below the snapshot are gone: only committed ones are compacted, and the snapshot holds their effect.
    for (const auto& [index, h] : std::ranges::subrange(committed_.lower_bound(log.snapshot_index), committed_.end())) {
        if (index > log.last_index()) {
            throw invariant_violation(std::format("Leader Completeness violated: node {} became leader in term {} "
                                                  "with a log up to index {}, but node {} handed out index {} as "
                                                  "committed",
                                                  id, term, log.last_index(), h.by, index));
        }
        if (index == log.snapshot_index) {
            // The snapshot still knows the term of its last entry.
            if (log.snapshot_term != h.entry.term) {
                throw invariant_violation(std::format("Leader Completeness violated: node {} became leader in term "
                                                      "{} with a snapshot up to index {} of term {}, but node {} "
                                                      "handed out {} there",
                                                      id, term, index, log.snapshot_term, h.by, h.entry));
            }
            continue;
        }
        if (log.at(index) != h.entry) {
            throw invariant_violation(std::format("Leader Completeness violated: node {} became leader in term {} "
                                                  "with {} at index {}, but node {} handed out {} there",
                                                  id, term, log.at(index), index, h.by, h.entry));
        }
    }
}

} // namespace hammurabi::sim
