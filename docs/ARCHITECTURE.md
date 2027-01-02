# Architecture

This document explains how hammurabi is put together and why. It assumes you know roughly what Raft does; the
[paper](https://raft.github.io/raft.pdf) (Ongaro & Ousterhout, 2014) and Ongaro's
[dissertation](https://github.com/ongardie/dissertation) are the references. [PLAN.md](PLAN.md) has the full
reasoning behind every decision.

## 1. Layers

Each library is a CMake target that links only what it may use, so the compiler enforces the layering: the Raft
core cannot include an Asio header, because Asio is not on its include path.

```
                 hammurabi_wire        bytes ↔ integers and strings, CRC-32
                  ▲           ▲
     hammurabi_raft            hammurabi_kv      Raft node, messages, codec | state machine, commands, client protocol
          ▲      ▲                  ▲
          │      └──── hammurabi_replica          raft::node + kv::state_machine + waiting client requests
          │                     ▲
   hammurabi_storage            │                 file_storage: term, vote, snapshot and log in POSIX files
          ▲                     │
          └──── hammurabi_net ──┘                 Asio: udp_transport, frame_stream, host, client
                    ▲
        hammurabi-server, hammurabi-cli          executables (CLI11)
```

| Layer | Knows about | Does not know about |
|---|---|---|
| `raft::node` | terms, votes, the log, the members and majorities | sockets and what an address means, clocks, files, keys and values |
| `kv::state_machine` | keys, values, sessions | Raft, the network |
| `replica` | which client waits for which log index or read | sockets, threads |
| `net::host` | sockets, timers, coroutines | any Raft rule |

## 2. Sans-I/O: the core only reacts

`raft::node` has five inputs and one output:

```cpp
node.tick();                    // one unit of logical time has passed (10 ms in the server)
node.receive(envelope);         // a message from another node
node.propose(command_bytes);    // append a client command (leader only)
node.request_read(read_id);     // confirm a linearizable read (leader only)
node.compact(index, state);     // replace the log up to index with a snapshot of the state machine

raft::output out = node.take_output();
// out.messages      messages to send
// out.restore       a snapshot to rebuild the state machine from (after a restart or an install), first
// out.committed     newly committed entries, in log order, to apply
// out.reads_ready   reads that may now be answered (after applying out.committed)
// out.reads_failed  reads this node can no longer confirm: it stopped leading
```

The only side effect it performs itself is writing through the `storage` interface, synchronously, while it
handles an event. Messages leave only later, through `take_output()`. So everything a message promises (a vote, an
accepted entry) is on disk before the message exists: "persist before you speak" holds by construction.

**Why:** a test controls every event. There is no sleeping and no flaky timing, and the deterministic simulation
can run a five-node cluster through thousands of faults per second from one seed. The server is a thin shell that
turns a timer into `tick()`, datagrams into `receive()`, and output into datagrams. etcd/raft and TigerBeetle use
the same structure.

Time is counted in **ticks**: the election timeout is random in [15, 30) ticks, the heartbeat interval 5 ticks.
Randomness comes from a `std::mt19937_64` seeded from the config; the server seeds it from `std::random_device`,
the simulation from the test seed.

## 3. The life of a write

`hammurabi-cli put color blue` against three nodes, where node 2 leads:

1. **Client.** `net::client` registers a session first (a `register_client` request through the log; the answer,
   the log index of that entry, is the client id). Then it sends `{client_id, sequence = 1, put color blue}` as a
   length-prefixed TCP frame to some server.
2. **Redirect.** If that server follows, the replica answers `not_leader` with the leader's client address, and
   the client goes there at once.
3. **Host.** `host::serve_client` reads the frame and calls `async_submit`, an Asio operation built with
   `async_initiate`: it hands the request to the replica and suspends the coroutine until the answer exists.
4. **Replica and node.** `replica::submit` checks the session rules and the size limit, encodes a
   `kv::command`, and calls `node.propose`. The node appends the entry, `file_storage` writes it and `fsync`s,
   and the node broadcasts `append_entries` to the followers.
5. **Followers.** Each follower checks that its log matches at `prev_log_index`, appends, `fsync`s, and replies
   with the index it now matches.
6. **Commit.** When a majority (the leader included) stores an entry of the current term, the leader advances its
   commit index. `take_output()` hands the entry out; the replica applies it to the state machine, which checks
   the session: a new sequence number executes, a repeated one returns the stored result.
7. **Answer.** The replica produces `(request id, result)`. `host::flush` finds the waiting handler and *posts*
   it, so the client's coroutine resumes after `flush()` has finished, never inside it. The coroutine writes the
   answer frame.
8. **Followers apply** the entry when the next `append_entries` tells them the new commit index.

If the leader crashes after committing but before answering, the client times out and retries the same
`(client_id, sequence)` at the new leader. The entry is in the new leader's log (Leader Completeness), so the
retry is answered from the session instead of running twice.

## 4. The life of a read (ReadIndex)

`hammurabi-cli get color` sends a get without a session.

1. `replica::submit` calls `node.request_read(id)` instead of proposing anything.
2. If the leader has not yet committed an entry of its own term, the read waits: right after an election, its
   commit index may be behind the old leader's. The no-op the leader appends on election usually commits within
   one round trip.
3. The leader records `read_index = commit_index` and starts a new heartbeat **round**: every `append_entries`
   carries the round number, and every reply echoes it, success or not.
4. Once the leader itself plus enough peers to form a majority have echoed that round or a later one, no newer
   leader can exist: it would have needed votes from a majority, and those voters would have refused this term.
5. Once the state machine has applied up to `read_index`, the read appears in `reads_ready`, and the replica
   answers from its map.

A leader cut off from the majority never gets its round confirmed, so it never answers a read. Its client times
out and asks another server. If the leader learns about a newer term, it fails its waiting reads with
`not_leader`. The simulation shows the difference: answering reads straight from the leader's map fails the
linearizability check for some seeds, ReadIndex passes all of them.

## 5. Persistence and file format

Each node has a data directory with four files:

| File | Content | How it is written |
|---|---|---|
| `hard_state` | `[magic "HMHS"][version][term u64][has_vote][vote u32][crc32]` | write `hard_state.tmp`, `fsync`, `rename`, `fsync` the directory: the old or the new state, never a mix |
| `snapshot` | `[magic "HMSN"][version 2][last index u64][last term u64][configuration][state][crc32]`; the first start of a new cluster writes one at index 0 that holds only the configuration (section 7) | replaced like `hard_state` |
| `log` | header `[magic "HMLG"][version][first index u64][crc32]`, then records `[length u32][crc32 u32][entry]`, entry = `[term u64][kind u8][data]`, kind 1 no-op, 2 command, 3 configuration | append; `fsync` once per batch; truncate to a record boundary on conflict; after a snapshot, rewritten as `log.tmp` and renamed |
| `lock` | empty | `flock` so that two servers cannot share a directory |

At startup, a record that is incomplete or fails its CRC ends the log: everything from there on is cut off and the
file truncated (a **torn write** from a crash in the middle of an append). A hard state or snapshot with a wrong
magic, version or CRC is an error that stops the server, and so is a log without a valid header (logs written
before snapshots existed have none) or a snapshot file of version 1 (written before configurations existed). Any failed write or `fsync` stops it too: afterwards nobody knows what is on
disk.

`save_snapshot` replaces the snapshot file first, then the log with one that starts right after the snapshot,
its records copied byte for byte. A crash in between leaves the new snapshot and the old log, which starts too
early: the header says where it starts, so `load` skips the records the snapshot covers and then replaces the log
itself. The reverse order could leave a gap that no file covers.

Term, vote, snapshot and log are persistent. The commit index starts at the snapshot's index; the key-value map and
the sessions are rebuilt from the snapshot and by replaying the log after it: applying the same entries in the
same order gives the same state.

## 6. Snapshots

Every `snapshot_every` applied entries (server option `--snapshot-every`, default 10 000; 0: never), the replica
hands the node the state machine's bytes, `node.compact(index, state)`. The node saves the snapshot, drops the
entries it covers, and keeps the index and term of the last one: the consistency check of the next entry and the
election rule need them.

```
before   [1|t1][2|t1][3|t2][4|t3][5|t3][6|t3][7|t4][8|t4]
after    [snapshot: state after 6, index 6, term 3][7|t4][8|t4]
```

- **Each server compacts on its own.** A snapshot holds only entries that are committed and applied, and those
  never change.
- **Sessions are part of the state.** Without them, a node started from a snapshot would treat retries
  differently from the nodes that applied every entry.
- **InstallSnapshot.** A follower that needs entries the leader has compacted gets the snapshot instead, in pieces
  of at most 1300 bytes, one piece in flight per follower. The pieces are ordinary Raft messages over UDP, so the
  simulation loses, duplicates and reorders them like any other message. The pieces carry the snapshot's
  configuration followed by its state, and a CRC-32 of both guards the reassembly. The follower drops its entries after the snapshot's index, saves the snapshot, and hands it to the
  state machine through `out.restore`.

Limits: the node keeps the snapshot's bytes to send them, so the state is in memory twice; taking a snapshot
pauses the node's one thread; a follower behind the snapshot gets all of it, even if it lacks a few entries.

## 7. Members

Who belongs to the cluster is a **configuration**: a list of members, each with an id, a Raft address, a client
address, and whether it votes. It lives in the log as an entry of its own kind, so every node sees the same changes
in the same order. A node uses the newest configuration in its log, committed or not, and goes back to the one
before if a truncation removes that entry. A snapshot carries the configuration as of its index, because the entry
may be gone.

- **Only voters count.** A majority is a majority of the voters, for elections, commits and read confirmations. A
  learner receives the log but neither votes nor counts, and it never starts an election.
- **The first configuration.** The first start of a new cluster, with `--bootstrap`, turns the `--node` entries
  into a configuration of voters and saves it as a snapshot at index 0 that holds only the configuration. That
  happens only on an empty data directory; from then on the stored configuration wins over the command line. A
  server started without `--bootstrap` on an empty directory has no members and waits for a leader.
- **Addresses are text.** The core never parses them. The host reads the Raft addresses from the node's
  configuration whenever it changes, and the replica takes the leader's client address for redirects from it. At
  startup the host checks that the stored configuration expects it at the addresses of its own `--node` entry, and
  stops otherwise: the others would go on sending to the stored ones.

The leader changes the members itself, one server at a time (dissertation §4.1); PLAN.md, section 5.14, has the
eight rules.

- **One voter at a time.** `propose_configuration` appends a configuration that differs from the current one in at
  most one voter, so every old majority overlaps every new one. It refuses while the previous change is not
  committed (rule 2), and before an entry of the leader's own term is committed (rule 3, the bug Diego Ongaro
  described in 2015).
- **New servers start as learners.** The leader promotes a learner itself once its match index reaches the commit
  index, with an ordinary one-voter change, so an empty server never holds up commits.
- **A leader may remove itself.** It leads until the change is committed, without counting itself, then steps
  down; once it knows that its removal is committed, it never starts an election again.
- **A former voter may still be needed.** If a leader that removed itself loses its leadership before the change
  is committed, the others may still count with the old configuration and need its vote, which it refuses because
  their logs lack the entry (dissertation §4.2.2, Figure 4.6). So a node that was a voter in the configuration
  before its latest one asks for votes until that configuration is committed; its own vote does not count
  (`may_campaign`, rule 8). The membership chaos test found the deadlock this prevents.
- **Removed servers do not disrupt.** A node ignores RequestVote while it leads, or while it has heard from a
  leader within the minimum election timeout (dissertation §4.2.3). A removed server gets no more messages, so as
  long as the leader's heartbeats arrive, its higher term reaches nobody.

An operator changes the members with three **admin requests** in the client protocol (version 2): `add_member`,
`remove_member` and `get_members`, behind `hammurabi-cli add-node`, `remove-node` and `members`, and
`scripts/cluster.sh add` and `remove`.

- **No sessions.** Each request names the state it wants ("node 4 is a member, with these addresses", "node 1 is
  not"), so a retry that finds that state changes nothing. A change is answered once its entry is committed, like
  a command; an added server is a learner at that point and becomes a voter by itself.
- **Only the leader answers.** The replica turns a request into the configuration it asks for. If there is
  nothing to change, it answers `change_in_progress` while the current configuration is not committed, and ok
  after a ReadIndex round otherwise, as it does for `get_members`: a deposed leader must not vouch for a list a
  newer leader has changed. `change_pending` and `term_not_committed` from the core become
  `change_in_progress`, which the client retries until its deadline; `invalid` becomes `invalid_change`.
- **Strangers.** A new server knows no members, and a lagging follower may not know a new leader yet. The host
  therefore accepts datagrams from nodes outside the configuration from any address, remembers where each came
  from (at most 64), and answers there; members must still send from their configured address. The price: a
  misconfigured server of another cluster, under an id that is not a member here, is heard too.
- **Addresses in canonical form.** Only the host parses addresses, so it checks those of `add_member` before the
  replica sees them: each must parse and read exactly as the host writes it (`127.0.0.1:7004`), because addresses
  are compared as text, by the replica and by a server at its next start.

In the simulation, a simulated admin sends these requests like the CLI does, and never gives up. A chaos test
adds and removes servers while nodes crash and the network fails, and the invariant checker makes sure that
consecutive configurations in every log differ in at most one voter. The test acts like an impatient operator:
between one and five members, without waiting for a new server to become a voter, so that its changes overlap
with promotions (rule 2) and clusters of two make a missing rule 8 show. But it removes no member while the
leader's configuration has fewer than two voters, since the last voter cannot be removed. A configuration must
fit into one entry: five members with addresses like `n12` need 112 bytes, so that test raises `max_append_bytes`
to 150 where the other chaos tests use 100.

## 8. Client sessions

| Rule | Why |
|---|---|
| A client registers through the log; its id is the index of the `register_client` entry | unique and identical on every node, without randomness |
| Each request carries `(client_id, sequence)`; a client retries with the same number | a retry is recognizable |
| The state machine stores the last sequence number and result per client | a retry is answered, not executed again |
| An unknown client id gets `session_expired` | an evicted session never leads to a second execution |
| At most 10,000 sessions; the least recently used (by log index) is evicted | memory is bounded, and every node evicts the same one |
| `get` needs no session | it changes nothing, so running it twice is harmless |

## 9. Threads and coroutines

Each server runs everything in one `asio::io_context` on one thread: no mutexes, no data races. Raft does little
work per message; the disk is the limit. The coroutines are:

| Coroutine | Loop |
|---|---|
| `tick_loop` | a steady timer at a fixed rate (`next += tick`), skipping missed ticks after a stall |
| `receive_loop` | one datagram at a time; only from the configured address of the claimed sender |
| `accept_loop` | accepts TCP connections and spawns `serve_client` for each |
| `serve_client` | frame in, `async_submit`, frame out |

All of them are spawned with a completion handler that rethrows exceptions, so a disk error leaves
`io_context::run()` and stops the server. Socket errors, in contrast, are values (`std::expected`, `bool`), so a
client hanging up can never be mistaken for a disk error. While a coroutine is suspended, other code runs and may
change state; the code re-checks what it needs after every `co_await`. No `co_await` stands inside a `?:`: GCC 14
ran one in the last branch of a nested conditional operator in `serve_client` although the condition had picked
another branch (found by the CI of pull request #2).

## 10. How the tests are organized

| Suite | Drives | Checks |
|---|---|---|
| `unit_tests` | single objects | each rule, codec round trips, file formats, torn writes, crashes while compacting |
| `sim_tests` | whole clusters in one process, seeded | the four safety invariants and one voter per membership change in every log, after every step; linearizability of client histories under loss, duplication, delay, partitions, crashes, snapshots and membership changes |
| `integration_tests` | real hosts on localhost sockets | elections, the TCP protocol, the client's failover |
| `scripts/smoke_test.sh` | real processes and signals | writes across a killed leader, a restart, a follower catching up through the leader's snapshot, and a full cluster restart |
| `fuzz/decode_fuzzer` | libFuzzer | no crash, and decode-then-encode gives back the input |

The simulation follows determinism rules: no `std::uniform_int_distribution` (its output differs between standard
libraries), no iteration over unordered containers, no real time.

## 11. Key decisions

| Decision | Reason |
|---|---|
| Sans-I/O Raft core | Deterministic tests of every interleaving; the I/O shell stays small |
| Logical ticks instead of a clock object | The smallest possible clock interface; real time cannot leak into tests |
| Roles as a `std::variant` | Changing role assigns a value; no object deletes itself (the 2019 code's use-after-free) |
| Own binary wire format | About 200 lines, fully understood, easy to fuzz; no Protobuf build cost |
| UDP between servers | Raft tolerates loss, duplication and reordering by itself; no connections to manage |
| TCP with length prefix for clients | One request, one answer; frames over 64 KiB rejected before allocating |
| Persist before you speak | Without it, a restarted node can vote twice in a term or lose committed entries |
| Stop on any disk error | After a failed `fsync` the state on disk is unknown (PostgreSQL's "fsyncgate") |
| Sessions registered through the log | Ids agree on every node; evicted sessions are detected, not re-executed |
| The replica decides when to snapshot; the core gets bytes | Only the replica knows the state; the core stays free of `kv` and of callbacks |
| InstallSnapshot in chunks inside the core, over UDP | The simulation tests lost, duplicated and reordered chunks like any other message |
| Snapshot file first, then a new log whose header names its first index | A crash in between leaves an overlap that `load` cleans up, never a gap |
| Members in configuration entries, in effect when appended | Every node sees the same changes in the same order, and nobody waits for a commit that nodes learn at different times |
| The first configuration as a snapshot at index 0, written only with `--bootstrap` | No index shifts; a new server that lacks a flag waits instead of starting a cluster of its own |
| Addresses in the configuration, as text | A new member's addresses reach everyone through the log; the core stays free of Asio |
| One voter per change, no joint consensus | Old and new majorities overlap by themselves; every change is an ordinary entry, counted with one configuration |
| New servers start as learners, promoted by the leader | An empty voter would hold up commits until it caught up; the leader knows every match index anyway |
| Ignore RequestVote while a leader is heard | One condition in one place keeps removed servers from deposing a working leader |
| A former voter asks for votes until its removal is committed | It may be the only server that can be elected (dissertation Figure 4.6); a former learner was never needed, so it never asks |
| Admin requests in the client protocol, without sessions | A retry finds the requested state and changes nothing; the client's leader search and retries come for free |
| A change is done when its entry is committed | Like a command; waiting for a promotion would tie the answer to how fast a new server catches up |
| The host hears strangers and answers where they sent from | A new server must hear a leader it does not know; the same rule as in the core |
| ReadIndex instead of leases | Correct without assumptions about clock drift |
| One thread per server | No locks; Raft is not CPU-bound |
| Socket errors as values, disk errors as exceptions | The two must never be confused |
| `async_initiate` for waiting on the replica | Asio's standard way to write an operation; works with any completion token |
| Linearizability checker in the simulation | Invariants show Raft is safe; only client histories show the whole system is correct |
| Check the configurations of every log, not only committed ones | A configuration counts from the moment it is appended, so a wrong one could do harm before it is committed |
| The simulated admin never gives up | Admin requests are idempotent, and the chaos test needs a known end state to compare the configuration with |
