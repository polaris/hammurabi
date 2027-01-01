#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/wire/crc32.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <expected>
#include <functional>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::raft {

namespace {

// The bytes [from, to) of a followed by b, as if the two were one buffer: a piece of [configuration][state].
std::vector<std::byte> slice_of_two(std::span<const std::byte> a, std::span<const std::byte> b, std::size_t from,
                                    std::size_t to) {
    std::vector<std::byte> out;
    out.reserve(to - from);
    if (from < a.size()) {
        const auto part = a.subspan(from, std::min(to, a.size()) - from);
        out.insert(out.end(), part.begin(), part.end());
    }
    if (to > a.size()) {
        const auto start = std::max(from, a.size()) - a.size();
        const auto part = b.subspan(start, to - a.size() - start);
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// The voters of a and b differ in at most one id. Then every majority of one overlaps every majority of the other
// (section 5.14). Learners count for no majority, so they may come and go.
bool one_voter_apart(const configuration& a, const configuration& b) {
    const auto voter_ids = [](const configuration& c) {
        return c.members | std::views::filter(&member::voter) | std::views::transform(&member::id) |
               std::ranges::to<std::vector>(); // ascending, like the members
    };
    std::vector<node_id> differ;
    std::ranges::set_symmetric_difference(voter_ids(a), voter_ids(b), std::back_inserter(differ));
    return differ.size() <= 1;
}

} // namespace

memory_storage::memory_storage(persistent_state initial) : state_{std::move(initial)} {}

persistent_state memory_storage::load() {
    return state_;
}

void memory_storage::save_hard_state(const hard_state& state) {
    state_.hard = state;
}

void memory_storage::append(std::span<const log_entry> entries) {
    state_.log.insert(state_.log.end(), entries.begin(), entries.end());
}

void memory_storage::truncate(log_index first_removed) {
    assert(first_removed > state_.snap.last_index);
    state_.log.resize(first_removed - state_.snap.last_index - 1);
}

void memory_storage::save_snapshot(const snapshot& s) {
    assert(s.last_index > state_.snap.last_index || (s.last_index == 0 && state_.log.empty())); // or the bootstrap
    const auto covered = std::min<std::size_t>(s.last_index - state_.snap.last_index, state_.log.size());
    state_.log.erase(state_.log.begin(), state_.log.begin() + static_cast<std::ptrdiff_t>(covered));
    state_.snap = s;
}

node::node(config cfg, storage* store) : cfg_{std::move(cfg)}, storage_(store) {
    assert(cfg_.election_timeout_ticks > 0);
    assert(storage_ != nullptr);

    rng_.seed(cfg_.random_seed);
    auto ps = storage_->load();
    if (cfg_.bootstrap && ps.hard == hard_state{} && ps.snap == snapshot{} && ps.log.empty()) {
        // A new cluster: the initial configuration becomes a snapshot at index 0, "before the first entry". On any
        // other storage the stored configuration wins (section 5.14).
        ps.snap.config = *cfg_.bootstrap;
        storage_->save_snapshot(ps.snap);
    }
    hard_ = ps.hard;
    set_snapshot(std::move(ps.snap));
    log_ = std::move(ps.log);
    set_configuration(configuration_at(last_log_index()));
    // Only committed entries are ever compacted, so everything up to the snapshot is committed, and the state
    // machine starts from the snapshot (section 5.13).
    commit_index_ = snapshot_.last_index;
    handed_out_ = snapshot_.last_index;
    if (snapshot_.last_index > 0) {
        out_.restore = snapshot_;
    }
    reset_election_timer();
}

void node::tick() {
    if (std::holds_alternative<leader_state>(role_)) {
        if (++heartbeat_elapsed_ >= cfg_.heartbeat_interval_ticks) {
            heartbeat_elapsed_ = 0;
            broadcast_append_entries();
        }
    } else if (++election_elapsed_ >= election_timeout_) {
        if (may_campaign()) {
            become_candidate();
        } else {
            reset_election_timer(); // a learner, or a node outside its configuration, waits for a leader
        }
    }
}

// Rule 8: until the configuration that took our vote away is committed, we may be the only server that can be elected
// (dissertation §4.2.2, Figure 4.6). Say leader 1 of voters {1, 2} appends {2}, then restarts before 2 has the entry.
// 2 still counts on {1, 2} and needs 1's vote, which 1 refuses: 2's log lacks the entry. So 1 must campaign, win with
// 2's vote alone (only voters' votes count, and 1 no longer is one), commit its removal and step down (rule 5). A
// learner's vote never counted: it never campaigns.
bool node::may_campaign() const {
    return is_voter() || (configuration_index_ > commit_index_ &&
                          configuration_at(configuration_index_ - 1).first.is_voter(cfg_.self));
}

void node::receive(const envelope& env) {
    if (std::holds_alternative<request_vote>(env.msg) && hears_from_leader()) {
        return; // rule 6: no new term, no vote, no answer; a removed server cannot depose a working leader
    }
    std::visit(
        [&](const auto& m) {
            if (m.term > hard_.term) {
                adopt_term(m.term); // Figure 2, "Rules for All Servers"
            }
            if (m.term < hard_.term) {
                reject_stale(env.from, m); // Figure 2: "Reply false if term < currentTerm"
                return;
            }
            handle(env.from, m); // from here on: m.term == hard_.term
        },
        env.msg);
}

void node::reject_stale(node_id from, const request_vote& /*m*/) {
    send(from, request_vote_reply{.term = hard_.term, .granted = false});
}

void node::reject_stale(node_id /*from*/, const request_vote_reply& /*m*/) {} // a reply from an old term: drop

void node::reject_stale(node_id from, const append_entries& m) {
    send(from, append_entries_reply{
                   .term = hard_.term,
                   .success = false,
                   .match_index = 0,
                   .last_log_index = last_log_index(),
                   .round = m.round,
               });
}

void node::reject_stale(node_id /*from*/, const append_entries_reply& /*m*/) {} // a reply from an old term: drop

void node::reject_stale(node_id from, const install_snapshot& m) {
    send(from, install_snapshot_reply{.term = hard_.term, .last_index = m.last_index, .round = m.round});
}

void node::reject_stale(node_id /*from*/, const install_snapshot_reply& /*m*/) {} // a reply from an old term: drop

void node::handle(node_id from, const request_vote& m) {
    // §5.4.1: only vote for a candidate whose log is at least as up to date as ours.
    // "Up to date" compares the last term first, then the last index.
    const bool log_ok =
        std::pair{m.last_log_term, m.last_log_index} >= std::pair{term_at(last_log_index()), last_log_index()};
    const bool can_vote = !hard_.voted_for || *hard_.voted_for == from; // "== from": a duplicate request
    const bool grant = can_vote && log_ok;
    if (grant) {
        hard_.voted_for = from;
        storage_->save_hard_state(hard_); // persist BEFORE the reply leaves (section 5.7)
        reset_election_timer();           // don't start a competing election right after voting
    }
    send(from, request_vote_reply{.term = hard_.term, .granted = grant});
}

void node::handle(node_id from, const request_vote_reply& m) {
    if (auto* cs = std::get_if<candidate_state>(&role_); cs != nullptr && m.granted) {
        cs->votes.insert(from);
        become_leader_if_won();
    }
}

void node::handle(node_id from, const append_entries& m) {
    assert(!std::holds_alternative<leader_state>(role_)); // Election Safety: two leaders in one term
    become_follower(from);                                // §5.2: also ends a candidacy in this term

    // 1. Consistency check: do we have the entry the new entries follow? Entries inside our snapshot are committed,
    //    so they are the leader's entries too (Leader Completeness): there is nothing to check (step 10.2).
    if (m.prev_log_index > last_log_index() ||
        (m.prev_log_index >= snapshot_.last_index && term_at(m.prev_log_index) != m.prev_log_term)) {
        send(from, append_entries_reply{
                       .term = hard_.term,
                       .success = false,
                       .match_index = 0,
                       .last_log_index = last_log_index(),
                       .round = m.round, // a "no" still confirms the leader: it is an answer in this term
                   });
        return;
    }

    // 2. Skip entries we already have: those inside our snapshot, and those with the same term. Stop at the first new
    //    or conflicting one.
    auto first_new = m.entries.begin();
    log_index index = m.prev_log_index + 1;
    while (first_new != m.entries.end() && index <= last_log_index() &&
           (index <= snapshot_.last_index || term_at(index) == first_new->term)) {
        ++first_new;
        ++index;
    }
    if (first_new != m.entries.end()) {
        if (index <= last_log_index()) {
            truncate_log_from(index); // conflict: drop it and everything after (persisted)
        }
        append_to_log(std::span{first_new, m.entries.end()}); // persisted, then added to log_
    }

    // 3. Commit what the leader has committed, but only as far as we have verified (step 4.3). Our snapshot counts as
    //    verified: it holds only committed entries.
    const log_index last_verified = std::max(m.prev_log_index + m.entries.size(), snapshot_.last_index);
    advance_commit_index(std::min(m.leader_commit, last_verified));

    send(from, append_entries_reply{
                   .term = hard_.term,
                   .success = true,
                   .match_index = last_verified,
                   .last_log_index = last_log_index(),
                   .round = m.round,
               });
}

void node::handle(node_id from, const install_snapshot& m) {
    assert(!std::holds_alternative<leader_state>(role_)); // Election Safety: two leaders in one term
    become_follower(from);                                // like append_entries: there is a leader in this term
    const auto reply = [&](std::uint64_t offset, bool done) {
        send(from,
             install_snapshot_reply{
                 .term = hard_.term, .last_index = m.last_index, .offset = offset, .done = done, .round = m.round});
    };

    // With the snapshot's last entry we have every entry it replaces (Log Matching): nothing to install.
    if (has_entry(m.last_index, m.last_term)) {
        if (incoming_ && incoming_->last_index <= m.last_index) {
            incoming_.reset();
        }
        reply(0, true);
        return;
    }

    // Collect the pieces in order: a piece must start where the bytes we have of this snapshot end.
    const bool same = incoming_ && incoming_->last_index == m.last_index && incoming_->last_term == m.last_term &&
                      incoming_->crc == m.crc;
    const std::uint64_t have = same ? incoming_->payload.size() : 0;
    if (m.offset != have) {
        reply(have, false); // lost, duplicated or out of order: tell the leader where to go on
        return;
    }
    if (!same) { // the first piece of another snapshot: start over
        incoming_ =
            incoming_snapshot{.last_index = m.last_index, .last_term = m.last_term, .crc = m.crc, .payload = {}};
    }
    incoming_->payload.insert(incoming_->payload.end(), m.data.begin(), m.data.end());
    if (!m.done) {
        reply(incoming_->payload.size(), false);
        return;
    }

    incoming_snapshot complete = std::move(*incoming_); // the last piece: the collection is over either way
    incoming_.reset();
    const auto payload = decode_snapshot_payload(complete.payload); // [configuration][state]
    if (wire::crc32(complete.payload) != complete.crc || !payload) {
        reply(0, false); // the pieces don't add up to the leader's snapshot: start over
        return;
    }
    install(snapshot{.last_index = complete.last_index,
                     .last_term = complete.last_term,
                     .config = payload->config,
                     .data = {payload->state.begin(), payload->state.end()}});
    reply(0, true);
}

bool node::has_entry(log_index index, term_t term) const {
    return index <= snapshot_.last_index || (index <= last_log_index() && term_at(index) == term);
}

void node::install(snapshot s) {
    // We don't have the snapshot's last entry (has_entry), so it is not committed here, and every entry after it
    // follows another history. Those go first: a crash in between must not leave the snapshot followed by them.
    assert(s.last_index > snapshot_.last_index && commit_index_ < s.last_index);
    if (s.last_index < last_log_index()) {
        truncate_log_from(s.last_index + 1);
    }
    storage_->save_snapshot(s); // durable, then the entries it covers go: here, all that are left
    log_.clear();
    set_snapshot(std::move(s));
    set_configuration({snapshot_.config, snapshot_.last_index}); // the log is empty: the snapshot's applies
    commit_index_ = snapshot_.last_index;
    handed_out_ = snapshot_.last_index;
    out_.restore = snapshot_; // the state machine starts over from it
}

void node::truncate_log_from(log_index index) {
    assert(index > snapshot_.last_index); // the snapshot holds committed entries, which never conflict
    storage_->truncate(index);
    log_.resize(index - snapshot_.last_index - 1);
    if (configuration_index_ >= index) {
        set_configuration(configuration_at(last_log_index())); // its entry is gone: the one before applies again
    }
}

void node::append_to_log(std::span<const log_entry> entries) {
    storage_->append(entries);
    log_.insert(log_.end(), entries.begin(), entries.end());
    // In effect at once, committed or not (rule 1): the configuration depends on the log alone, never on commits.
    if (std::ranges::any_of(entries, [](const log_entry& e) { return e.kind == entry_kind::configuration; })) {
        set_configuration(configuration_at(last_log_index()));
    }
}

std::pair<configuration, log_index> node::configuration_at(log_index index) const {
    for (auto i = std::min(index, last_log_index()); i > snapshot_.last_index; --i) {
        const auto& e = log_[i - snapshot_.last_index - 1];
        if (e.kind == entry_kind::configuration) {
            auto config = decode_configuration(e.data);
            assert(config); // entries reach the log only through the codec, which checks them, or from a leader
            return {std::move(config).value_or(configuration{}), i};
        }
    }
    return {snapshot_.config, snapshot_.last_index};
}

void node::set_configuration(std::pair<configuration, log_index> latest) {
    configuration_ = std::move(latest.first);
    configuration_index_ = latest.second;
    sync_peers();
}

void node::sync_peers() {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr) {
        return;
    }
    const auto gone = [this](const auto& peer) { return configuration_.find(peer.first) == nullptr; };
    std::erase_if(leader->next_index, gone);
    std::erase_if(leader->match_index, gone);
    std::erase_if(leader->snapshot_offset, gone);
    std::erase_if(leader->acked_round, gone);
    for (const auto& m : configuration_.members) {
        if (m.id != cfg_.self && !leader->next_index.contains(m.id)) {
            leader->next_index[m.id] = last_log_index() + 1; // optimistic, as for every peer of a new leader
            leader->match_index[m.id] = 0;
        }
    }
}

void node::set_snapshot(snapshot s) {
    snapshot_ = std::move(s);
    snapshot_config_ = encode(snapshot_.config);
    snapshot_crc_ = wire::crc32(snapshot_.data, wire::crc32(snapshot_config_)); // without copying the state
}

void node::advance_commit_index(log_index index) {
    if (index > commit_index_) {
        commit_index_ = index;
    }
}

void node::handle(node_id from, const append_entries_reply& m) {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr) {
        return; // we are no longer leader (replies from other terms never get here, see receive())
    }
    const auto it = leader->match_index.find(from);
    if (it == leader->match_index.end()) {
        return;
    }
    // Success or not, the reply proves that this peer accepted us as leader of this term when it sent it. The
    // round says when that was: only rounds sent after a read arrived can confirm that read.
    auto& acked = leader->acked_round[from];
    acked = std::max(acked, m.round);
    if (m.success) {
        // only on progress: a duplicate reply must not trigger another send
        if (m.match_index > it->second) {
            it->second = m.match_index;
            leader->next_index[from] = std::max(leader->next_index[from], m.match_index + 1);
            maybe_advance_commit();
            if (leader->next_index[from] <= last_log_index()) {
                send_append_entries(from);
            }
            maybe_change_members(); // last: it may end our leadership
        }
    } else {
        // Go back, but jump straight to the follower's end if its log is short,
        // and never below what we already know matches.
        auto& next = leader->next_index[from];
        next = std::max(it->second + 1, std::min(next - 1, m.last_log_index + 1));
        send_append_entries(from);
    }
}

