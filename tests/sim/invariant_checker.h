#ifndef HAMMURABI_SIM_INVARIANT_CHECKER_H
#define HAMMURABI_SIM_INVARIANT_CHECKER_H

#include "sim/types.h"

#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <map>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace hammurabi::sim {

struct invariant_violation : std::logic_error {
    using std::logic_error::logic_error;
};

// A node's log as the checker sees it: a snapshot, then the entries after it (step 10.4). Without a snapshot,
// snapshot_index is 0 and the entries start at index 1.
struct log_view {
    raft::log_index snapshot_index = 0;
    raft::term_t snapshot_term = 0; // the term of the entry at snapshot_index
    // The configuration at snapshot_index (step 11.4). Empty on a node that joined and has no snapshot yet; nullptr
    // where a test builds a view without one.
    const raft::configuration* snapshot_config = nullptr;
    std::span<const raft::log_entry> entries{};

    [[nodiscard]] raft::log_index last_index() const { return snapshot_index + entries.size(); }
    // For snapshot_index < index <= last_index() only: below, the entries are gone.
    [[nodiscard]] const raft::log_entry& at(raft::log_index index) const { return entries[index - snapshot_index - 1]; }
};

[[nodiscard]] log_view view_of(const raft::node& n);

class invariant_checker {
public:
    // Called by the cluster after each step, for each node currently in the leader role. Checks Election Safety,
    // and Leader Completeness the first time a term's leader is seen.
    void observe_leader(raft::node_id id, raft::term_t term, const log_view& log, tick_t now);

    // Called with the entries a node hands out as committed. Checks State Machine Safety.
    void observe_committed(raft::node_id id, const std::vector<std::pair<raft::log_index, raft::log_entry>>& committed);

    // Checks Log Matching between the logs of nodes a and b, on the indexes both still hold.
    static void check_log_matching(raft::node_id a, const log_view& a_log, raft::node_id b, const log_view& b_log);

    // Called by the cluster after each step, for each node that is up. Checks that consecutive configurations in the
    // node's log, the snapshot's first, differ in at most one voter (section 5.14).
    void check_configurations(raft::node_id id, const log_view& log);

    // How many committed entries of this kind the checker has seen, each index once.
    [[nodiscard]] std::size_t committed_count(raft::entry_kind kind) const;

private:
    struct leadership {
        raft::node_id id;
        tick_t since;
    };

    void check_leader_completeness(raft::node_id id, raft::term_t term, const log_view& log) const;

    std::map<raft::term_t, leadership> leader_of_term_;

    struct handout {
        raft::node_id by{};
        raft::log_entry entry;
    };

    std::map<raft::log_index, handout> committed_;

    // Configuration entries already checked against the configuration before them, by index and term. By Log
    // Matching, every log that holds the same index and term has the same configurations up to there, so the check
    // holds for it too.
    std::map<std::pair<raft::log_index, raft::term_t>, raft::configuration> configurations_;
};

} // namespace hammurabi::sim

#endif // HAMMURABI_SIM_INVARIANT_CHECKER_H
