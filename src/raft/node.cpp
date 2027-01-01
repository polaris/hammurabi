#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::raft {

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
    assert(s.last_index > state_.snap.last_index);
    const auto covered = std::min<std::size_t>(s.last_index - state_.snap.last_index, state_.log.size());
    state_.log.erase(state_.log.begin(), state_.log.begin() + static_cast<std::ptrdiff_t>(covered));
    state_.snap = s;
}

node::node(config cfg, storage* store) : cfg_{std::move(cfg)}, storage_(store) {
    assert(cfg_.election_timeout_ticks > 0);
    assert(storage_ != nullptr);

    rng_.seed(cfg_.random_seed);
    auto ps = storage_->load();
    hard_ = ps.hard;
    snapshot_ = std::move(ps.snap);
    log_ = std::move(ps.log);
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
        become_candidate();
    }
}

void node::receive(const envelope& env) {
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

void node::truncate_log_from(log_index index) {
    assert(index > snapshot_.last_index); // the snapshot holds committed entries, which never conflict
    storage_->truncate(index);
    log_.resize(index - snapshot_.last_index - 1);
}

void node::append_to_log(std::span<const log_entry> entries) {
    storage_->append(entries);
    log_.insert(log_.end(), entries.begin(), entries.end());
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
        }
    } else {
        // Go back, but jump straight to the follower's end if its log is short,
        // and never below what we already know matches.
        auto& next = leader->next_index[from];
        next = std::max(it->second + 1, std::min(next - 1, m.last_log_index + 1));
        send_append_entries(from);
    }
}

void node::maybe_advance_commit() {
    const auto& leader = std::get<leader_state>(role_);
    auto matched = leader.match_index | std::views::values | std::ranges::to<std::vector>();
    matched.push_back(last_log_index()); // the leader counts itself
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
    const auto acked =
        std::ranges::count_if(leader.acked_round, [round](const auto& peer) { return peer.second >= round; });
    return 1 + static_cast<std::size_t>(acked) >= majority(); // 1: the leader itself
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

void node::send_append_entries(node_id peer) {
    const auto next_log_index = std::get<leader_state>(role_).next_index.at(peer);
    assert(next_log_index <= last_log_index() + 1);
    if (next_log_index <= snapshot_.last_index) {
        return; // the peer needs entries we have compacted: only a snapshot can help it (step 10.3)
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

void node::broadcast_append_entries() {
    for (const auto peer : cfg_.members) {
        if (peer == cfg_.self) {
            continue;
        }
        send_append_entries(peer);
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
    snapshot next{.last_index = up_to, .last_term = term_at(up_to), .data = std::move(state)};
    storage_->save_snapshot(next); // durable before the entries go (section 5.13)
    log_.erase(log_.begin(), log_.begin() + static_cast<std::ptrdiff_t>(up_to - snapshot_.last_index));
    snapshot_ = std::move(next);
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
    for (const auto peer : cfg_.members) {
        if (peer == cfg_.self) {
            continue;
        }
        const message msg = request_vote{.term = current_term(), .last_log_index = lli, .last_log_term = term_at(lli)};
        send(peer, msg);
    }
    become_leader_if_won();
}

void node::become_leader_if_won() {
    if (const auto* cs = std::get_if<candidate_state>(&role_); cs != nullptr && cs->votes.size() >= majority()) {
        become_leader();
    }
}

void node::become_leader() {
    leader_state ls;
    for (const auto peer : cfg_.members) {
        if (peer == cfg_.self) {
            continue;
        }
        ls.next_index[peer] = last_log_index() + 1;
        ls.match_index[peer] = 0;
    }
    role_ = std::move(ls);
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