void node::handle(node_id from, const install_snapshot_reply& m) {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr || !leader->match_index.contains(from)) {
        return; // no longer leader, or not from a member
    }
    auto& acked = leader->acked_round[from]; // any answer in this term confirms us, as for append_entries_reply
    acked = std::max(acked, m.round);
    if (m.last_index != snapshot_.last_index || leader->next_index[from] > snapshot_.last_index) {
        return; // about a snapshot we no longer send, or the peer has this one already
    }
    if (m.done) {
        // The peer's log now matches ours up to the snapshot: go on with the entries after it.
        leader->snapshot_offset.erase(from);
        leader->match_index[from] = std::max(leader->match_index[from], m.last_index);
        leader->next_index[from] = m.last_index + 1;
        maybe_advance_commit();
        if (leader->next_index[from] <= last_log_index()) {
            send_append_entries(from);
        }
        maybe_change_members(); // last: it may end our leadership
        return;
    }
    // Only a new offset sends a piece at once: a duplicate reply must not trigger another send. Otherwise the
    // heartbeat resends the piece.
    auto& offset = leader->snapshot_offset[from];
    if (m.offset != offset && m.offset <= snapshot_config_.size() + snapshot_.data.size()) {
        offset = m.offset;
        send_snapshot_piece(from);
    }
}

