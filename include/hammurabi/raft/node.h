#ifndef HAMMURABI_RAFT_NODE_H
#define HAMMURABI_RAFT_NODE_H

#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <variant>
#include <vector>

namespace hammurabi::raft {

struct config {
    node_id self = 0;
    // The first configuration of a new cluster (section 5.14). It counts only on an empty storage (term 0, no vote,
    // no snapshot, no entries): the node saves it there as a snapshot at index 0. From then on the storage wins.
    // Without it, a node on an empty storage has no members and waits until a leader sends it the log.
    std::optional<configuration> bootstrap{};
    int election_timeout_ticks = 15; // actual timeout is random in [t, 2t)
    int heartbeat_interval_ticks = 5;
    std::size_t max_append_bytes = 1300; // fits in one 1400-byte datagram (step 4.4)
    std::uint64_t random_seed = 0;
};

struct hard_state {
    term_t term = 0;
    std::optional<node_id> voted_for{};
    bool operator==(const hard_state&) const = default;
};

struct persistent_state {
    hard_state hard{};
    snapshot snap{};
    std::vector<log_entry> log{}; // the entries after snap.last_index
};

class storage {
public:
    storage() = default;
    storage(const storage&) = default;
    storage(storage&&) = default;
    storage& operator=(const storage&) = default;
    storage& operator=(storage&&) = default;
    virtual ~storage() = default;

    [[nodiscard]] virtual persistent_state load() = 0;           // at startup
    virtual void save_hard_state(const hard_state& state) = 0;   // term + vote
    virtual void append(std::span<const log_entry> entries) = 0; // after the current last entry
    virtual void truncate(log_index first_removed) = 0;          // remove this entry and all after it
    // Stores s durably, replacing the previous snapshot, and only then removes the entries up to s.last_index. Later
    // entries stay. s.last_index is higher than the previous snapshot's, except for the initial configuration: a
    // snapshot at index 0 on an empty storage (section 5.14).
    virtual void save_snapshot(const snapshot& s) = 0;
};

class memory_storage final : public storage {
public:
    memory_storage() = default;
    explicit memory_storage(persistent_state initial); // tests can start nodes with a prepared log

    [[nodiscard]] persistent_state load() override;           // at startup
    void save_hard_state(const hard_state& state) override;   // term + vote
    void append(std::span<const log_entry> entries) override; // after the current last entry
    void truncate(log_index first_removed) override;          // remove this entry and all after it
    void save_snapshot(const snapshot& s) override;           // then remove the entries it covers

private:
    persistent_state state_;
};

enum class role : std::uint8_t { follower, candidate, leader };

struct not_leader {
    std::optional<node_id> leader_hint{};
};

struct command_too_large {};

// Why a leader refuses a configuration change (section 5.14).
enum class change_refused : std::uint8_t {
    change_pending,     // rule 2: the previous change is not committed yet
    term_not_committed, // rule 3: no entry of this leader's term is committed yet
    invalid,            // more than one voter differs, no voter is left, the ids are not ascending and unique, or
                        // the entry would not fit into one append_entries
};

using change_error = std::variant<not_leader, change_refused>;

using read_id = std::uint64_t; // chosen by the caller of request_read; names one read

struct output {
    std::vector<envelope> messages{};
    // The snapshot the state machine must start over from: after a restart, or when the leader sent one. It comes
    // before committed on purpose: rebuild the state machine from it, then apply those entries, which all follow
    // it. This order is part of the contract.
    std::optional<snapshot> restore{};
    std::vector<std::pair<log_index, log_entry>> committed{};
    // Reads that may now be answered from the state machine (ReadIndex, section 5.9). They come after committed on
    // purpose: apply those entries first, then answer these reads. This order is part of the contract.
    std::vector<read_id> reads_ready{};
    // Reads this node can no longer confirm, because it stopped being leader. Answer them with not_leader.
    std::vector<read_id> reads_failed{};
};

class node {
public:
    node(config cfg, storage* store); // loads persistent state from store

