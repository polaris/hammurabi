#include "sim/invariant_checker.h"

#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/format.h>

#include <algorithm>
#include <cstddef>
#include <format>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

namespace hammurabi::sim {

namespace {

// How many voters are in one configuration and not in the other. The checker counts on its own instead of using
// the node's one_voter_apart: it is meant to catch mistakes in that code too.
std::size_t voters_changed(const raft::configuration& a, const raft::configuration& b) {
    const auto voter_ids = [](const raft::configuration& c) {
        return c.members | std::views::filter(&raft::member::voter) | std::views::transform(&raft::member::id) |
               std::ranges::to<std::vector>(); // ascending, as in every configuration
    };
    std::vector<raft::node_id> changed;
    std::ranges::set_symmetric_difference(voter_ids(a), voter_ids(b), std::back_inserter(changed));
    return changed.size();
}

} // namespace

log_view view_of(const raft::node& n) {
    return {.snapshot_index = n.snapshot_index(),
            .snapshot_term = n.snapshot_term(),
            .snapshot_config = &n.snapshot_configuration(),
            .entries = n.log()};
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

void invariant_checker::check_configurations(raft::node_id id, const log_view& log) {
    // A node that joined did not bootstrap: its snapshot at index 0 holds no members, while every configuration of a
    // cluster has at least one voter. Its first configuration entry has nothing to be compared with, so it is kept
    // here and not recorded as checked.
    const raft::configuration* previous =
        log.snapshot_config != nullptr && !log.snapshot_config->members.empty() ? log.snapshot_config : nullptr;
    std::optional<raft::configuration> first_of_joined;
    for (auto index = log.snapshot_index + 1; index <= log.last_index(); ++index) {
        const auto& entry = log.at(index);
        if (entry.kind != raft::entry_kind::configuration) {
            continue;
        }
        const auto key = std::pair{index, entry.term};
        if (const auto checked = configurations_.find(key); checked != configurations_.end()) {
            previous = &checked->second;
            continue;
        }
        auto config = raft::decode_configuration(entry.data);
        if (!config) {
            throw invariant_violation(
                std::format("node {} holds a configuration at index {} that does not decode", id, index));
        }
        if (previous == nullptr) {
            previous = &first_of_joined.emplace(std::move(*config));
            continue;
        }
        if (voters_changed(*previous, *config) > 1) {
            throw invariant_violation(std::format("Membership violated: node {} has {} at index {} right after {}: "
                                                  "they differ in more than one voter",
                                                  id, *config, index, *previous));
        }
        previous = &configurations_.try_emplace(key, std::move(*config)).first->second; // map nodes stay put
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