void node::maybe_advance_commit() {
    const auto& leader = std::get<leader_state>(role_);
    auto matched = leader.match_index |
                   std::views::filter([this](const auto& peer) { return configuration_.is_voter(peer.first); }) |
                   std::views::values | std::ranges::to<std::vector>();
    if (is_voter()) {
        matched.push_back(last_log_index()); // the leader counts itself, if it votes
    }
    if (matched.size() < majority()) {
        return; // no voters at all: nothing can be committed
    }
    std::ranges::sort(matched, std::greater{});
    const log_index candidate = matched[majority() - 1]; // stored on at least a majority
    if (candidate > commit_index_ && term_at(candidate) == hard_.term) {
        commit_index_ = candidate; // §5.4.2: count only current-term entries
        auto& leader_now = std::get<leader_state>(role_);
        if (!leader_now.reads_before_commit.empty()) {
            const auto waiting = std::exchange(leader_now.reads_before_commit, {});
            start_reads(waiting);
        }
    }
}

std::expected<void, not_leader> node::request_read(read_id id) {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr) {
        return std::unexpected{not_leader{.leader_hint = leader_hint()}};
    }
    if (term_at(commit_index_) != hard_.term) {
        // A new leader's commit index may still be behind its predecessor's (section 5.9). Once an entry of this
        // term is committed, usually our no-op a moment from now, everything committed before is known.
        leader->reads_before_commit.push_back(id);
        return {};
    }
    start_reads(std::span{&id, 1});
    return {};
}