    void tick();
    void receive(const envelope& env);
    [[nodiscard]] std::expected<log_index, std::variant<not_leader, command_too_large>>
    propose(std::vector<std::byte> command);
    // Asks to confirm that a read now would be linearizable, without writing to the log. The id comes back in
    // reads_ready once a majority has confirmed this node's leadership and the state machine has caught up.
    [[nodiscard]] std::expected<void, not_leader> request_read(read_id id);
    // Appends the next configuration (section 5.14). It may differ from the current one in at most one voter, and
    // takes effect at once (rule 1). Learners are promoted by the leader itself once they have caught up (rule 4).
    [[nodiscard]] std::expected<log_index, change_error> propose_configuration(const configuration& next);
    [[nodiscard]] output take_output();
    // Replaces the entries up to up_to with a snapshot: state is the state machine's state after applying them
    // (section 5.13). Only entries already handed out can be compacted: snapshot_index() < up_to <= the last index
    // handed out in committed.
    void compact(log_index up_to, std::vector<std::byte> state);

    [[nodiscard]] role current_role() const;
    [[nodiscard]] term_t current_term() const;
    [[nodiscard]] std::optional<node_id> leader_hint() const;
    [[nodiscard]] log_index commit_index() const;
    [[nodiscard]] log_index snapshot_index() const { return snapshot_.last_index; } // 0: no snapshot
    [[nodiscard]] term_t snapshot_term() const { return snapshot_.last_term; }      // of the entry at snapshot_index()
    // The configuration at snapshot_index(): empty on a node that joined and has no snapshot yet.
    [[nodiscard]] const configuration& snapshot_configuration() const { return snapshot_.config; }
    [[nodiscard]] log_index last_log_index() const { return snapshot_.last_index + log_.size(); }
    // The entries after the snapshot: log()[k] has index snapshot_index() + 1 + k.
    [[nodiscard]] std::span<const log_entry> log() const;
    [[nodiscard]] node_id id() const { return cfg_.self; }
    // The latest configuration in the log, else the snapshot's: it is in effect as soon as it is appended, committed
    // or not (section 5.14, rule 1).
    [[nodiscard]] const configuration& current_configuration() const { return configuration_; }
    // The index of the entry the current configuration comes from; the snapshot's index if it comes from there.
    [[nodiscard]] log_index configuration_index() const { return configuration_index_; }

private:
    struct follower_state {
        std::optional<node_id> leader;
    };
    struct candidate_state {
        std::set<node_id> votes;
    };
    struct pending_read {
        read_id id;
        log_index read_index; // the commit index when the read arrived
        std::uint64_t round;  // confirmed once a majority has echoed this heartbeat round or a later one
    };
    struct leader_state {
        std::map<node_id, log_index> next_index;
        std::map<node_id, log_index> match_index;
        std::map<node_id, std::uint64_t> snapshot_offset; // peers that get our snapshot: how much they have of it
        std::map<node_id, std::uint64_t> acked_round;     // the highest round each peer echoed in this term
        std::uint64_t round = 0;                          // goes out with every append_entries
        std::vector<read_id> reads_before_commit;         // wait until an entry of this term is committed
        std::deque<pending_read> reads;                   // in arrival order: rounds and read indexes only grow
    };
    struct incoming_snapshot {
        log_index last_index;
        term_t last_term;
        std::uint32_t crc;              // of the whole payload, as the leader announced it
        std::vector<std::byte> payload; // [configuration][state], growing piece by piece
    };

    void handle(node_id from, const request_vote& m);
    void handle(node_id from, const request_vote_reply& m);
    void handle(node_id from, const append_entries& m);
    void handle(node_id from, const append_entries_reply& m);
    void handle(node_id from, const install_snapshot& m);
    void handle(node_id from, const install_snapshot_reply& m);

    // A message from an older term never reaches handle(): reply "no" to requests, drop replies.
    void reject_stale(node_id from, const request_vote& m);
    void reject_stale(node_id from, const request_vote_reply& m);
    void reject_stale(node_id from, const append_entries& m);
    void reject_stale(node_id from, const append_entries_reply& m);
    void reject_stale(node_id from, const install_snapshot& m);
    void reject_stale(node_id from, const install_snapshot_reply& m);

