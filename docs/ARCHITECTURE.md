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
   hammurabi_storage            │                 file_storage: term, vote and log in POSIX files
          ▲                     │
          └──── hammurabi_net ──┘                 Asio: udp_transport, frame_stream, host, client
                    ▲
        hammurabi-server, hammurabi-cli          executables (CLI11)
```

| Layer | Knows about | Does not know about |
|---|---|---|
| `raft::node` | terms, votes, the log, majorities | sockets, clocks, files, keys and values |
| `kv::state_machine` | keys, values, sessions | Raft, the network |
| `replica` | which client waits for which log index or read | sockets, threads |
| `net::host` | sockets, timers, coroutines | any Raft rule |

## 2. Sans-I/O: the core only reacts

`raft::node` has four inputs and one output:

```cpp
node.tick();                    // one unit of logical time has passed (10 ms in the server)
node.receive(envelope);         // a message from another node
node.propose(command_bytes);    // append a client command (leader only)
node.request_read(read_id);     // confirm a linearizable read (leader only)

raft::output out = node.take_output();
// out.messages      messages to send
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

Each node has a data directory with three files:

| File | Content | How it is written |
|---|---|---|
| `hard_state` | `[magic "HMHS"][version][term u64][has_vote][vote u32][crc32]` | write `hard_state.tmp`, `fsync`, `rename`, `fsync` the directory: the old or the new state, never a mix |
| `log` | records `[length u32][crc32 u32][entry]`, entry = `[term u64][kind u8][data]` | append; `fsync` once per batch; truncate to a record boundary on conflict |
| `lock` | empty | `flock` so that two servers cannot share a directory |

At startup, a record that is incomplete or fails its CRC ends the log: everything from there on is cut off and the
file truncated (a **torn write** from a crash in the middle of an append). A hard state with a wrong magic,
version or CRC is an error that stops the server. Any failed write or `fsync` stops it too: afterwards nobody
knows what is on disk.

Only term, vote and log are persistent. The commit index, the key-value map and the sessions are rebuilt by
replaying the log: applying the same entries in the same order gives the same state.

## 6. Client sessions

| Rule | Why |
|---|---|
| A client registers through the log; its id is the index of the `register_client` entry | unique and identical on every node, without randomness |
| Each request carries `(client_id, sequence)`; a client retries with the same number | a retry is recognizable |
| The state machine stores the last sequence number and result per client | a retry is answered, not executed again |
| An unknown client id gets `session_expired` | an evicted session never leads to a second execution |
| At most 10,000 sessions; the least recently used (by log index) is evicted | memory is bounded, and every node evicts the same one |
| `get` needs no session | it changes nothing, so running it twice is harmless |

## 7. Threads and coroutines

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
change state; the code re-checks what it needs after every `co_await`.

## 8. How the tests are organized

| Suite | Drives | Checks |
|---|---|---|
| `unit_tests` | single objects | each rule, codec round trips, file formats, torn writes |
| `sim_tests` | whole clusters in one process, seeded | the four safety invariants after every step; linearizability of client histories under loss, duplication, delay, partitions and crashes |
| `integration_tests` | real hosts on localhost sockets | elections, the TCP protocol, the client's failover |
| `scripts/smoke_test.sh` | real processes and signals | writes across a killed leader, a restart and a full cluster restart |
| `fuzz/decode_fuzzer` | libFuzzer | no crash, and decode-then-encode gives back the input |

The simulation follows determinism rules: no `std::uniform_int_distribution` (its output differs between standard
libraries), no iteration over unordered containers, no real time.

## 9. Key decisions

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
| ReadIndex instead of leases | Correct without assumptions about clock drift |
| One thread per server | No locks; Raft is not CPU-bound |
| Socket errors as values, disk errors as exceptions | The two must never be confused |
| `async_initiate` for waiting on the replica | Asio's standard way to write an operation; works with any completion token |
| Linearizability checker in the simulation | Invariants show Raft is safe; only client histories show the whole system is correct |