void node::start_reads(std::span<const read_id> ids) {
    auto& leader = std::get<leader_state>(role_);
    const auto round = ++leader.round;
    for (const auto id : ids) {
        leader.reads.push_back(pending_read{.id = id, .read_index = commit_index_, .round = round});
    }
    broadcast_append_entries(); // the round goes out now, not at the next heartbeat
}

bool node::confirmed(const leader_state& leader, std::uint64_t round) const {
    const auto acked = std::ranges::count_if(leader.acked_round, [this, round](const auto& peer) {
        return peer.second >= round && configuration_.is_voter(peer.first);
    });
    const std::size_t self = is_voter() ? 1 : 0; // the leader confirms itself, if it votes
    return self + static_cast<std::size_t>(acked) >= majority();
}

void node::fail_reads() {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr) {
        return;
    }
    out_.reads_failed.insert(out_.reads_failed.end(), leader->reads_before_commit.begin(),
                             leader->reads_before_commit.end());
    for (const auto& read : leader->reads) {
        out_.reads_failed.push_back(read.id);
    }
}

std::expected<log_index, std::variant<not_leader, command_too_large>> node::propose(std::vector<std::byte> command) {
    if (current_role() != role::leader) {
        return std::unexpected{not_leader{.leader_hint = leader_hint()}};
    }
    const log_entry e{.term = current_term(), .kind = entry_kind::command, .data = std::move(command)};
    if (encoded_size(e) > cfg_.max_append_bytes) {
        return std::unexpected{command_too_large{}};
    }
    append_to_log(std::span{&e, 1});
    maybe_advance_commit();
    broadcast_append_entries();
    return last_log_index();
}