    void adopt_term(term_t term); // higher term seen: new term, no vote, follower (persisted)
    void become_follower(std::optional<node_id> leader);
    void become_candidate();
    void become_leader_if_won();
    void become_leader();
    void reset_election_timer();        // picks a new random timeout
    void send(node_id to, message msg); // appends to out_.messages
    void send_append_entries(node_id peer);
    void send_snapshot_piece(node_id peer); // the piece at the peer's snapshot_offset
    void broadcast_append_entries();
    // Only voters count (section 5.14): for elections, commits and read confirmations.
    [[nodiscard]] std::size_t majority() const { return configuration_.voter_count() / 2 + 1; }
    [[nodiscard]] bool is_voter() const { return configuration_.is_voter(cfg_.self); }
    // Who starts an election when its timer fires: a voter, and a former voter while the configuration that took its
    // vote away is not committed (section 5.14, rule 8).
    [[nodiscard]] bool may_campaign() const;
    [[nodiscard]] std::optional<change_refused> change_blocked() const; // rules 2 and 3
    void maybe_change_members(); // after a match index grew: step down (rule 5) or promote a learner (rule 4)
    // Rule 6: we lead, or have heard from a leader within the minimum election timeout. Then RequestVote is ignored.
    [[nodiscard]] bool hears_from_leader() const;
    // The configuration as of index: the latest configuration entry up to it, else the snapshot's, with the index it
    // comes from.
    [[nodiscard]] std::pair<configuration, log_index> configuration_at(log_index index) const;
    void set_configuration(std::pair<configuration, log_index> latest);
    void sync_peers(); // a leader's maps follow its configuration: who joined gets an entry, who left loses it
    void set_snapshot(snapshot s); // with its encoded configuration and the CRC of the payload
    // From the snapshot's index to the last index; 0 for index 0. Below the snapshot the terms are gone.
    [[nodiscard]] term_t term_at(log_index index) const;
    // Do we have the entry with this index and term? Inside our snapshot every index counts: it is committed.
    [[nodiscard]] bool has_entry(log_index index, term_t term) const;
    void install(snapshot s); // a snapshot from the leader replaces our log (step 10.3)
    void truncate_log_from(log_index index);
    void append_to_log(std::span<const log_entry> entries); // persisted, then added to log_
    void advance_commit_index(log_index index);
    void maybe_advance_commit();
    void start_reads(std::span<const read_id> ids); // one new round for all of them, sent right away
    [[nodiscard]] bool confirmed(const leader_state& leader, std::uint64_t round) const;
    void fail_reads(); // when leadership ends

    config cfg_;
    storage* storage_;
    std::mt19937_64 rng_;
    hard_state hard_;                        // persistent
    snapshot snapshot_;                      // persistent; replaces the entries up to snapshot_.last_index
    std::vector<std::byte> snapshot_config_; // snapshot_.config, encoded: InstallSnapshot sends it before the state
    std::uint32_t snapshot_crc_ = 0;         // of that payload, [configuration][state], sent with every piece
    std::vector<log_entry> log_;  // persistent; entry with index i lives at log_[i - snapshot_.last_index - 1]
    configuration configuration_; // derived from the log and the snapshot; see current_configuration()
    log_index configuration_index_ = 0;
    log_index commit_index_ = 0; // volatile; never below snapshot_.last_index
    log_index handed_out_ = 0;   // volatile; "lastApplied" from the paper (see step 4.3); never below the snapshot
    std::optional<incoming_snapshot> incoming_; // volatile; the pieces so far, kept across terms (section 5.13)
    std::variant<follower_state, candidate_state, leader_state> role_;
    int election_elapsed_ = 0;
    int election_timeout_ = 0;
    int heartbeat_elapsed_ = 0;
    output out_;
};

} // namespace hammurabi::raft

#endif // HAMMURABI_RAFT_NODE_H