std::expected<log_index, change_error> node::propose_configuration(const configuration& next) {
    if (current_role() != role::leader) {
        return std::unexpected{not_leader{.leader_hint = leader_hint()}};
    }
    const log_entry e{.term = current_term(), .kind = entry_kind::configuration, .data = encode(next)};
    // What the decoder would refuse (ids not ascending, twice or 0) must not enter our log either: every node must
    // be able to count with the entry the moment it has it.
    if (!decode_configuration(e.data) || next.voter_count() == 0 || !one_voter_apart(configuration_, next) ||
        encoded_size(e) > cfg_.max_append_bytes) {
        return std::unexpected{change_refused::invalid};
    }
    if (const auto blocked = change_blocked()) {
        return std::unexpected{*blocked};
    }
    append_to_log(std::span{&e, 1}); // in effect at once (rule 1); sync_peers adds and drops peers
    maybe_advance_commit();          // fewer voters may commit an entry that is already on enough of them
    broadcast_append_entries();
    return last_log_index();
}

std::optional<change_refused> node::change_blocked() const {
    if (configuration_index_ > commit_index_) {
        return change_refused::change_pending; // rule 2: one change at a time
    }
    if (term_at(commit_index_) != hard_.term) {
        return change_refused::term_not_committed; // rule 3: the 2015 bug, see step 11.2
    }
    return std::nullopt;
}

void node::maybe_change_members() {
    if (configuration_index_ <= commit_index_ && !is_voter()) {
        // Rule 5: our committed configuration no longer counts us. We step down, and as a non-voter we never start
        // an election; the voters elect a new leader after an election timeout.
        become_follower(std::nullopt);
        return;
    }
    if (change_blocked()) {
        return;
    }
    // Rule 4: promote the first learner that has caught up, so that it counts from the start without holding up
    // commits. The leader's maps hold every member but the leader, in ascending order.
    for (const auto& [id, match] : std::get<leader_state>(role_).match_index) {
        if (match >= commit_index_ && !configuration_.is_voter(id)) {
            auto next = configuration_;
            std::ranges::find(next.members, id, &member::id)->voter = true;
            [[maybe_unused]] const auto promoted = propose_configuration(next); // not blocked, one voter more
            assert(promoted.has_value());
            return; // the loop is over: the change may have touched the maps
        }
    }
}

bool node::hears_from_leader() const {
    if (std::holds_alternative<leader_state>(role_)) {
        return true;
    }
    const auto* fs = std::get_if<follower_state>(&role_);
    return fs != nullptr && fs->leader.has_value() && election_elapsed_ < cfg_.election_timeout_ticks;
}

void node::send_append_entries(node_id peer) {
    const auto next_log_index = std::get<leader_state>(role_).next_index.at(peer);
    assert(next_log_index <= last_log_index() + 1);
    if (next_log_index <= snapshot_.last_index) {
        send_snapshot_piece(peer); // the peer needs entries we have compacted: only the snapshot can help
        return;
    }
    const auto prev_log_index = next_log_index - 1;
    const auto pending = std::span(log_).subspan(next_log_index - snapshot_.last_index - 1);
    std::size_t count = 0;
    std::size_t total = 0;
    for (const auto& e : pending) {
        total += encoded_size(e);
        if (count > 0 && total > cfg_.max_append_bytes) {
            break; // count > 0: always send at least one
        }
        ++count;
    }
    const auto batch = pending.first(count);
    message msg = append_entries{
        .term = current_term(),
        .prev_log_index = prev_log_index,
        .prev_log_term = term_at(prev_log_index),
        .entries = batch | std::ranges::to<std::vector>(),
        .leader_commit = commit_index_,
        .round = std::get<leader_state>(role_).round,
    };
    send(peer, std::move(msg));
}

void node::send_snapshot_piece(node_id peer) {
    auto& leader = std::get<leader_state>(role_);
    const auto offset = leader.snapshot_offset[peer]; // 0 when the transfer starts
    // The payload is [configuration][state] (step 11.1); a piece may take bytes from both.
    const auto total = snapshot_config_.size() + snapshot_.data.size();
    assert(offset <= total);
    const auto end = offset + std::min<std::size_t>(cfg_.max_append_bytes, total - offset);
    send(peer, install_snapshot{
                   .term = hard_.term,
                   .last_index = snapshot_.last_index,
                   .last_term = snapshot_.last_term,
                   .offset = offset,
                   .data = slice_of_two(snapshot_config_, snapshot_.data, offset, end),
                   .done = end == total,
                   .crc = snapshot_crc_,
                   .round = leader.round,
               });
}

void node::broadcast_append_entries() {
    for (const auto& m : configuration_.members) { // voters and learners: all of them get the log
        if (m.id != cfg_.self) {
            send_append_entries(m.id);
        }
    }
}

output node::take_output() {
    assert(snapshot_.last_index <= handed_out_ && handed_out_ <= commit_index_ && commit_index_ <= last_log_index());
    const auto fresh = std::span(log_).subspan(handed_out_ - snapshot_.last_index, commit_index_ - handed_out_);
    for (auto [i, entry] : std::views::zip(std::views::iota(handed_out_ + 1), fresh)) {
        out_.committed.emplace_back(i, entry);
    }
    handed_out_ = commit_index_;

    if (auto* leader = std::get_if<leader_state>(&role_)) {
        // In order: a later read has a later round and a read index at least as high, so the first read that is
        // not ready holds up the rest.
        while (!leader->reads.empty() && confirmed(*leader, leader->reads.front().round) &&
               leader->reads.front().read_index <= handed_out_) {
            out_.reads_ready.push_back(leader->reads.front().id);
            leader->reads.pop_front();
        }
    }
    return std::exchange(out_, {});
}

void node::compact(log_index up_to, std::vector<std::byte> state) {
    assert(snapshot_.last_index < up_to && up_to <= handed_out_);
    snapshot next{.last_index = up_to,
                  .last_term = term_at(up_to),
                  .config = configuration_at(up_to).first, // the entry that holds it may be among those that go
                  .data = std::move(state)};
    storage_->save_snapshot(next); // durable before the entries go (section 5.13)
    log_.erase(log_.begin(), log_.begin() + static_cast<std::ptrdiff_t>(up_to - snapshot_.last_index));
    set_snapshot(std::move(next));
    configuration_index_ = std::max(configuration_index_, up_to); // as after a restart: it may come from the snapshot
    if (auto* leader = std::get_if<leader_state>(&role_)) {
        leader->snapshot_offset.clear(); // transfers in progress start over with the new snapshot
    }
    if (incoming_ && incoming_->last_index <= up_to) {
        incoming_.reset(); // we are past the snapshot we were collecting
    }
}

role node::current_role() const {
    if (std::holds_alternative<leader_state>(role_)) {
        return role::leader;
    } else if (std::holds_alternative<follower_state>(role_)) {
        return role::follower;
    }
    return role::candidate;
}

term_t node::current_term() const {
    return hard_.term;
}

std::optional<node_id> node::leader_hint() const {
    if (auto* fs = std::get_if<follower_state>(&role_); fs != nullptr) {
        return fs->leader;
    }
    return std::nullopt;
}

log_index node::commit_index() const {
    return commit_index_;
}

std::span<const log_entry> node::log() const {
    return log_;
}

void node::adopt_term(term_t term) {
    assert(term > hard_.term);
    hard_.term = term;
    hard_.voted_for = std::nullopt;
    storage_->save_hard_state(hard_);
    become_follower(std::nullopt); // the leader of the new term is not known yet
}

void node::become_follower(std::optional<node_id> leader) {
    fail_reads(); // a former leader can no longer confirm them; the client may ask the new one
    reset_election_timer();
    role_ = follower_state{.leader = leader};
}

void node::become_candidate() {
    reset_election_timer();
    role_ = candidate_state{.votes = {cfg_.self}};
    hard_.term += 1;
    hard_.voted_for = cfg_.self;
    storage_->save_hard_state(hard_);
    const auto lli = last_log_index();
    for (const auto& m : configuration_.members) { // only voters' votes count, so only voters are asked
        if (m.id != cfg_.self && m.voter) {
            send(m.id, request_vote{.term = current_term(), .last_log_index = lli, .last_log_term = term_at(lli)});
        }
    }
    become_leader_if_won();
}

void node::become_leader_if_won() {
    const auto* cs = std::get_if<candidate_state>(&role_);
    if (cs == nullptr) {
        return;
    }
    const auto votes = std::ranges::count_if(cs->votes, [this](node_id id) { return configuration_.is_voter(id); });
    if (static_cast<std::size_t>(votes) >= majority()) {
        become_leader();
    }
}

void node::become_leader() {
    role_ = leader_state{};
    sync_peers(); // next_index and match_index for every member but us
    heartbeat_elapsed_ = 0;
    const log_entry e{.term = current_term(), .kind = entry_kind::noop};
    append_to_log(std::span{&e, 1});
    maybe_advance_commit();
    broadcast_append_entries();
}

void node::reset_election_timer() {
    election_elapsed_ = 0;
    const auto span = static_cast<decltype(rng_)::result_type>(cfg_.election_timeout_ticks);
    election_timeout_ = cfg_.election_timeout_ticks + static_cast<int>(rng_() % span);
}

void node::send(node_id to, message msg) {
    out_.messages.push_back(envelope{.from = cfg_.self, .to = to, .msg = std::move(msg)});
}

term_t node::term_at(log_index index) const {
    assert(snapshot_.last_index <= index && index <= last_log_index());
    if (index == snapshot_.last_index) {
        return snapshot_.last_term; // 0 for index 0: an empty snapshot
    }
    return log_[index - snapshot_.last_index - 1].term;
}

} // namespace hammurabi::raft
