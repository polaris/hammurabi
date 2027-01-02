# Hammurabi: Implementation Plan

Hammurabi is a distributed key-value store built on the Raft consensus algorithm, written in C++23.

This plan is meant to be worked through from top to bottom. Every step is small. Every step ends with a
project that builds and tests that pass.

---

## Contents

1. [How to use this plan](#1-how-to-use-this-plan)
2. [What we are building](#2-what-we-are-building)
3. [Words we use](#3-words-we-use)
4. [What we keep from the old code, and what we learn from it](#4-what-we-keep-from-the-old-code-and-what-we-learn-from-it)
5. [Design decisions](#5-design-decisions)
6. [Toolchain, minimum versions and C++ features](#6-toolchain-minimum-versions-and-c-features)
7. [The steps](#7-the-steps)
   - [Phase 0: Clean slate and tooling](#phase-0-clean-slate-and-tooling)
   - [Phase 1: Building blocks](#phase-1-building-blocks)
   - [Phase 2: Leader election](#phase-2-leader-election)
   - [Phase 3: The simulation](#phase-3-the-simulation)
   - [Phase 4: Log replication](#phase-4-log-replication)
   - [Phase 5: Replica, client sessions, linearizability](#phase-5-replica-client-sessions-linearizability)
   - [Phase 6: Persistence](#phase-6-persistence)
   - [Phase 7: The real network](#phase-7-the-real-network)
   - [Phase 8: Fast linearizable reads (ReadIndex)](#phase-8-fast-linearizable-reads-readindex)
   - [Phase 9: Finish](#phase-9-finish)
   - [Phase 10: Snapshots (log compaction)](#phase-10-snapshots-log-compaction)
   - [Phase 11: Membership changes](#phase-11-membership-changes)
8. [Appendix A: Raft rules and where they live](#appendix-a-raft-rules-and-where-they-live)
9. [Appendix B: Ideas beyond this plan](#appendix-b-ideas-beyond-this-plan)

---

## 1. How to use this plan

- The steps are grouped into **phases**:
  - Phases 0–1 lay the foundations.
  - Phases 2–4 build Raft itself.
  - Phase 5 connects the key-value store.
  - Phase 6 makes the data survive restarts.
  - Phase 7 adds the real network.
  - Phase 8 adds fast reads.
  - Phase 9 polishes the project.
  - Phase 10 compacts the log with snapshots.
  - Phase 11 lets the members change at runtime.
- Each step has the same parts:
  - **Goal:** what is true after the step.
  - **Build:** what to write.
  - **Why this way:** the reasoning behind the design.
  - **C++ notes:** what a language feature does here. These appear only where a feature is used for the first time.
  - **Check:** how to verify the step.
- You write the code. The plan gives interface sketches. For a family of similar functions, it shows one worked
  example and you write the rest. Harder ideas are explained with concrete examples.
- From step 0.2 on, every step ends with `scripts/check.sh` passing (see [6.5](#65-the-standard-check)).
  Steps may name extra checks.
- Commit after every step. Every commit follows [Conventional Commits](https://www.conventionalcommits.org/):
  `type(scope): description`, with the types `feat`, `fix`, `refactor`, `perf`, `style`, `test`, `docs`, `build`,
  `ci` and `chore`. A step's commit names the step at the end, for example
  `feat(replica): answer gets with ReadIndex (step 8.2)`. Until 2026-12-30 step commits read
  `Step X.Y: <title of the step>`; that day the whole history was rewritten to the new format.

---

## 2. What we are building

```
                         TCP (client protocol)
  hammurabi-cli ────────────────────────────────┐
                                                ▼
        ┌──────────────── hammurabi-server (node 1) ────────────────┐
        │  host            Asio: sockets, timer, coroutines         │
        │   └─ replica     Raft node + key-value state machine      │
        │        ├─ raft::node          pure logic, no I/O          │
        │        └─ kv::state_machine   the actual key-value data   │
        │  file_storage    term, vote and log on disk               │
        └──────────────▲──────────────────────────────▲─────────────┘
                 UDP   │      (Raft messages)         │  UDP
                   node 2                          node 3
```

**A write, from start to finish** (`hammurabi-cli put color blue`):

1. The CLI connects to any server over TCP and sends the request.
2. Suppose that server is a follower. It answers "not leader, try 127.0.0.1:8002". The CLI reconnects there.
3. The leader appends the command to its log and writes it to disk. Then it sends the new log entry to the
   followers over UDP.
4. Each follower writes the entry to disk and confirms.
5. As soon as a **majority** of servers (the leader included) has the entry on disk, the entry is
   **committed**: it can never be lost again.
6. Every server applies committed entries in log order to its key-value map. All maps therefore stay identical.
7. The leader answers the CLI: `ok`.

**A read** works like a write in phase 5: it goes through the log. In phase 8 we add a faster path that skips
the log but is still correct.

**Scope**

| Included | Not included |
|---|---|
| Leader election and log replication (Raft paper §5) | Joint consensus (we change one server at a time) |
| Persistence of term, vote and log on disk | Leadership transfer |
| Key-value state machine: `get`, `put`, `delete`, `cas` | Pre-vote and check-quorum (liveness optimizations, see Appendix B) |
| Client sessions, so each write runs at most once | Leader leases |
| Linearizable reads: first through the log, then ReadIndex | Authentication / encryption |
| Server, CLI, deterministic simulation tests, CI | Windows |
| Snapshots / log compaction (phase 10) | |
| Membership changes, one server at a time (phase 11) | |

---

## 3. Words we use

Technical terms are also explained where they first appear. This table is for looking them up later.

| Term | Meaning |
|---|---|
| **Node** / **server** | One running `hammurabi-server` process. A **cluster** is a group of nodes, usually 3 or 5. Until phase 11 the group is fixed. |
| **Consensus** | All nodes agree on the same sequence of commands, even when some nodes crash or messages get lost. |
| **Majority** / **quorum** | More than half of all nodes: 2 of 3, 3 of 5, 3 of 4. Any two majorities share at least one node. Raft's safety rests on this fact. |
| **Term** | A number that counts elections. Each term has at most one leader. Terms only ever increase. |
| **Leader / follower / candidate** | The three **roles** a node can have. The leader handles all client requests. Followers copy the leader. A candidate is trying to become leader. |
| **Log** | A numbered list of **entries**. Each entry holds a command and the term in which the leader created it. Numbering (the **index**) starts at 1. |
| **Committed** | An entry is committed once it is stored on a majority. From then on Raft guarantees it stays in every future leader's log. |
| **Snapshot** | The state machine's whole state at one log index, together with that index and its term. It replaces all entries up to that index, so the log stops growing (section 5.13). |
| **Configuration** | The list of members, with their addresses and whether they vote. It is stored in the log, so it can change at runtime (section 5.14). |
| **Learner** | A member that receives the log but does not vote and does not count for majorities. A new server is a learner until it has caught up. |
| **State machine** | The thing the log drives: here, the key-value map. **Applying** an entry means executing its command on the map. |
| **Heartbeat** | An empty `AppendEntries` message the leader sends regularly to say "I'm still here". |
| **Election timeout** | How long a follower waits without hearing from a leader before it starts an election. It is chosen randomly to avoid ties. |
| **Persistent / volatile state** | Persistent state must survive a crash, so it lives on disk. Volatile state may be lost on a crash and is rebuilt. |
| **fsync** | An operating-system call that forces data from memory caches onto the physical disk. Only after `fsync` returns is the data safe. |
| **Linearizable** | Every operation appears to happen at one instant between its start and its end, as if there were one single copy of the data. Example: once a `put` has returned, every later `get` sees it. |
| **Idempotent** | Doing it twice has the same effect as doing it once. `get` is idempotent; `cas` and `put` are not (see [5.8](#58-client-sessions-making-retries-safe)). |
| **Sans-I/O** | A design where the core logic does no input/output itself (no sockets, no clock, no files). It receives events and returns what should be done. |
| **Deterministic simulation** | Running the whole cluster in one test process, with a fake network and a fake clock controlled by a seeded random generator. The same seed gives exactly the same run. |
| **Tick** | One unit of logical time. The real server calls `tick()` every 10 ms; a test calls it whenever it wants. |
| **Invariant** | A property that must hold at every moment, for example "at most one leader per term". Tests check invariants continuously. |
| **Datagram** | A single UDP packet. It may be lost, duplicated or reordered. |
| **Coroutine** | A function that can pause (`co_await`) and later resume where it left off. Asio uses coroutines to write asynchronous network code that reads like ordinary sequential code. |
| **Sanitizer** | A compiler mode that adds runtime checks. ASan finds memory errors; UBSan finds undefined behavior. |
| **Static analysis** | Finding bugs by reading code without running it. Here: compiler warnings and clang-tidy. |
| **Fuzzing** | Feeding random, mutated inputs into a function to find crashes. |

---

## 4. What we keep from the old code, and what we learn from it

### Keep

| Part | Why |
|---|---|
| `CMakeLists.txt`, `cmake/HammurabiTargetOptions.cmake` | Warnings, sanitizers and clang-tidy are set per target and `PRIVATE`. This is clean, modern CMake. |
| `conanfile.txt`, `requirements.txt` | Pinned tool versions and a simple Conan setup. Protobuf goes away; CLI11 is added. |
| `.clang-format`, `.clang-tidy` | Good base. We may tune checks when real code produces noise. |
| `.github/workflows/ci.yml` | Good base. It is extended in step 0.2. |
| `LICENSE`, `README.md` | The README is rewritten at the end. |

### Rewrite

Everything under `hammurabi/`, `include/`, `server/`, `proto/` and `tests/`. Before deleting, we tag the old
state as `legacy-2019`, so the README can link to "before".

The old code is still valuable as a list of mistakes the new design must make impossible:

| Problem in the old code | How the new design prevents it |
|---|---|
| `set_state<follower>()` destroys the current state object and then reads its member `server_` (use-after-free, `raft.cpp:282`). | Roles are values in a `std::variant` owned by the node. Changing role assigns a new value; no object deletes itself. |
| Votes from older terms are counted; duplicated replies count twice (`raft.cpp:310`). | Votes are a `std::set<node_id>`, and replies with a different term are ignored. |
| Majority is computed from `peers_.size()`; it is wrong for even cluster sizes (`raft.cpp:328`). | One function, `majority() = members.size() / 2 + 1`, used for every majority decision. (Planned as unit-tested for sizes 1–7; it is private, and the simulation covers clusters of 1, 3, 5 and 7 nodes.) |
| Votes are granted without checking whether the candidate's log is up to date (§5.4.1). | Explicit rule in step 2.2, with table-driven tests. |
| Index arithmetic mixes a dummy entry at index 0 with 1-based indices; out-of-bounds read. | One convention: index `i` lives at `log_[i - 1]`, and `term_at(0) == 0`. Small helpers do all index math. |
| Replies carry no sender, so the leader cannot track followers. | Every message travels in an `envelope{from, to, message}`. |
| Raft logic is tangled with Asio, real time, random devices, files and `std::cout`. | The sans-I/O core (section 5.1) is testable without any of these. |
| `connector::send` copies at most 1024 bytes but sends `length` bytes (buffer over-read). | The codec builds exactly-sized buffers; sizes are checked on both sides; the decoders are fuzzed. |
| The state file is overwritten in place and errors are swallowed. | Atomic write via temp file + `fsync` + `rename`; I/O errors stop the server (section 5.7). |
| `kv_store` stores `std::any`, which cannot be serialized and so cannot be replicated. | Keys and values are strings; commands are encoded with our own format. |

---

## 5. Design decisions

### 5.1 A Raft core without I/O ("sans-I/O")

The heart of the project is the class `raft::node`. It has **no** sockets, **no** clock, **no** threads and
**no** files. It knows only four kinds of input:

```cpp
node.tick();                         // one unit of time has passed
node.receive(envelope);              // a message from another node arrived
node.propose(command_bytes);         // a client wants something appended to the log
node.request_read(read_id);          // a client wants a linearizable read (phase 8)
```

All results are collected in an **output**, which whoever drives the node picks up afterwards:

```cpp
raft::output out = node.take_output();
// out.messages     : messages to send to other nodes
// out.committed    : newly committed log entries, in order, to apply to the state machine
// out.reads_ready  : reads that may now be answered (phase 8)
// out.reads_failed : reads this node can no longer confirm, because it stopped leading (phase 8)
```

The only side effect the node performs itself is writing its persistent state through a `storage` interface
(section 5.7). That interface is also replaceable: tests use an in-memory version.

**Why?** A test can drive the node completely, and it controls every single event:

```cpp
raft::memory_storage storage;
raft::node node{config_for_three_nodes(/*self=*/1), &storage};
REQUIRE(ticks_until_election(node) != -1);                    // the test decides when time passes
auto out = node.take_output();
REQUIRE(out.messages.size() == 2);                            // one RequestVote to each peer
CHECK(std::holds_alternative<raft::request_vote>(out.messages[0].msg));
```

There is no sleeping, no flaky timing and no ports. The same design is used by production Raft libraries
such as etcd/raft and TigerBeetle. It makes the **deterministic simulation** in phase 3 possible: many
nodes, a fake network and a fake clock in one process, all reproducible from one random seed.

The real server (phase 7) is a thin shell around the core. It turns UDP datagrams into `receive()` calls,
a 10 ms timer into `tick()` calls, and output messages into UDP datagrams.

### 5.2 Logical time: ticks

The node does not know real time. It counts ticks:

| Setting | Ticks | Real time at 10 ms per tick |
|---|---|---|
| Election timeout | random in [15, 30) | 150–300 ms (the range suggested in the paper) |
| Heartbeat interval | 5 | 50 ms |

**Why ticks instead of `std::chrono` time points?** A tick is the smallest possible "clock interface". The
simulation advances time by calling `tick()`; the server calls it from a timer. We do not need to inject a
clock object, and there is no way for real time to leak into a test.

Randomness, needed for election timeouts, comes from a `std::mt19937_64` seeded from `config`. The
server seeds it from `std::random_device`; the simulation seeds it from the test seed.

### 5.3 Libraries and their layering

The code is split into small libraries. Each CMake target links only what it may use, so the **compiler**
enforces the layering. If `hammurabi_raft` included an Asio header, the build would fail, because Asio is not
on its include path.

```
                 hammurabi_wire        bytes ↔ integers/strings (no dependencies)
                  ▲           ▲
     hammurabi_raft            hammurabi_kv      Raft core + message codec  |  KV state machine,
          ▲      ▲                  ▲              commands, client protocol
          │      └──── hammurabi_replica          raft::node + kv::state_machine, pending client requests
          │                     ▲
   hammurabi_storage            │                 file_storage (POSIX files)
          ▲                     │
          └──── hammurabi_net ──┘                 Asio: UDP transport, TCP client service, host, client
                    ▲
        hammurabi-server, hammurabi-cli          executables (CLI11)

   Tests:  unit_tests        → wire, raft, kv, replica, storage
           sim_tests         → raft, kv, replica  (no Asio, no files!)
           integration_tests → net
```

Directory layout:

```
include/hammurabi/{wire,raft,kv,replica,storage,net}/*.h   public headers
include/hammurabi/attributes.h                             HAMMURABI_LIFETIMEBOUND, shared by the libraries
include/hammurabi/overloaded.h                             the overloaded visitor helper, shared by the libraries
src/{wire,raft,kv,replica,storage,net}/*.cpp               implementation
apps/server/main.cpp, apps/cli/main.cpp
tests/unit/, tests/sim/, tests/integration/, fuzz/
scripts/check.sh, scripts/cluster.sh, scripts/smoke_test.sh
docs/PLAN.md, docs/ARCHITECTURE.md
```

Namespaces follow the libraries: `hammurabi::wire`, `hammurabi::raft`, `hammurabi::kv`, and so on.

### 5.4 One thread per server

Each server runs everything on one thread, in one `asio::io_context`. There are no mutexes and no data races.
Raft does very little work per message; one core is plenty, and the disk (`fsync`) is the real limit.

One pitfall remains, and the plan points it out where it matters. While a coroutine is paused at
`co_await`, other code runs on the same thread and can change state. For example, the node may stop being
leader. After every `co_await`, code must re-check anything it read before.

Because there is only one thread, ThreadSanitizer (TSan) would find nothing. CI runs ASan and UBSan.

### 5.5 Our own wire format

Messages are encoded by hand with a tiny codec (`hammurabi_wire`) instead of Protobuf:

- Integers are fixed-size and big-endian ("network byte order"). This means `u8`, `u32` and `u64`.
- Strings and byte arrays are written as a `u32` length followed by the bytes.
- Every datagram starts with a version byte and a message type byte.

**Why?** Protobuf brings abseil with it, makes the build slow and hides what is on the wire. Our format is
about 200 lines that you fully understand. It teaches `std::span`, `std::byteswap` and `std::expected`, and it
is a perfect target for fuzzing (step 9.1). The version byte lets us change the format later.

### 5.6 UDP between servers, TCP for clients

**Raft over UDP.** Raft was designed for networks that lose, duplicate, delay and reorder messages:

- Lost messages are covered because the leader repeats `AppendEntries` with every heartbeat until a follower
  confirms, and candidates retry elections.
- Duplicates and reordering are harmless because every message carries its term. Replies say *which* index
  they confirm (`match_index`) instead of just "success". Followers never delete entries that match.

UDP therefore needs no extra reliability layer, and it keeps the transport simple: one socket, no
connections.

Limits we accept:

- **Datagram size.** A datagram larger than the network's packet size (MTU, about 1500 bytes on Ethernet)
  gets split into fragments. If any fragment is lost, the whole datagram is lost. We use a default maximum
  of **1400 bytes** per datagram (configurable). The leader packs as many log entries into an
  `AppendEntries` as fit. For this reason, a single command (key + value) is limited to **1 KiB**.
- **No authentication.** A datagram is accepted only if its source address matches the configured address of
  the node it claims to come from. That guards against misconfiguration, not against attackers (see scope).

**Clients over TCP.** A client sends one request and waits for exactly one answer, and values may be larger
than one datagram. TCP gives us ordered, reliable byte streams. We cut that stream into messages with a
**length prefix** (a `u32` length followed by that many bytes). Frames above 64 KiB are rejected before
anything is allocated.

### 5.7 Persistence: why Raft needs it, and how we do it

The Raft paper (Figure 2) splits each server's state in two:

- **Persistent:** `currentTerm`, `votedFor` and `log[]`. These must be on stable storage **before** the server
  answers any message.
- **Volatile:** `commitIndex`, `lastApplied`, and the leader's `nextIndex[]` and `matchIndex[]`. These may be
  lost and are rebuilt.

**What goes wrong without persistence.** Imagine a server that loses its memory on restart. Two examples
show why this breaks Raft:

*Example 1: two leaders in the same term.* Nodes A, B, C.

1. In term 5, A votes for B. B gets votes from A and B, which is a majority, and becomes leader of term 5.
2. A crashes and restarts. It has forgotten that it voted; it believes it is in term 0.
3. C's election timer fires. C enters term 5 too and asks A for a vote. A sees "term 5, I have not voted"
   and says yes.
4. C has votes from A and C, a majority, and is also leader of term 5.

Two leaders in one term break *Election Safety*. They can overwrite each other's entries.

*Example 2: a committed entry disappears.* Nodes A (leader), B, C.

1. A replicates entry `x` to B. A and B are a majority, so `x` is committed and the client is told "ok".
2. B restarts and forgets `x`. Then A crashes.
3. B and C hold an election. Neither has `x`, and they form a majority, so the new leader's log lacks `x`
   forever.

The client was told "ok" for a write that no longer exists.

The general rule is: **a server that restarts without its persistent state is a brand-new server that
pretends to be an old one.** Raft can only add new servers safely through membership changes, which are
out of scope. So we persist.

**What we persist, and when ("persist before you speak").**

| Data | Written when | Before what |
|---|---|---|
| `term` and `voted_for` (together: the **hard state**) | They change: new term seen, vote given, election started | Any message is sent |
| Log entries | The leader accepts a proposal, or a follower accepts `AppendEntries` | The leader counts itself in the majority / the follower replies "success" |
| Log truncation | A follower finds conflicting entries | The follower replies |

Inside the core, this ordering comes for free. The node calls `storage` synchronously while it handles an
event. Messages only leave the node later through `take_output()`. When the host sends them, the data is
already on disk.

**What we do not persist, and why that is safe.**

- **Commit index:** after a restart it starts at 0. The node learns it again from the current leader, or, if it
  becomes leader itself, by committing a new entry (see the no-op entry in step 4.3).
- **The key-value map and the client sessions:** after a restart they start empty. As the commit index
  grows again, the node hands out all committed entries from index 1 and the replica applies them again.
  Applying is deterministic: the same entries in the same order give the same map. This is called
  **replaying the log**.

**How.** The core talks to a small interface:

```cpp
class storage {
public:
    virtual ~storage() = default;
    [[nodiscard]] virtual persistent_state load() = 0;            // at startup
    virtual void save_hard_state(const hard_state& state) = 0;    // term + vote
    virtual void append(std::span<const log_entry> entries) = 0;  // after the current last entry
    virtual void truncate(log_index first_removed) = 0;           // remove this entry and all after it
};
```

There are two implementations:

- `raft::memory_storage` is used in tests. In the simulation, the storage object **outlives** the node object.
  When a test "crashes" a node, the node object is destroyed and its volatile state is lost. On "restart", a
  new node loads from the same storage object. This models a perfect disk, and it lets us test restarts
  thousands of times per second.
- `storage::file_storage` is used by the server (phase 6). It uses two files per node:
  - `hard_state` is replaced atomically: write a temp file, `fsync`, `rename`, `fsync` the directory.
  - `log` is append-only. Each record carries a length and a CRC32 checksum, so a record that was only
    half-written during a crash (a **torn write**) is detected and cut off at startup.

**Error policy.** If a write or `fsync` fails, the server terminates. After a failed `fsync` we do not know
what is on disk. Continuing could break the promises above. PostgreSQL learned this the hard way in 2018
("fsyncgate").

**macOS note.** On macOS, `fsync` only hands data to the drive, which may still cache it. Real durability
needs `fcntl(fd, F_FULLFSYNC)`. `file_storage` uses it on macOS.

**What remains out of scope.**

- Without snapshots, the log and the time to replay it on restart grow forever. This is fine for a demo; the
  README says so.
- **Deleting a node's data directory turns it into a new member.** That is unsafe without membership changes.
  The README warns about it.

### 5.8 Client sessions: making retries safe

**The problem.** A client cannot always know whether its request was executed. Consider `cas` (compare and
swap: "set `balance` to 50, but only if it is currently 100"):

1. The client sends `cas balance 100→50` to leader A.
2. A commits the entry and applies it, so `balance` is now 50. Then A crashes **before** it sends the reply.
3. The client times out. It cannot tell whether the request was lost before or after execution, so it
   retries at the new leader B.
4. B appends the same `cas` again. When applied, `balance` is 50, not 100, so the `cas` fails.
5. The client is told "cas failed", although its operation actually succeeded.

`put` has the same problem in a sneakier form:

1. Client 1 sends `put x 1`. It commits, but the reply is lost.
2. Client 2 sends `put x 2` and gets "ok".
3. Client 1 retries `put x 1`, and it executes again.
4. Now `x` is 1. Client 2's completed write was silently undone. No real-time order of the three operations
   explains what clients observe, so the system is **not linearizable**.

**The solution (Raft dissertation §6.3).** The state machine remembers, per client, the last request it
executed and the answer it gave. A retried request is answered from memory instead of being executed again.

1. **Register.** A client first sends `register`. This goes through the log like any write. Its answer is a
   **client id**: the log index of the `register` entry. Every node agrees on it, and it is unique without any
   randomness.
2. **Number requests.** The client numbers its requests 1, 2, 3, … (the **sequence number**). It has at most
   one request in flight and retries it with the **same** number until it gets an answer.
3. **Deduplicate.** When the state machine applies `(client_id, seq, op)`:
   - If `seq` is the next expected number, it executes `op` and stores `(seq, result)` for this client.
   - If `seq` is the number it has already executed, it returns the stored result and does not execute again.
   - If the client id is unknown, it answers `session_expired` and does not execute.

Because this logic runs inside the deterministic state machine, all nodes make the same decision, including
after a log replay.

**Limiting memory.** Every CLI call registers a new client, so sessions must be evicted eventually.
Eviction is deterministic: when there are more than 10 000 sessions, the one whose last use has the oldest
log index is removed. A client whose session was evicted gets `session_expired`. It never gets a double
execution. The CLI then reports "outcome unknown".

**Why not random client ids instead of registering?** A client would pick a random id and start at `seq = 1`.
If its session were evicted while it was still retrying, the retry would look like a brand-new client and
execute again. Registration makes that case detectable. It costs one extra log round trip per CLI call.

`get` is idempotent and needs no session.

### 5.9 Linearizable reads

**Why the naive approach is wrong.** "The leader answers `get` from its own map" fails like this:

1. Five nodes. A is leader of term 2.
2. A network split isolates A (with B) from C, D, E. C, D and E elect C as leader of term 3.
3. A client writes `x = 2` through C and gets "ok".
4. Another client asks A for `x`. A still believes it is leader and answers with the old value: a **stale read**.

The write had already completed, so the read must see it.

**Version 1 (phase 5): reads go through the log.**

- `get` is appended to the log like a write and answered when it is applied.
- An isolated old leader cannot commit anything, because it has no majority. So it can never answer.
- This is simple and obviously correct. The cost is one log entry and one disk write per read.

**Version 2 (phase 8): ReadIndex (dissertation §6.4).** The leader proves that it is still leader *right now*,
without writing anything:

1. Remember the current commit index as the **read index**.
2. Send a heartbeat round. Once a majority answers in the current term, no newer leader can exist yet: a
   newer leader would need votes from a majority, and those voters would have rejected our term.
3. Wait until the state machine has applied up to the read index.
4. Answer from the local map.

In the example above, A's heartbeat round only reaches B. Two of five is no majority, so the read is never
answered and the client tries another server. Leader leases, an even faster variant, rely on bounded clock
drift and are out of scope.

### 5.10 Error handling

| Situation | Mechanism | Example |
|---|---|---|
| Expected failure the caller must handle | `std::expected<T, E>` | Decoding bytes from the network; `propose` on a follower or with an oversized command; parsing `--node` options |
| Value that may be absent | `std::optional<T>` | `voted_for`, the leader hint |
| Unrecoverable error | Exception, caught in `main`, which prints the error and exits | Disk I/O failure; cannot bind a port |
| Programming error (a broken invariant) | `assert` (active in Debug builds, which tests use) | Two leaders in the same term inside one node |

### 5.11 Determinism rules

These rules make the simulation reproducible with the same seed on every platform:

- Do not use `std::uniform_int_distribution` and friends. Their output differs between libstdc++ and libc++
  for the same seed. A tiny helper (`lo + rng() % (hi - lo)`) is enough; its bias is negligible for our use.
- Do not iterate over `std::unordered_map`/`std::unordered_set`, because their order depends on the standard
  library. Use `std::map`, `std::set` or `std::vector`.
- Never read real time or `std::random_device` in `raft`, `kv`, `replica` or the simulation.

### 5.12 Code style

- Names are `snake_case` like the standard library. Member variables end in `_`.
- Prefer the rule of zero: no hand-written destructors or copy/move operations unless a class owns a raw
  resource (only the file descriptor wrapper in step 6.3 does). Two classes declare them for other reasons:
  the abstract `storage` needs a virtual destructor and defaults the rest, and `sim::cluster` deletes them
  because its nodes point into its storages.
- Use `[[nodiscard]]` where ignoring a result is a bug (`propose`, `decode_*`, `take_output`).
- Build message structs with **designated initializers**: `request_vote{.term = 3, .last_log_index = 7, ...}`.
  The call site then shows which number is which. This matters a lot when a struct has three
  `std::uint64_t` fields in a row. Give `std::vector` and `std::optional` members of such structs a `{}`
  initializer; otherwise GCC's `-Wmissing-field-initializers` warns when a call site leaves them out.
- Formatting is decided by clang-format; CI rejects unformatted code.

### 5.13 Snapshots: compacting the log

**The problem.** The log grows with every write and never shrinks. It lives in memory and in one file, and a
restarted node reads all of it and applies it again. After a million writes that is a million entries, although
the state machine may hold only a few keys.

**The idea** (Raft paper §7). Once the entries up to index X are applied, the state machine's state *is* their
result. A **snapshot** stores that state together with X and the term of entry X. Then entries 1…X can go.

```
before   [1|t1][2|t1][3|t2][4|t3][5|t3][6|t3][7|t4][8|t4]
after    [snapshot: state after 6, last index 6, last term 3][7|t4][8|t4]
```

Keeping X and its term lets the consistency check of AppendEntries (step 4.1) work at the boundary: a leader
that sends entry 7 with `prev_log_index` 6 and `prev_log_term` 3 finds index 6 in the snapshot.

**Who does what.**
- The **replica** decides when: every `snapshot_every` applied entries. It serializes the state machine and
  hands the bytes to the node. Only the replica knows the state machine; the Raft library keeps depending on
  nothing above it (section 5.3).
- The **node** keeps the snapshot (index, term, bytes) and drops the entries it covers. It takes snapshots only
  of entries it has handed out: those are committed and applied, so a snapshot never has to be undone.
- The **storage** writes the snapshot to disk before it drops anything.

**Sessions are state.** The snapshot holds the client sessions together with the data. Without them, a retry
that arrives after a restart from a snapshot could run twice (section 5.8).

**A follower that is too far behind.** If a follower needs entry 5 and the leader's log starts at 7,
AppendEntries cannot help. The leader sends its snapshot instead: **InstallSnapshot** (Figure 13). Our
datagrams carry at most about 1300 bytes of payload (section 5.6, step 4.4), so the snapshot travels in
**chunks**:

- `install_snapshot` carries the snapshot's last index and term, an offset, up to `max_append_bytes` of data,
  a `done` flag and a CRC-32 over the whole snapshot.
- The follower collects the chunks in memory, in order, and answers with the number of bytes it has. The leader
  sends the next chunk when an answer shows progress; a heartbeat resends the current one. One chunk is in
  flight per follower, as with AppendEntries (no pipelining, Appendix B).
- After the last chunk the follower checks the CRC. UDP's 16-bit checksum is weak, and a snapshot is made of
  many datagrams; one wrong byte would silently give this node a different state. Single entries rely on
  UDP's checksum: an entry is one datagram.

*Why in the core and not over TCP?* Over a TCP side channel the host would carry part of the protocol, and the
simulation would not see it. In the core, the simulation tests the transfer with lost, duplicated and reordered
chunks, like every other message, and the host stays plumbing.

**Installing** (Figure 13, rules 6–8):
1. If the log holds the snapshot's last entry (same index and term), the follower needs nothing: by Log
   Matching its log equals the leader's up to there. It answers `done` and keeps its log, including the entries
   after that index; the next AppendEntries checks them as usual.
2. Otherwise, drop the entries after the snapshot's index. They follow another history: they hang on a
   predecessor that is not the snapshot's last entry.
3. Save the snapshot, durably; it replaces the entries up to its index, here all that are left.
4. Hand the snapshot to the replica, which rebuilds its state machine from it; then continue after its index.

The order of 2 and 3 matters. Saved first, a crash in between would leave the snapshot followed by entries that
were appended after another predecessor, and Log Matching would no longer hold for this log. Dropped first, a
crash leaves at worst a shorter log, and what is missing was never committed. (`compact` has the opposite order
for the opposite reason: the entries it replaces are committed, so they must not go before the snapshot is safe.)

**Every node writes the same bytes.** The state machine is deterministic and its encoding canonical (keys and
sessions in ascending order). So the snapshot for index X and term T has the same bytes on every node, and a
follower may finish a half-received snapshot with the next leader.

**On disk.** The snapshot is one file, replaced atomically like the hard state. The log file gets a header with
the index of its first entry. After a snapshot, the entries after it are copied into a new log file, which
replaces the old one by rename. If the node crashes in between, the old log still starts too early, and `load`
skips the entries the snapshot covers.

**Limits.**
- The node keeps the serialized snapshot in memory, to send it. The state is therefore in memory twice.
- A follower behind the snapshot gets the whole snapshot, even if it lacks only a few entries. Keeping some
  entries before the snapshot would avoid that.
- A snapshot serializes the whole state machine on the node's one thread; with a large state the node pauses.

### 5.14 Membership changes

**The problem.** Switching a cluster directly from one configuration to another is unsafe. Take {1, 2, 3} to
{1, 2, 3, 4, 5}: for a while some nodes use the old configuration and some the new one. 1 and 2 are a majority
of the old, 3, 4 and 5 a majority of the new. The two groups share no node, so both can elect a leader in the
same term.

**One server at a time** (dissertation §4). When a change adds or removes one voter, every majority of the old
configuration shares a node with every majority of the new one. From {1, 2, 3} to {1, 2, 3, 4}: a majority of
the old has 2 of 3 nodes, one of the new 3 of 4, and 2 + 3 > 4. So two leaders in one term stay impossible, even
while nodes disagree about the configuration. Bigger changes are a sequence of such steps. We do not build
joint consensus (the paper's §6), which changes several servers at once through an intermediate configuration:
one server at a time is simpler and enough.

**The configuration is a log entry.** A new entry kind, `configuration`, holds the full list of members: id,
Raft address, client address, and whether the member votes. The addresses are strings that the core never
parses; the host does. A snapshot carries the configuration as of its last index, because the entry that held
it may be gone.

**Rules**, each with its reason:
1. *A configuration takes effect when it is appended, not when it is committed.* A node uses the latest
   configuration in its log. If a truncation removes that entry, the one before applies again. Waiting for the
   commit would not work: servers learn of a commit at different times and forget it on a restart, because the
   commit index is not on disk. The leader could not tell when a majority has switched, and a change started
   too early could leave some servers counting with a configuration that is two voters away from the newest.
   With the rule, the configuration depends only on the log: once its entry is committed, a majority has it and
   counts with it, and a server without it loses every election because its log is behind (dissertation §4.1).
2. *One change at a time.* A leader proposes a change only after the previous one is committed. Otherwise two
   uncommitted steps could add up to two voters.
3. *First an entry of the current term.* A new leader proposes a change only after it has committed an entry
   of its own term; the no-op at the start of the term does that quickly. Without this rule, a change of an old
   term that never committed and a change of a new leader can combine into two disjoint majorities. Diego
   Ongaro described this bug in 2015, after his dissertation; step 11.2 walks through his example.
4. *New servers start as learners.* A learner receives the log but does not vote and does not count for
   majorities. A new server with an empty log would otherwise count at once, and the cluster could stall until
   it has caught up: in {1, 2, 3, 4} with an empty 4, a commit needs 3 of the 4, so one slow old node stops
   progress. The leader makes a learner a voter as soon as the learner's match index has reached the commit
   index.
5. *A leader that removes itself* keeps leading until the change is committed, but does not count itself. Then
   it steps down, and the remaining servers elect a new leader after an election timeout.
6. *Servers ignore RequestVote while they hear from a leader* (dissertation §4.2.3). A removed server does not
   hear about its removal, times out, and asks for votes with ever higher terms. So a follower that has heard
   from a leader within the minimum election timeout ignores RequestVote, and so does a leader: no new term, no
   vote, no answer.
7. *Messages are processed regardless of the configuration.* A node accepts entries from, and votes for, nodes
   that are not in its configuration (dissertation §4.1): a lagging node may not know the new leader yet. Only
   counting uses the configuration (votes, commits, read confirmations), and only voters start elections, with
   one exception, rule 8.
8. *A former voter asks for votes until the change that took its vote away is committed* (dissertation §4.2.2,
   Figure 4.6). Say leader 1 of {1, 2} appends {2} and restarts before the entry has left it. 2 still counts
   with {1, 2} and needs 1's vote, which 1 refuses, because 2's log lacks the entry. If 1 waited as well, nobody
   could ever win. So 1 asks the voters of its latest configuration, wins with 2's vote alone (its own no longer
   counts), commits the entry and steps down (rule 5). Once it knows the change is committed, it waits like any
   non-member. A learner's vote never counted, so a former learner never asks. (Found by the chaos test of step
   11.4; the first version of phase 11 let only voters ask.)

**Starting a cluster.** The first start with `--bootstrap` writes the initial configuration into storage, as a
snapshot at index 0 that holds only the configuration. From then on storage wins over the command line. A new
server starts without `--bootstrap` and without a configuration; it waits until a leader sends it the log.

*Why a snapshot at index 0, and not a log entry at index 1?* Index 0 already means "before the first entry",
which is exactly what an initial configuration is. A log entry would shift every index by one, and with it all
the examples and tests that name indexes. (When we chose the design, the plan said "log entry"; this is the
same idea with less churn.)

*Why must bootstrapping be explicit?* If new servers needed a `--join` flag instead, forgetting it would let a
new server elect itself leader of a cluster of its own. Its entries would start at index 1 in term 1, like the
real cluster's. Once added, its log would pass the consistency check against the real leader's: same index and
term, different content. A forgotten `--bootstrap` only leaves a server that waits.

**Outside the core.**
- The host takes the members' addresses from the node's configuration. It accepts datagrams from senders that
  are not in the configuration and answers them at the datagram's source address: a lagging follower must be
  able to answer a leader it does not know yet. Known members must still send from their configured address
  (section 5.6).
- The client protocol gets three admin requests: add a member (as a learner), remove a member, list the members.
  They need no session: adding a member that is already there with the same addresses, or removing one that is
  gone, answers `ok` at once. `hammurabi-cli` gets `add-node`, `remove-node` and `members`; `cluster.sh` gets
  `add` and `remove`.

**Limits.** No joint consensus. No leadership transfer: after the leader removes itself, the cluster waits an
election timeout. A learner that never catches up stays a learner until it is removed. A former voter that
never hears that its removal is committed asks for votes, in ever higher terms, until it is shut down; rule 6
keeps it from disturbing a cluster that has a leader. After adding a server, an operator should wait until
`members` lists it as a voter before removing another: a learner does not count yet, and removing voters while
the new ones are still learners can leave too few voters, or none, which the leader refuses.

---

## 6. Toolchain, minimum versions and C++ features

### 6.1 Minimum versions

| Tool | Minimum | Reason |
|---|---|---|
| GCC | **14** | `std::print` and `std::ranges::to` arrived in libstdc++ 14. |
| Clang on Linux (with libstdc++ 14) | **19** | Clang 18 and older report an older value for the `__cpp_concepts` feature macro, so libstdc++ hides `std::expected` from them. |
| Apple Clang | **17** (Xcode 16.3+) | The oldest version we test in CI. It has `std::print` and `std::expected` in libc++. |
| CMake | **3.23** | The presets that Conan generates use the `include` field, which needs CMake 3.23 (the current file says 3.21). |
| Conan | 2.x, pinned in `requirements.txt` | |
| Python | 3.10+ | Only for the tools virtual environment. |

CI builds with exactly these minimums: GCC 14 and Clang 19 on Ubuntu 24.04, Apple Clang on `macos-latest`.

### 6.2 Dependencies (Conan)

| Package | Used by | Purpose |
|---|---|---|
| `asio` (standalone, no Boost) | `hammurabi_net` | UDP/TCP sockets, timers, coroutines, signals |
| `cli11` | the two executables | Command-line options and subcommands |
| `catch2` (v3) | tests | Test framework |

Protobuf is removed. When adding CLI11, take the current version from ConanCenter (`conan search cli11 -r conancenter`).

### 6.3 C++ features: what we use, and why there

**C++23**

| Feature | Where | Purpose |
|---|---|---|
| `std::expected<T, E>` | Decoders, `propose`, option parsing | Return either a value or an error **as a value**. The caller must look at it; failures are visible in the signature, and there is no hidden exception path for errors that are normal (garbage from the network). |
| `std::byteswap` | `wire::writer/reader` | Convert integers between the machine's byte order and big-endian in one standard call, with no hand-written shifting. |
| `std::to_underlying` | Message type tags | Turn an `enum class` value into its integer for encoding, without a `static_cast` that silently breaks if the enum's type changes. |
| `std::print` / `std::println` | Logging, CLI output | Type-safe formatting checked at compile time, written straight to a stream. Shorter and safer than `iostream`, with no `printf` format bugs. |
| `std::ranges::to` | Leader's commit calculation, `append_entries` batches, peer lists | Turn a range pipeline (e.g. "all match indices") into a `std::vector` in one expression. |
| `std::views::zip` | `node::take_output` | Walk log indices and committed entries in step, with no manual counter. |
| `std::unreachable` | `role_name` in the simulation | Mark the end of a `switch` that handles every enum value. |
| Monadic `std::optional` (`transform`, `or_else`) | Leader hint → client address | Transform "maybe a value" without nested `if`s. |

**C++20** (used throughout, explained where first used): coroutines (`co_await`, with Asio), concepts
(`std::unsigned_integral` in the codec), `std::span`, `std::bit_cast`, `std::endian`, designated initializers,
defaulted `operator==`, `std::format`/`std::formatter`, ranges algorithms.

**C++17** (assumed knowledge, briefly explained): `std::variant` + `std::visit`, `std::optional`, structured
bindings, `std::filesystem`, `[[nodiscard]]`.

**Deliberately not used**

| Feature | Why not |
|---|---|
| Modules / `import std;` (C++20/23) | Apple Clang does not support `import std;`, and CMake support is still experimental. Headers are fine. |
| `std::generator` (C++23) | Not available in libc++. |
| `std::flat_map` (C++23) | Needs GCC 15; `std::map` is fine at our sizes. |
| `std::move_only_function` (C++23) | Not available in the libc++ of Apple Clang 17. Where we need move-only callbacks, Asio's `any_completion_handler` does the job. |
| Deducing `this` (C++23) | We have no place where it makes the code simpler. |
| Strong types for term/index | Considered. Plain `std::uint64_t` aliases plus designated initializers prevent most mix-ups without extra templates. |

### 6.4 Quality gates

| Gate | Where | What it catches |
|---|---|---|
| Warnings `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion`, as errors in CI | Every build | Sloppy conversions, shadowing, unused values |
| clang-tidy (`bugprone-*`, `performance-*`, `modernize-*`, `cppcoreguidelines-*`) | Separate CI job | Common bug patterns, old-style code |
| clang-format | CI job + `check.sh` | Inconsistent formatting |
| ASan + UBSan | CI job | Memory errors, undefined behavior |
| Deterministic simulation with invariant checks | `sim_tests` | Raft safety bugs under faults |
| Linearizability checker | `sim_tests` | Client-visible consistency bugs |
| libFuzzer on all decoders | CI job (Linux, Clang) | Crashes on malformed network input |
| Smoke test with real processes | CI job | Wiring mistakes between server, CLI and script |

### 6.5 The standard check

From step 0.2 on, `scripts/check.sh` runs everything that must pass after each step. `clang-format` and `ninja`
come from the tools virtual environment (see `requirements.txt`), so activate it first:

```sh
#!/usr/bin/env bash
set -euo pipefail
git ls-files '*.cpp' '*.h' | xargs clang-format --dry-run --Werror
cmake --build --preset conan-debug
ctest --preset conan-debug --output-on-failure --no-tests=error
```

Run a subset of tests by Catch2 tag (tags become CTest labels, see step 0.2):

```sh
ctest --preset conan-debug -L election --output-on-failure
```

A sanitizer build re-configures the same build directory:

```sh
cmake --preset conan-debug -DHAMMURABI_SANITIZERS=address,undefined && scripts/check.sh
cmake --preset conan-debug -DHAMMURABI_SANITIZERS=                     # back to normal
```

---

## 7. The steps

### Phase 0: Clean slate and tooling

#### Step 0.1: Tag the old code and clear the slate

**Goal:** The old code is gone; the new skeleton builds two executables and one test binary.

**Build:**
- `git tag legacy-2019 && git push --tags`.
- Delete `hammurabi/`, `include/hammurabi/`, `server/`, `proto/` and `tests/tests.cpp`.
- `conanfile.txt`: remove `protobuf` (from both `[requires]` and `[tool_requires]`) and add `cli11`.
- Root `CMakeLists.txt`: drop `find_package(Protobuf)`, add `find_package(CLI11)`, and set
  `cmake_minimum_required(VERSION 3.23)`.
- Create `apps/server/main.cpp` and `apps/cli/main.cpp`. Each uses CLI11 to support `--help` and
  `--version`, and prints the version with `std::println`.
- Create `tests/unit/` with one test file containing a trivial test, built into `unit_tests`.
- Remove the MSVC branches from `HammurabiTargetOptions.cmake`, since we support only Linux and macOS.

**Why this way:** Starting with executables that do almost nothing proves the whole toolchain works before
any real code exists: Conan, CMake, CLI11, Catch2 and `std::println` on every compiler. If Apple Clang or
GCC 14 has a problem with `std::print`, we find out now, not in phase 7.

**C++ notes:** `std::println("hammurabi-server {}", version)` formats like `std::format`, but writes directly
to `stdout` and adds a newline. The format string is checked at **compile time**: a wrong number of
arguments is a compile error, not a runtime crash.

**Check:**
```sh
conan install . --build=missing -s build_type=Debug -s compiler.cppstd=23 -c tools.cmake.cmaketoolchain:generator=Ninja
cmake --preset conan-debug && cmake --build --preset conan-debug && ctest --preset conan-debug
./build/Debug/apps/server/hammurabi-server --version
```

#### Step 0.2: Tooling: one check script, compiler matrix, clang-tidy job

**Goal:** One command checks everything locally, and CI checks all supported compilers.

**Build:**
- Add `scripts/check.sh` (section 6.5) and make it executable.
- `tests/unit/CMakeLists.txt`: use `catch_discover_tests(unit_tests ADD_TAGS_AS_LABELS)`, so Catch2 tags like
  `[codec]` become CTest labels.
- CI (`.github/workflows/ci.yml`):
  - Build matrix: GCC 14 (Ubuntu 24.04), Clang 19 (Ubuntu 24.04, installed via `apt`; use the apt.llvm.org
    script if the package is missing), Apple Clang (macOS).
  - Pass `-DHAMMURABI_WARNINGS_AS_ERRORS=ON` everywhere.
  - Keep the ASan+UBSan job.
  - Add a `clang-tidy` job: Clang 19 with `-DHAMMURABI_CLANG_TIDY=ON`.
  - Align `actions/setup-python` versions; align clang-tidy and clang-format versions in `requirements.txt`.
- Update the README build instructions (CMake 3.23, `scripts/check.sh`).

**Why this way:** A gate that runs from the first real line of code costs nothing. A gate added at the end
finds 200 warnings at once. clang-tidy gets its own job because it is slow and needs Clang's view of the
code: clang-tidy is a Clang tool, and GCC-specific flags confuse it.

**Check:** `scripts/check.sh` passes locally; all CI jobs are green on a pull request.

---

### Phase 1: Building blocks

#### Step 1.1: Byte writer and reader (`hammurabi_wire`)

**Goal:** Integers, booleans, strings and byte arrays can be turned into bytes and back.

**Build:** `include/hammurabi/wire/codec.h`, `src/wire/codec.cpp`:

```cpp
namespace hammurabi::wire {

enum class decode_error : std::uint8_t {
    truncated,
    trailing_bytes,
    invalid_value,
    too_large  // a frame header announces more than the limit; produced by step 7.3
};

// The u32 length prefix for a field of size bytes.
// Throws std::length_error if it doesn't fit: the caller violated the wire format.
[[nodiscard]] std::uint32_t wire_length(std::size_t size);

class writer {
public:
    void u8(std::uint8_t value) { put(value); }
    void u32(std::uint32_t value) { put(value); }
    void u64(std::uint64_t value) { put(value); }
    void boolean(bool value) { u8(value ? 1 : 0); }
    void bytes(std::span<const std::byte> data);  // u32 length, then the data
    void string(std::string_view text);           // same layout as bytes
    [[nodiscard]] std::size_t size() const { return buffer_.size(); }
    [[nodiscard]] std::vector<std::byte> take() && { return std::move(buffer_); }

private:
    template<std::unsigned_integral T>
    void put(T value) {
        if constexpr (std::endian::native == std::endian::little) {
            value = std::byteswap(value);  // the wire is big-endian
        }
        const auto raw = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
        buffer_.insert(buffer_.end(), raw.begin(), raw.end());
    }

    std::vector<std::byte> buffer_;
};

class reader {
public:
    // input must outlive the reader
    explicit reader(std::span<const std::byte> input HAMMURABI_LIFETIMEBOUND) : input_{input} {}
    // a temporary container would die before the reader is used
    template<std::ranges::range R>
        requires(std::convertible_to<R, std::span<const std::byte>> && !std::ranges::borrowed_range<R>)
    explicit reader(R&&) = delete;

    std::uint8_t u8() { return get<std::uint8_t>(); }
    std::uint32_t u32() { return get<std::uint32_t>(); }
    std::uint64_t u64() { return get<std::uint64_t>(); }
    bool boolean();                  // 0 or 1; anything else is invalid_value
    std::vector<std::byte> bytes();
    std::string string();
    [[nodiscard]] std::size_t remaining() const { return input_.size(); }
    void fail(decode_error error);   // the first error "sticks"
    // Success only if every read succeeded and all input was consumed.
    [[nodiscard]] std::expected<void, decode_error> finish() const;

private:
    template<std::unsigned_integral T>
    T get();                         // you write this one: the mirror image of writer::put

    std::span<const std::byte> take_bytes(std::size_t n);

    std::span<const std::byte> input_;
    std::optional<decode_error> error_;
};

} // namespace hammurabi::wire
```

**Why this way:** The reader uses a **sticky error**. When a read fails, it remembers the first error and all
later reads return 0 or an empty value. Decoding a struct is then a straight list of reads with a single
check at the end, instead of an `if` after every field. `bytes()` and `string()` check the announced length
against `remaining()` **before** allocating. Otherwise a malicious length of 4 GB would make us allocate
4 GB. The fuzzer in step 9.1 checks exactly this.

The reader only views its input, so a temporary buffer would leave it dangling. The deleted constructor makes
that a compile error for owning containers. `HAMMURABI_LIFETIMEBOUND` (`include/hammurabi/attributes.h`) expands
to `[[clang::lifetimebound]]`, so Clang also warns about a span bound to a temporary.

**C++ notes:**
- `std::byteswap` (C++23) reverses the bytes of an integer. Together with `std::endian::native` (C++20), the
  compiler decides at compile time whether swapping is needed. On big-endian machines the `if constexpr`
  branch disappears.
- `std::bit_cast` (C++20) reinterprets the bits of a value as another type, here an array of bytes. It is
  the safe replacement for `reinterpret_cast` or `memcpy` tricks.
- `std::unsigned_integral` (a C++20 **concept**) restricts the template to unsigned integer types. Calling
  `put(3.5)` is a readable compile error.
- `std::expected<void, decode_error>` (C++23) means "either nothing went wrong, or here is the error".
- `std::span<const std::byte>` (C++20) is a non-owning view of contiguous bytes: a pointer plus a length that
  always stay together.

**Check:** Unit tests tagged `[codec]`:
- Round trip for each type, including 0 and max values.
- A known encoding (`u32(1)` is `00 00 00 01`), which proves big-endian.
- A truncated input gives `truncated`.
- Extra bytes give `trailing_bytes`.
- A string with a too-large length gives `truncated` without a huge allocation.

`scripts/check.sh`, then `ctest --preset conan-debug -L codec`.

#### Step 1.2: Raft types and messages (`hammurabi_raft`, no logic yet)

**Goal:** All Raft data types exist and can be compared in tests.

**Build:** `include/hammurabi/raft/types.h`, `messages.h`:

```cpp
namespace hammurabi::raft {

using node_id = std::uint32_t;
using term_t = std::uint64_t;
using log_index = std::uint64_t;  // first entry has index 1; index 0 means "before the first entry"

enum class entry_kind : std::uint8_t { noop = 1, command = 2 };

struct log_entry {
    term_t term = 0;
    entry_kind kind = entry_kind::command;
    std::vector<std::byte> data{};  // the encoded kv command; empty for noop
    bool operator==(const log_entry&) const = default;
};

struct request_vote {
    term_t term = 0;
    log_index last_log_index = 0;
    term_t last_log_term = 0;
    bool operator==(const request_vote&) const = default;
};
struct request_vote_reply { term_t term = 0; bool granted = false; /* operator== */ };
struct append_entries {
    term_t term = 0;
    log_index prev_log_index = 0;
    term_t prev_log_term = 0;
    std::vector<log_entry> entries{};
    log_index leader_commit = 0;
    /* operator== */
};
struct append_entries_reply {
    term_t term = 0;
    bool success = false;
    log_index match_index = 0;     // on success: last index known to match the leader
    log_index last_log_index = 0;  // on failure: helps the leader skip back faster
    /* operator== */
};

using message = std::variant<request_vote, request_vote_reply, append_entries, append_entries_reply>;

struct envelope {
    node_id from = 0;
    node_id to = 0;
    message msg{};
    bool operator==(const envelope&) const = default;
};

} // namespace hammurabi::raft
```

**Why this way:**
- Messages are plain structs (aggregates) inside a `std::variant`. A message is data, not behavior, and the
  variant lists *all* message kinds in one place. When we forget to handle a kind, `std::visit` fails to
  compile.
- `append_entries_reply` carries explicit indices instead of only `success`. Over UDP, replies can arrive
  late, twice or out of order. "Success for index 7" stays correct in any order; a bare "success" does not.
- We use 64-bit terms and indices, so overflow is not a concern.

**C++ notes:**
- `bool operator==(const T&) const = default;` (C++20) generates member-wise comparison. Tests can write
  `CHECK(out.messages[0] == expected)`.
- A `std::variant<A, B, C>` holds exactly one of A, B or C, and knows which one. It replaces the old class
  hierarchy with virtual functions for things that are just data.

**Check:** `scripts/check.sh`. A few unit tests construct messages with designated initializers and compare them.

#### Step 1.3: Encoding Raft messages

**Goal:** Every `envelope` can be turned into a datagram and back.

**Build:** `include/hammurabi/raft/codec.h`, `src/raft/codec.cpp`:

```cpp
inline constexpr std::uint8_t wire_version = 1;
enum class message_type : std::uint8_t { request_vote = 1, request_vote_reply = 2, append_entries = 3, append_entries_reply = 4 };

[[nodiscard]] std::vector<std::byte> encode(const envelope& env);
[[nodiscard]] std::expected<envelope, wire::decode_error> decode_envelope(std::span<const std::byte> datagram);
[[nodiscard]] std::size_t encoded_size(const log_entry& entry);  // used for batching in step 4.4
```

The datagram layout is `[version u8][type u8][from u32][to u32][payload]`. Here is one message fully
worked out; the other three follow the same pattern:

```cpp
namespace {
void write(wire::writer& w, const request_vote& m) {
    w.u64(m.term);
    w.u64(m.last_log_index);
    w.u64(m.last_log_term);
}

request_vote read_request_vote(wire::reader& r) {
    return request_vote{.term = r.u64(), .last_log_index = r.u64(), .last_log_term = r.u64()};
}

constexpr message_type type_of(const request_vote&) { return message_type::request_vote; }
// ... type_of for the other three
} // namespace

std::vector<std::byte> encode(const envelope& env) {
    wire::writer w;
    w.u8(wire_version);
    w.u8(std::to_underlying(std::visit([](const auto& m) { return type_of(m); }, env.msg)));
    w.u32(env.from);
    w.u32(env.to);
    std::visit([&w](const auto& m) { write(w, m); }, env.msg);
    return std::move(w).take();
}
```

`decode_envelope` reads the header, then uses a `switch` on the type to call the right `read_*` function. It
returns an error for an unknown version or type, and finally calls `r.finish()`. For the entry list, check
`count` against `r.remaining()` before calling `reserve`, for the same reason as in step 1.1.

**Why this way:** Overloaded free functions (`write(w, request_vote)`, `write(w, append_entries)`, …) together
with `std::visit` and a generic lambda give us dispatch without any `if`/`switch` chain on the encoding side.
If a new message type is added and `write` is missing, the program does not compile.

**C++ notes:**
- `std::to_underlying` (C++23) converts `message_type::request_vote` to the `std::uint8_t` value `1`.
- **Evaluation order:** in `request_vote{.term = r.u64(), .last_log_index = r.u64(), ...}`, C++ guarantees
  that the initializers in braces run **from left to right**. That is why reading fields this way is correct.
  Function arguments, as in `f(r.u64(), r.u64())`, have **no** guaranteed order. Never decode like that.

**Check:** `[codec]` tests:
- Round trip for each message type, including `append_entries` with 0, 1 and several entries.
- Every possible truncation of a valid datagram (loop over lengths 0…n−1) returns an error and does not crash.
- An unknown type or version returns `invalid_value`.

#### Step 1.4: KV commands and the state machine (`hammurabi_kv`, no sessions yet)

**Goal:** A key-value map that executes `get`, `put`, `remove` and `cas` and can encode them.

**Build:** `include/hammurabi/kv/command.h`, `state_machine.h`:

```cpp
namespace hammurabi::kv {

struct get    { std::string key; };
struct put    { std::string key; std::string value; };
struct remove { std::string key; };
struct cas    { std::string key; std::optional<std::string> expected; std::string desired; };
using operation = std::variant<get, put, remove, cas>;   // each struct also gets a defaulted operator==

enum class operation_type : std::uint8_t { get = 1, put = 2, remove = 3, cas = 4 };  // the tag on the wire

enum class status : std::uint8_t { ok = 1, not_found = 2, cas_failed = 3 };
struct result { status code = status::ok; std::optional<std::string> value; };

class state_machine {
public:
    result apply(const operation& op);                // phase 5.2 changes this to take a command
    [[nodiscard]] result read(const get& op) const;   // used by ReadIndex in phase 8
private:
    result execute(const get& op) const;
    result execute(const put& op);
    result execute(const remove& op);
    result execute(const cas& op);
    std::map<std::string, std::string> data_;
};

[[nodiscard]] std::vector<std::byte> encode(const operation& op);
[[nodiscard]] std::expected<operation, wire::decode_error> decode_operation(std::span<const std::byte> bytes);

} // namespace hammurabi::kv
```

One method worked out:

```cpp
result state_machine::apply(const operation& op) {
    return std::visit([this](const auto& o) { return execute(o); }, op);
}

result state_machine::execute(const put& op) {
    data_.insert_or_assign(op.key, op.value);
    return {.code = status::ok, .value = std::nullopt};
}
```

Semantics of the others:
- `get` returns `ok` with the value, or `not_found`.
- `remove` returns `ok`, or `not_found` if the key was absent.
- `cas` succeeds if the current value equals `expected`. An `expected` of `nullopt` means "only if the key is
  absent". On failure, `cas` returns `cas_failed` together with the current value, so the client sees why.

**Why this way:**
- Keys and values are strings: they can be encoded, compared and replicated. That is what a replicated state
  machine needs, unlike the old `std::any`.
- `std::map` keeps iteration order deterministic (section 5.11).
- There is no mutex, because one thread owns the state machine (section 5.4).
- The state machine knows nothing about Raft. It is just a map with commands, easy to test on its own.

**Check:** `[kv]` tests: every operation including the edge cases (cas on a missing key, cas with `nullopt`
on an existing key, remove twice), plus an encode/decode round trip for each operation.

---

### Phase 2: Leader election

#### Step 2.1: Node skeleton, storage interface, single-node election

**Goal:** A `raft::node` exists; a one-node cluster elects itself leader; a three-node member sends
`RequestVote` after its election timeout.

**Build:**

```cpp
namespace hammurabi::raft {

struct config {
    node_id self = 0;
    std::vector<node_id> members;           // all nodes, including self
    int election_timeout_ticks = 15;        // actual timeout is random in [t, 2t)
    int heartbeat_interval_ticks = 5;
    std::size_t max_append_bytes = 1300;    // fits in one 1400-byte datagram (step 4.4)
    std::uint64_t random_seed = 0;
};

struct hard_state {
    term_t term = 0;
    std::optional<node_id> voted_for{};
    bool operator==(const hard_state&) const = default;
};
struct persistent_state { hard_state hard{}; std::vector<log_entry> log{}; };

class storage { /* see section 5.7 */ };

class memory_storage final : public storage {
public:
    memory_storage() = default;
    explicit memory_storage(persistent_state initial);  // tests can start nodes with a prepared log
    // ... overrides
private:
    persistent_state state_;
};

enum class role : std::uint8_t { follower, candidate, leader };
struct not_leader { std::optional<node_id> leader_hint{}; };
struct command_too_large {};  // step 4.4

struct output {
    std::vector<envelope> messages{};
    std::vector<std::pair<log_index, log_entry>> committed{};
};

class node {
public:
    node(config cfg, storage* store);  // loads persistent state from store

    void tick();
    void receive(const envelope& env);
    [[nodiscard]] std::expected<log_index, std::variant<not_leader, command_too_large>>
    propose(std::vector<std::byte> command);  // step 4.1; command_too_large: step 4.4
    [[nodiscard]] output take_output();

    [[nodiscard]] role current_role() const;
    [[nodiscard]] term_t current_term() const;
    [[nodiscard]] std::optional<node_id> leader_hint() const;
    [[nodiscard]] log_index commit_index() const;
    [[nodiscard]] std::span<const log_entry> log() const;
    [[nodiscard]] node_id id() const { return cfg_.self; }

private:
    struct follower_state  { std::optional<node_id> leader; };
    struct candidate_state { std::set<node_id> votes; };
    struct leader_state    { std::map<node_id, log_index> next_index; std::map<node_id, log_index> match_index; };

    void handle(node_id from, const request_vote& m);        // one overload per message type
    void reject_stale(node_id from, const request_vote& m);  // one overload per message type, like handle()
    void adopt_term(term_t term);        // higher term seen: new term, no vote, follower (persisted)
    void become_follower(std::optional<node_id> leader);
    void become_candidate();
    void become_leader_if_won();         // become_leader() once the votes are a majority
    void become_leader();
    void reset_election_timer();         // picks a new random timeout
    void send(node_id to, message msg);  // appends to out_.messages
    void send_append_entries(node_id peer);  // step 4.1
    void broadcast_append_entries();     // step 2.3
    [[nodiscard]] std::size_t majority() const { return cfg_.members.size() / 2 + 1; }
    [[nodiscard]] log_index last_log_index() const { return log_.size(); }
    [[nodiscard]] term_t term_at(log_index index) const;  // 0 for index 0
    void truncate_log_from(log_index index);                 // step 4.1
    void append_to_log(std::span<const log_entry> entries);  // step 4.1; persisted, then added to log_
    void advance_commit_index(log_index index);              // step 4.1; follower
    void maybe_advance_commit();                             // step 4.3; leader

    config cfg_;
    storage* storage_;             // a pointer: clang-tidy flags reference members
    std::mt19937_64 rng_;
    hard_state hard_;              // persistent
    std::vector<log_entry> log_;   // persistent; entry with index i lives at log_[i - 1]
    log_index commit_index_ = 0;   // volatile
    log_index handed_out_ = 0;     // volatile; "lastApplied" from the paper (see step 4.3)
    std::variant<follower_state, candidate_state, leader_state> role_;
    int election_elapsed_ = 0;
    int election_timeout_ = 0;
    int heartbeat_elapsed_ = 0;
    output out_;
};

} // namespace hammurabi::raft
```

`tick()` in full:

```cpp
void node::tick() {
    if (std::holds_alternative<leader_state>(role_)) {
        if (++heartbeat_elapsed_ >= cfg_.heartbeat_interval_ticks) {
            heartbeat_elapsed_ = 0;
            // step 2.3: send heartbeats
        }
    } else if (++election_elapsed_ >= election_timeout_) {
        become_candidate();
    }
}
```

`become_candidate()` does the following:
- Increment the term, vote for itself, and **persist** (`storage_->save_hard_state`).
- Set `role_ = candidate_state{.votes = {cfg_.self}}` and reset the election timer.
- Send `request_vote` to every other member.
- Call `become_leader_if_won()`: if its own vote is already a majority (a one-node cluster), it becomes
  leader immediately.

**Why this way:**
- The node keeps its own copy of the log in memory (`log_`) and uses `storage` only as a "write-through
  journal". Reads never touch the disk. Without snapshots the whole log is in memory anyway.
- Roles are a `std::variant` of small structs. Each role keeps exactly the data it needs: a candidate's
  `votes` cannot exist while the node is leader. Switching role is a plain assignment
  (`role_ = leader_state{...}`). Nothing deletes itself, so the use-after-free from the old code is impossible.
- `storage` is a classic abstract class with virtual functions. Choosing the implementation at runtime is
  exactly what we need (memory in tests, files in the server). The cost of a virtual call is irrelevant next
  to an `fsync`.

**C++ notes:**
- `std::holds_alternative<T>(v)` asks a variant "do you currently hold a T?".
- `std::get_if<T>(&v)` returns a pointer to the T, or `nullptr`. It is the safe way to "use leader data if I am leader".

**Check:** `[election]` tests:
- A one-node cluster is leader after at most 30 ticks.
- In a three-node config, a node emits exactly two `request_vote` envelopes after its timeout.
- The term was persisted: `memory_storage` has `term == 1, voted_for == self`.
- The timeout is random but reproducible: same seed, same tick count; different seeds give different counts.

#### Step 2.2: Voting

**Goal:** A node grants or refuses votes exactly as Figure 2 and §5.4.1 say.

**Build:** First the term rules that apply to **every** message, in one central place. After them, a handler
only ever sees messages from the current term:

```cpp
void node::receive(const envelope& env) {
    std::visit([&](const auto& m) {
        if (m.term > hard_.term) {
            adopt_term(m.term);         // Figure 2, "Rules for All Servers"
        }
        if (m.term < hard_.term) {
            reject_stale(env.from, m);  // Figure 2: "Reply false if term < currentTerm"
            return;
        }
        handle(env.from, m);            // from here on: m.term == hard_.term
    }, env.msg);
}
```

`reject_stale` has one overload per message type, next to `handle`: requests get a "no" with our term (so the
sender learns it is behind), replies from an old term are dropped. `adopt_term` sets the new term, forgets
the vote, persists both and becomes a follower without a known leader.

Then the vote handler in full, because every line matters:

```cpp
void node::handle(node_id from, const request_vote& m) {
    // §5.4.1: only vote for a candidate whose log is at least as up to date as ours.
    // "Up to date" compares the last term first, then the last index.
    const bool log_ok = std::pair{m.last_log_term, m.last_log_index} >=
                        std::pair{term_at(last_log_index()), last_log_index()};
    const bool can_vote = !hard_.voted_for || *hard_.voted_for == from;  // "== from": a duplicate request
    const bool grant = can_vote && log_ok;
    if (grant) {
        hard_.voted_for = from;
        storage_->save_hard_state(hard_);  // persist BEFORE the reply leaves (section 5.7)
        reset_election_timer();            // don't start a competing election right after voting
    }
    send(from, request_vote_reply{.term = hard_.term, .granted = grant});
}
```

**Why this way:**
- No handler compares terms. `receive` has adopted newer terms and answered older ones, so every handler
  works with `m.term == hard_.term`. One invariant in one place instead of a check in every handler.
- A new message type without a `reject_stale` overload does not compile, so it cannot forget the rule.
- A leader or candidate already voted for itself in this term, so `can_vote` is false for others. No special
  cases per role are needed.
- `*hard_.voted_for == from` lets a candidate whose reply was lost ask again. With UDP, this happens.

**Example for the up-to-date rule.** Our last entry is (term 3, index 7).

| Candidate's last entry | Grant? | Why |
|---|---|---|
| (term 4, index 2) | yes | a higher last term wins, even with a shorter log |
| (term 3, index 7) | yes | equal |
| (term 3, index 6) | no | same term, shorter log |
| (term 2, index 9) | no | lower last term, even with a longer log |

**C++ notes:** `std::pair` compares lexicographically: first by `.first`, and only if equal by `.second`.
That is exactly the rule from the paper, in one line.

**Check:** `[election]` table-driven tests using `memory_storage` with prepared logs and terms. Cover the
cases from the table, plus: already voted for another node, same node asks again, older term, newer term
(the node becomes follower and can vote).

#### Step 2.3: Winning, heartbeats, stepping down

**Goal:** Three nodes connected by hand elect exactly one leader, which sends heartbeats; higher terms make
leaders and candidates step down.

**Build:**
- `handle(request_vote_reply)`: if candidate and `m.granted`, insert `from` into
  `votes` and call `become_leader_if_won()`.
- `become_leader()`: set up `leader_state` (next index = last index + 1, match index = 0 for every peer) and
  send heartbeats immediately (`broadcast_append_entries()`).
- Heartbeat: `append_entries` with no entries. `prev_log_index`/`prev_log_term` are taken from `next_index`.
- `handle(append_entries)` (simple version; phase 4 adds the log part):
  - Older terms never get here (`reject_stale` replies `success = false`).
  - Call `become_follower(from)` (a candidate in the same term steps down; everyone resets the election
    timer) and reply `success = true`.
- `handle(append_entries_reply)`: ignore for now (phase 4).
- A small test helper `deliver_all(nodes)` that moves messages from each node's output to the receivers
  until nothing is left.

**Why this way:** Stepping down on a higher term happens in `receive()` for all message types at once,
written once. The old code repeated that rule in about ten places. A leader that receives `append_entries`
for its *own* term would mean two leaders in one term; it gets an `assert`, because it can only be a bug.

**Check:** `[election]` tests with three nodes and `deliver_all`:
- Exactly one leader.
- Followers know the leader (`leader_hint()`).
- Heartbeats keep followers from starting elections over 1000 ticks.
- A node that receives a message with a higher term steps down.
- The "duplicate vote" scenario: a reply delivered twice is still one vote.

---

### Phase 3: The simulation

#### Step 3.1: Simulated clock, network and cluster

**Goal:** A test can run a whole cluster for thousands of ticks in milliseconds, deterministically.

**Build:** `tests/sim/` as a test-only library `hammurabi_sim`:

```cpp
namespace hammurabi::sim {

using tick_t = std::uint64_t;

template<typename P>
concept routable = std::copyable<P> && std::same_as<decltype(P::from), decltype(P::to)> &&
                   std::totally_ordered<decltype(P::from)>;  // std::set<address> needs operator<

template<routable Packet>   // reused for client traffic in step 5.3
class network {
public:
    using address = decltype(Packet::from);

    explicit network(std::uint64_t seed);
    void send(Packet packet, tick_t now);              // all faults are decided here, not on delivery
    [[nodiscard]] std::vector<Packet> deliver(tick_t now);  // packets due by now, in a fixed order
    // fault controls: step 3.2
private:
    struct in_flight { tick_t due; std::uint64_t seq; Packet packet; };  // seq breaks ties deterministically
    std::vector<in_flight> queue_;
    std::mt19937_64 rng_;
    std::uint64_t next_seq_ = 0;
};

class cluster {
public:
    cluster(std::size_t size, std::uint64_t seed);
    // Neither copyable nor movable: nodes hold raw pointers into storages_.
    cluster(const cluster&) = delete;
    cluster& operator=(const cluster&) = delete;
    cluster(cluster&&) = delete;
    cluster& operator=(cluster&&) = delete;
    ~cluster() = default;

    void step();                                       // one tick for the whole world
    void run_for(tick_t ticks);
    [[nodiscard]] bool run_until(const std::function<bool()>& condition, tick_t limit);
    [[nodiscard]] std::optional<raft::node_id> leader() const;  // the leader with the highest term, if any
    // Exactly one leader, everyone else a follower, all in the same term (step 3.2).
    [[nodiscard]] bool has_stable_leader() const;
    raft::node& node(raft::node_id id);
    network<raft::envelope>& net();
    [[nodiscard]] tick_t now() const;
    [[nodiscard]] std::string history() const;         // the last 200 events
    [[nodiscard]] std::string describe() const;        // role and term of every node
private:
    tick_t now_ = 0;
    std::mt19937_64 seeder_;                           // derives the seeds of the network and the nodes
    network<raft::envelope> net_;
    std::map<raft::node_id, std::unique_ptr<raft::memory_storage>> storages_;  // survive crashes (phase 6)
    std::map<raft::node_id, std::unique_ptr<raft::node>> nodes_;
    std::deque<std::string> history_;
    invariant_checker invariant_checker_;              // step 3.2
};

} // namespace hammurabi::sim
```

`step()` does the same thing in the same order every time:
1. Advance the clock and deliver all due packets to their nodes.
2. In id order, tick each node and move its output into the network.
3. Check the invariants (step 3.2).

Also add `std::formatter` specializations for the Raft messages in `include/hammurabi/raft/format.h`, so
`std::format("{}", env)` prints e.g. `1→2 AppendEntries{term=3, prev=5/2, entries=2, commit=4}`. The simulation
keeps the last 200 events. A test prints them with Catch2's `UNSCOPED_INFO(c.describe() << c.history())`, so
you can read what happened when it fails.

**Why this way:**
- All randomness in one test comes from one seed. A failing seed can be replayed exactly, as often as needed.
  This is what turns a "flaky distributed bug" into an ordinary debugging session.
- The network is a class template because in phase 5 the same logic carries client requests.

**C++ notes:** A `std::formatter<T>` specialization (C++20) teaches `std::format`/`std::print` how to print our
own types. It is the modern replacement for `operator<<`.

**Check:** `[sim]` tests:
- Clusters of 1, 3, 5 and 7 nodes elect a leader within 300 ticks.
- Two runs with the same seed produce the same leader at the same tick.

#### Step 3.2: Faults and the first invariant

**Goal:** The simulated network can lose, delay, duplicate and partition. After every step, the simulation
checks that there is never more than one leader per term.

**Build:**
- Fault controls on `network`, using integer probabilities per mille to keep them deterministic across
  platforms (section 5.11). The helpers `chance` and `random_between` live in `tests/sim/random.h`.

```cpp
void set_loss(int per_mille);
void set_duplication(int per_mille);
void set_delay(tick_t min, tick_t max);
// Packets only flow inside a group; nodes not listed form one more group.
// Replaces any previous partition or isolation.
void partition(const std::vector<std::set<address>>& groups);
void isolate(address id);  // cuts id off from everyone, on top of the current partition
void heal();
```
- An `invariant_checker` that remembers, for each term, which node was leader. The cluster calls
  `observe_leader(id, term, now)` after each step, for each node in the leader role. If a second node is leader
  in a term that already has one, it throws `invariant_violation`; the cluster adds the event history to the
  message, so the test fails with the trace (**Election Safety**).
- **Chaos test:** for seeds 1…50 (via Catch2 `GENERATE`), run 5 000 ticks while random faults are switched on
  and off in epochs of 50–300 ticks, so that a fault lasts long enough for elections to happen. Then heal
  everything and require `has_stable_leader()` within 500 ticks. Use `CAPTURE(seed)`, so a failure tells you
  which seed to replay. An environment variable `HAMMURABI_SEED` runs a single seed.

**Why this way:** Single scenario tests ("isolate the leader") check what we thought of. Random faults with
a checker running all the time find what we did not think of. Checking after **every** step catches a
violation at the moment it happens, not 3 000 ticks later.

**Check:** `[sim]` tests:
- Isolate the leader: a new leader appears in a higher term.
- Heal: the old leader steps down.
- A 2/3 split in a 5-node cluster: only the majority side elects a leader.
- The chaos test passes for all 50 seeds.

`ctest --preset conan-debug -L sim`.

---

### Phase 4: Log replication

#### Step 4.1: Leader appends; follower checks consistency

**Goal:** `propose()` adds an entry on the leader; followers accept it only if their log matches the leader's
up to that point.

**Build:**
- `propose(data)`: if not leader, return `std::unexpected{not_leader{leader_hint()}}`. Otherwise:
  1. Create `log_entry{.term = hard_.term, .kind = entry_kind::command, .data = std::move(data)}`.
  2. Call `storage_->append` and push the entry onto `log_`.
  3. Send `append_entries` to every peer and return the new index.
- `send_append_entries(peer)`: send the entries from `next_index[peer]` to the end, with `prev_log_index =
  next_index − 1` and `prev_log_term = term_at(prev_log_index)`. Heartbeats call the same function and
  therefore **re-send** unconfirmed entries automatically.
- `handle(append_entries)`, the most important function in Raft, shown in full:

```cpp
void node::handle(node_id from, const append_entries& m) {
    // receive() has handled other terms: m.term == hard_.term (older ones went to reject_stale).
    assert(!std::holds_alternative<leader_state>(role_));  // Election Safety: two leaders in one term
    become_follower(from);  // resets the timer and remembers the leader

    // 1. Consistency check: do we have the entry the new entries follow?
    if (m.prev_log_index > last_log_index() || term_at(m.prev_log_index) != m.prev_log_term) {
        send(from, append_entries_reply{.term = hard_.term, .success = false, .match_index = 0,
                                        .last_log_index = last_log_index()});
        return;
    }

    // 2. Skip entries we already have. Stop at the first new or conflicting one.
    auto first_new = m.entries.begin();
    log_index index = m.prev_log_index + 1;
    while (first_new != m.entries.end() && index <= last_log_index() && term_at(index) == first_new->term) {
        ++first_new;
        ++index;
    }
    if (first_new != m.entries.end()) {
        if (index <= last_log_index()) {
            truncate_log_from(index);  // conflict: drop it and everything after (persisted)
        }
        append_to_log(std::span{first_new, m.entries.end()});  // persisted, then added to log_
    }

    // 3. Commit what the leader has committed, but only as far as we have verified (step 4.3).
    const log_index last_verified = m.prev_log_index + m.entries.size();
    advance_commit_index(std::min(m.leader_commit, last_verified));

    send(from, append_entries_reply{.term = hard_.term, .success = true, .match_index = last_verified,
                                    .last_log_index = last_log_index()});
}
```

**Why "skip, then truncate only on conflict"? An example with reordering.** The leader sends message M1 with
entries 5–6, and shortly after, M2 with entries 5–7. UDP delivers M2 first: our log now ends at 7, and we told
the leader "match 7". Then M1 arrives late.

- A naive implementation that "replaces everything after `prev_log_index`" would delete entry 7, which we
  already confirmed. The leader might already count it as committed. That is a safety violation.
- Our loop sees that 5 and 6 match, finds nothing new, and deletes nothing. The reply says "match 6"; the
  leader takes the maximum it has seen, so 7 stays confirmed.

**Why `min(leader_commit, last_verified)`?** Example: our log has entries 5–6 left over from an old term that
the current leader never had. The leader sends `prev = 3`, one entry (index 4), and `leader_commit = 6`.
We verified only up to index 4. Our 5–6 may be different from the leader's 5–6. Committing them would
apply entries that may be wrong. Using `min(6, 4) = 4` is correct.

**Check:** `[replication]` unit tests built from **Figure 7 of the paper**. Prepare follower logs (a)–(f) with
`memory_storage` and send the leader's `append_entries`. Check the result:
- reject (missing entries),
- accept and truncate (conflicting entries),
- accept without truncating (the stale-message case above).

#### Step 4.2: Leader tracks followers; backtracking

**Goal:** The leader learns how far each follower is and repairs followers that diverge.

**Build:** `handle(append_entries_reply)`:

```cpp
void node::handle(node_id from, const append_entries_reply& m) {
    auto* leader = std::get_if<leader_state>(&role_);
    if (leader == nullptr) {
        return;  // we are no longer leader (replies from other terms never get here, see receive())
    }
    const auto it = leader->match_index.find(from);
    if (it == leader->match_index.end()) {
        return;  // not one of our peers: don't let operator[] create an entry for it
    }
    if (m.success) {
        it->second = std::max(it->second, m.match_index);
        leader->next_index[from] = std::max(leader->next_index[from], m.match_index + 1);
        maybe_advance_commit();  // step 4.3
    } else {
        // Go back, but jump straight to the follower's end if its log is short,
        // and never below what we already know matches.
        auto& next = leader->next_index[from];
        next = std::max(it->second + 1, std::min(next - 1, m.last_log_index + 1));
        send_append_entries(from);
    }
}
```

**Why this way:** `std::max` makes every update **monotonic**, meaning values only grow. An old or duplicated
reply therefore cannot move the leader backwards. The `last_log_index` hint skips many round trips when a
follower is far behind. A follower that missed 1 000 entries is repaired in one step instead of 1 000.

**Check:** `[replication]` tests:
- A follower that is far behind catches up in a few rounds.
- A follower with conflicting entries ends with exactly the leader's log.
- Duplicated and reordered replies leave `next_index`/`match_index` correct.

#### Step 4.3: Commit index and the no-op entry

**Goal:** Entries become committed when they are on a majority, with the special rule from §5.4.2, and
committed entries are handed out to the host.

**Build:**

```cpp
void node::maybe_advance_commit() {
    const auto& leader = std::get<leader_state>(role_);
    auto matched = leader.match_index | std::views::values | std::ranges::to<std::vector>();
    matched.push_back(last_log_index());                 // the leader counts itself
    std::ranges::sort(matched, std::greater{});
    const log_index candidate = matched[majority() - 1];  // stored on at least a majority
    if (candidate > commit_index_ && term_at(candidate) == hard_.term) {
        commit_index_ = candidate;                        // §5.4.2: count only current-term entries
    }
}
```

*Example:* five nodes, leader in term 3.
- Match indices: leader 7, peers 7, 5, 5, 2. Sorted descending: 7, 7, 5, 5, 2.
- `majority() = 3`, so `matched[2] = 5`: index 5 is stored on at least three nodes.
- If entry 5 has term 3, the commit index becomes 5.

`take_output()` moves all entries from `handed_out_ + 1` up to `commit_index_` into `out.committed` and
advances `handed_out_`. `become_leader()` now appends a **no-op entry** (`entry_kind::noop`) in the new term.
`become_leader()` and `propose()` call `maybe_advance_commit()` right after appending, because a 1-node cluster
gets no replies that would trigger it.

**Why the term check and the no-op? Figure 8 of the paper, step by step** (five nodes S1–S5):

1. Term 2: S1 is leader and replicates entry `i=2` to S2 only, then crashes.
2. Term 3: S5 becomes leader (votes from S3, S4, S5) and writes a different entry at `i=2`. It reaches no
   one else and crashes.
3. Term 4: S1 is leader again and copies its old entry `i=2` (term 2) to S3. Now S1, S2 and S3 have it, a
   majority. **If S1 counted this as committed**, it might tell a client "ok"…
4. …and then crash. S5 can win term 5 (its last term, 3, beats the others' 2). S5 overwrites `i=2`
   everywhere. The "committed" entry is gone.

Rule: a leader only commits an entry **of its own term** by counting replicas. Earlier entries become
committed indirectly, because the log matching property guarantees everything before a committed entry is
committed too. The no-op entry gives a new leader a current-term entry right away. Without it, entries from
earlier terms would stay uncommitted until the next client write. Phase 8 also relies on it.

**C++ notes:** `leader.match_index | std::views::values | std::ranges::to<std::vector>()` reads "take the
values of the map and collect them into a vector". `std::ranges::to` (C++23) is the missing piece that
turns a lazy view back into a container.

**Check:** `[replication]` tests:
- A proposal on a 3-node cluster is committed on all nodes and appears in `committed` exactly once.
- **Figure 8:** prepare the logs of situation 3 with `memory_storage`. Assert that index 2 does **not**
  become committed while only term-2 entries are on the majority, and that it does once the term-4 no-op is.
- A 1-node cluster commits immediately.

#### Step 4.4: Batching and the datagram size limit

**Goal:** The entries in an `append_entries` message never exceed `max_append_bytes`, so the encoded message
fits in one 1400-byte datagram, and a long backlog is sent in several batches.

**Build:** `send_append_entries` adds entries while `encoded_size` (step 1.3) keeps the total within the
budget. The budget counts entries only; the header and fixed fields add 46 bytes, so the largest message is
1300 + 46 = 1346 bytes (54 and 1354 bytes since step 8.1 added the `u64` read round). It always sends at least
one entry. `propose` returns `command_too_large` when `encoded_size(entry) > max_append_bytes`.

The success branch of `handle(append_entries_reply)` now also sends the next batch:

```cpp
if (m.success) {
    if (m.match_index > it->second) {
        it->second = m.match_index;
        leader->next_index[from] = std::max(leader->next_index[from], m.match_index + 1);
        maybe_advance_commit();
        if (leader->next_index[from] <= last_log_index()) {
            send_append_entries(from);
        }
    }
}
```

**Why this way:**
- A datagram that gets too big is fragmented or dropped (section 5.6).
- The node never produces bytes here. It only needs a size, so it asks `encoded_size` and leaves `encode` to
  the host (phase 7). The format knowledge stays in the codec.
- Every heartbeat re-sends from `next_index`, so batches would continue without the reply-driven send, but only
  at one batch per heartbeat: 1300 bytes per 50 ms, or about 26 KB/s. A heartbeat still restarts the chain when
  a message is lost.
- The send happens only when a reply moved `match_index` forward, so a duplicated or old reply sends nothing.
  This replaces the `std::max` from step 4.2 and keeps the updates monotonic.
- `propose` can no longer create an entry that exceeds the budget. "At least one entry" remains for logs that
  already hold a larger one, for example after lowering `max_append_bytes`. Without it the follower would stall
  forever.

**Check:** `[replication]`:
- After 1 000 proposals with a lagging follower, no encoded message is larger than 1400 bytes, and the
  follower catches up. The simulation passes envelopes without encoding them, so the test calls `encode(env)`.
- A proposal of 1287 bytes is accepted; one of 1288 bytes returns `command_too_large` and leaves the log unchanged.
- A success reply sends the next batch while the follower is behind. A duplicate of that reply sends nothing,
  and neither does a reply from a follower that has caught up.
- An entry larger than `max_append_bytes` in a prepared log is still sent, on its own.

#### Step 4.5: Replication invariants and chaos

**Goal:** The simulation checks all of Raft's safety properties continuously while clients propose under faults.

**Build:** Extend `invariant_checker`:
- **Log Matching:** for any two nodes, if both have an entry with the same index and term, all earlier
  entries are identical. Checking only the highest common index pair is enough, because the property is
  inductive.
- **State Machine Safety:** record every committed entry handed out by any node, by index. Any later handout
  for the same index must be identical.
- **Leader Completeness:** when a node becomes leader, its log contains every entry ever handed out as committed.
- Chaos test: like step 3.2, plus random `propose()` calls on whatever node is leader.

**Why this way:** These are the five safety properties from Figure 3 of the paper, together with Election
Safety from step 3.2 and "leader append-only", which holds by construction. With continuous checking under
random faults, a passing test suite is strong evidence of correctness, not just "it worked once".

**Check:** `ctest --preset conan-debug -L sim`. All seeds pass. Also run once with sanitizers (section 6.5).

---

### Phase 5: Replica, client sessions, linearizability

#### Step 5.1: The replica: Raft plus the KV state machine (reads through the log)

**Goal:** A sans-I/O `replica` accepts client requests, runs them through Raft and returns answers.

**Build:** `hammurabi_kv` gets the client protocol types; `hammurabi_replica` gets the glue:

```cpp
namespace hammurabi::kv {
// command.h: status and result live next to operation; the state machine and the protocol both use them.
struct result { status code = status::ok; std::optional<std::string> value{}; };

// protocol.h
struct request { operation op; };   // step 5.2 adds client_id and sequence
struct not_leader { std::optional<std::string> leader_address{}; };  // client address of the leader, if known
enum class rejection : std::uint8_t { too_large = 1, malformed = 2, session_expired = 3 };
using response = std::variant<result, not_leader, rejection>;
// + encode/decode for request and response
}

namespace hammurabi {
using request_id = std::uint64_t;   // chosen by the host; identifies the waiting client

// Key and value bytes per request, so every command fits into one UDP datagram (section 5.6).
inline constexpr std::size_t max_payload_bytes = 1024;

struct replica_output {
    std::vector<raft::envelope> messages;
    std::vector<std::pair<request_id, kv::response>> responses;
};

class replica {
public:
    replica(raft::config cfg, raft::storage* store, std::map<raft::node_id, std::string> client_addresses);
    void tick();
    void receive(const raft::envelope& env);
    void submit(request_id id, const kv::request& req);  // the answer comes later, via take_output()
    [[nodiscard]] replica_output take_output();
    [[nodiscard]] const raft::node& node() const;
    [[nodiscard]] const kv::state_machine& machine() const;   // tests check that every copy agrees
private:
    struct pending { raft::term_t term; request_id id; };
    raft::node node_;   // declared before client_addresses_: the constructor checks the addresses first
    kv::state_machine machine_;
    std::map<raft::log_index, pending> pending_;   // which client waits for which log index
    std::map<raft::node_id, std::string> client_addresses_;
    replica_output out_;
};
}
```

**Two formats, kept apart.** The **log format** (`kv::encode(operation)`) is what Raft replicates and, from
phase 6, writes to disk. The **client format** (`kv::encode(request)`, `kv::encode(response)`) is what the CLI
and a server exchange over TCP in phase 7. Only the client format carries a version byte and the answers that
never reach the log (`not_leader`, `rejection`). `submit()` therefore proposes `kv::encode(req.op)`, never the
encoded request. Both formats are built from the same composable helpers, `kv::write(writer&, const operation&)`
and `kv::read_operation(reader&)`, which leave `finish()` to the caller.

The client format:

```
request:   u8 version │ operation
response:  u8 version │ u8 type │ body
           type 1 = result      u8 status │ optional value
           type 2 = not_leader  optional address
           type 3 = rejection   u8 rejection
optional string = u8 present (0/1) │ [string]      (wire::writer/reader::optional_string)
```

The decoders check shape, not policy: a 2 KiB `put` decodes fine, so the replica can answer `too_large`
instead of `malformed`.

The constructor throws `std::runtime_error` if the client addresses don't name exactly the configured members.
In phase 7 they come from the command line, so this is bad input, not a programming error.

`submit()` handles the size limit and the errors from `propose`:
- If the key and value together exceed `max_payload_bytes` (section 5.6; for `cas`, count key, expected and
  desired), answer `rejection::too_large` without touching the log. This limit lives here because Raft only
  sees opaque bytes.
- `raft::not_leader` becomes `kv::not_leader` with the leader's client address.
- `raft::command_too_large` also becomes `rejection::too_large`. With the default budget this can't happen: a
  1 KiB command is about 1070 bytes as a log entry, session fields from step 5.2 included. It can with a smaller
  `max_append_bytes`.

`take_output()` drives everything:
1. Take the node's output and pass its messages on.
2. For every committed entry, in order: apply it if it is a command (a no-op has no result). An entry that does
   not decode throws: only `submit()` writes commands, so this is corruption (a damaged log file in phase 6).
3. Look up `pending_` at that index, **for no-ops too**: a new leader's no-op may have taken the index a client
   waits for. Same term: answer with the result. Different term: the entry was overwritten, so answer
   `not_leader`.
4. **Then**, if the node is no longer leader, answer every remaining pending request with `not_leader`. The
   client retries elsewhere; with sessions (next step) that is safe.
5. Return the output and start a fresh one (`std::exchange(out_, {})`).

**Why this way:**
- All answers flow through one channel (`responses`), including the immediate `not_leader` rejections. The
  host (phase 7) and the simulation (step 5.3) use the replica the same way. The simulation therefore tests
  the **real** request path, not a test-only copy.
- The term check in `pending` matters. One leader per term writes each index once, so the same term means
  our entry. A different term means a newer leader's entry, and if that entry is another client's `put`,
  answering with *its* result would tell our client "ok" for a write that never happened.
- **Apply first, then flush.** One `receive()` can both demote the old leader and commit its entry: the new
  leader's `append_entries` carries a higher term and a commit index that covers the entry. Applying first
  gives the client the real result instead of a `not_leader` that forces a needless retry.
- **The flush is needed** because the waiting index may never be reached. If the new leader's log is shorter
  and no client writes, nothing ever commits there again.

**C++ notes:**
- `node.leader_hint().transform([&](raft::node_id id) { return client_addresses_.at(id); })` turns "maybe a
  leader id" into "maybe an address" without an `if`. This is the monadic interface of `std::optional` (C++23).
- `std::visit` with the `overloaded` helper maps `propose`'s error variant and counts the payload of each
  operation kind. A new alternative breaks the build instead of being ignored silently.
- `[[maybe_unused]] const auto [_, inserted] = pending_.try_emplace(...); assert(inserted);`: without the
  attribute, a Release build (`NDEBUG`) warns about the unused binding.
- The enum readers (`read_status`, `read_rejection`, `read_operation`) use a `switch` **without** `default`,
  so `-Wswitch` points at them when step 5.2 adds a value.
- `kv/format.h` gives `std::formatter`s for operations, requests and responses; `tests/unit/kv_string_makers.h`
  hands them to Catch2, so a failed check prints `Result{ok, "1"} == NotLeader{"c2"}` instead of `{?}`.

**Also in this step:** `-Wimplicit-fallthrough` joins the warning flags (GCC has it in `-Wextra`, clang does
not). `cas` is encoded in member order (key, expected, desired), pinned by a golden-bytes test before phase 6
stores it on disk. Optional members get `{}`, so GCC's `-Wmissing-field-initializers` stays quiet when a test
leaves them out of a designated initializer.

**Check:** `[replica]` unit tests. `test_cluster` runs three replicas with `deliver_all`, and can isolate a
node, block single links and tick one replica alone:
- The constructor rejects client addresses that don't match the members.
- `put` then `get` returns the value; followers apply committed entries too (after the next heartbeat);
  `not_found` and `cas_failed` results pass through unchanged.
- A single-node cluster answers at the next `take_output()`.
- A request to a follower answers `not_leader` with the right address, at once, without side effects.
- Exactly 1 KiB is accepted; one byte more answers `rejection::too_large` and adds nothing to the log, for
  every operation kind; Raft's `command_too_large` also answers `too_large`.
- A pending request is answered with `not_leader` when the leader steps down (the flush).
- An entry overwritten by another leader's entry answers `not_leader`, not that leader's result (the term check).
- An entry that commits in the same batch as the step-down answers with the result (apply first).

The codec gets `[protocol]` tests: round trips, every truncation, trailing bytes, invalid values and golden
bytes.

#### Step 5.2: Client sessions (each write runs at most once)

**Goal:** Implement section 5.8: registering, sequence numbers, deduplication and deterministic eviction.

**Build:**
- `kv::operation` gains `register_client` (no fields, `operation_type::register_client = 5`).
- `kv::request` becomes `{ std::uint64_t client_id; std::uint64_t sequence; operation op; }`.
- The log stores a `kv::command { client_id, sequence, op }`: `u64 client_id │ u64 sequence │ operation`. It
  replaces `decode_operation` as the log decoder; the golden-bytes test pins the new layout.
- `kv::rejection` moves from `protocol.h` to `command.h`, next to `status` and `result`: the state machine now
  produces rejections too, and the protocol keeps using the same type.
- The client id comes back explicitly, as its own answer type:

```cpp
// command.h
struct registered { std::uint64_t client_id; };
using reply = std::variant<result, registered>;   // what an executed command answers

// protocol.h
using response = std::variant<result, registered, not_leader, rejection>;
```

  The client format gets `type 4 = registered │ u64 client_id`.
- `state_machine` takes `std::size_t max_sessions = 10'000` in its constructor, so tests can evict with 2 or 3.
- `std::expected<reply, rejection> state_machine::apply(std::uint64_t index, const command& cmd)`. The index is a
  plain integer, not `raft::log_index`: `hammurabi_kv` does not depend on `hammurabi_raft` (section 5.3).

```cpp
struct session { std::uint64_t last_sequence = 0; result last_result; std::uint64_t last_used = 0; };
std::map<std::uint64_t, session> sessions_;   // keyed by client id

// apply():
//   register_client           → create session (client id = index); return registered{index}
//   register_client with a client id → rejection::malformed
//   client_id == 0 (get only) → execute, no session; any other operation → rejection::malformed
//   unknown client id         → rejection::session_expired (never execute!)
//   seq == last_sequence      → return last_result (a retry; do not execute again), last_used = index
//   seq == last_sequence + 1  → execute, store result, last_used = index
//   anything else             → rejection::malformed (protocol violation; not executed, not stored)
//   then: if sessions_.size() > max_sessions → erase the one with the smallest last_used
```

`submit()` checks the request rules before anything reaches the log, and answers `rejection::malformed` if one
is broken. The decoder only checks shape (step 5.1), so these are policy:
- `client_id = 0` only for `get` and `register_client`, and then `sequence = 0`.
- `register_client` always has `client_id = 0`.
- A real client id needs `sequence ≥ 1`. Without this check, `sequence = 0` right after registering would equal
  `last_sequence` and be answered as a "retry".

In `take_output()`, the `std::expected` turns into a `response`: the error becomes the `rejection`
alternative, and a `std::visit` copies the `reply` alternative (`result` or `registered`) into the `response`.
The pending client's answer type therefore no longer depends on the operation. `payload_bytes` counts
`register_client` as 0 bytes.

**Why this way:** See section 5.8. The decision lives inside the state machine, so it is part of the
replicated, deterministic state: every node, including one replaying its log after a restart, decides the
same. That is also why sessions need no persistence of their own in phase 6: replaying the log rebuilds them.
- `std::expected<result, rejection>` says what happens: either the operation ran (with a result such as
  `cas_failed`), or it was refused without running. A `status::session_expired` would mix both and give the
  protocol two ways to say the same thing.
- `registered` instead of the id as text in `result.value`: invalid states cannot be expressed. A `result` never
  carries a client id, `registered` never carries a status, and the client does not parse a number out of a
  string. `session::last_result` stays a `result`: `register_client` has no session, so it is never deduplicated.
- A retry refreshes `last_used`: the client is evidently still alive. This is deterministic, since `index` is
  the same on every node.
- Eviction scans for the smallest `last_used` (`std::ranges::min_element` with a projection). That is O(n), but
  only `register_client` grows the map, so only it can trigger an eviction. A second index
  (`std::map<log_index, client_id>`) would make it O(log n) at the price of keeping two maps consistent.

**Check:** `[kv]` and `[replica]` tests:
- The same `(client, seq)` applied twice executes once and returns the same result twice.
- A sequence gap (or an older sequence number) answers `malformed` and changes nothing.
- **The `cas` example from section 5.8** in a replica test: commit a `cas`, drop the response, retry at the
  new leader → the client gets "ok", not "cas failed".
- Eviction removes the least recently used session (a retry counts as use); an evicted client gets
  `session_expired`.
- `submit()` answers `malformed` for every broken request rule, without touching the log.
- `register_client` answers `registered{index}` on every node.

The `[protocol]` tests cover the new request fields and `registered` the way step 5.1 covers the rest: round
trips, every truncation, trailing bytes, golden bytes.

#### Step 5.3: Simulated clients and recorded histories

**Goal:** The simulation runs clients that behave like the real CLI (register, retry, follow leader hints)
and records what every operation saw and when.

**Build, part 1: the cluster runs replicas.**
- `sim::cluster` now holds `replica`s instead of bare nodes; `hammurabi_sim` links `hammurabi_replica`. The
  client addresses of the nodes are `"n1"`, `"n2"`, …
- `replica_output` gains `committed`: after applying, the replica passes the node's committed entries on. The
  invariant checker needs them (State Machine Safety, step 4.5); the host in phase 7 ignores them.
- `cluster::node(id)` becomes `const`: tests only read roles, terms and logs. A test hands a request to a node
  with `cluster::submit(id, request)`; the answer is dropped.
- The chaos test of step 4.5 can no longer propose raw bytes: the replica treats a committed entry that is not
  a `kv::command` as corruption and throws. It submits sessionless `get`s with distinct keys instead
  (`client_id = 0` is allowed for `get`), so every entry is still distinct.
- `kv::state_machine` gets a defaulted `operator==` (data and sessions), so a test can check that all copies
  agree.

**Build, part 2: the client network.**

```cpp
namespace hammurabi::sim {
// Nodes and clients share one address space in the client network.
struct endpoint {
    enum class kind : std::uint8_t { node, client };
    kind role = kind::node;
    std::uint32_t id = 0;
    static constexpr endpoint node(raft::node_id id) { return {.role = kind::node, .id = id}; }
    static constexpr endpoint client(std::uint32_t id) { return {.role = kind::client, .id = id}; }
    auto operator<=>(const endpoint&) const = default;
};

struct client_packet {
    endpoint from;
    endpoint to;
    std::uint64_t op_number = 0;   // correlation, simulation only (see part 3)
    std::variant<kv::request, kv::response> body{};
};
}
```

- A second `network<client_packet>` (`cluster::client_net()`) carries requests and responses, so they too can
  be lost, delayed and duplicated.
- The body is typed, not encoded: the client format is covered by the `[protocol]` tests already.
- The cluster plays the **host** of phase 7. For a request packet it picks a fresh `request_id`, remembers
  `request_id → (client, op_number)` and calls `submit`. When the replica answers, the cluster sends the
  response back with the same `op_number` and forgets the route: the replica answers every request exactly once.

`step()` keeps one fixed order:
1. Advance the clock; deliver Raft packets to the replicas.
2. Deliver client packets: to a replica (through `submit`) or to a client.
3. In id order, tick each replica and distribute its output: messages to the Raft network, committed entries to
   the invariant checker, responses to the client network.
4. In id order, tick each client and send its requests.
5. Check the invariants.

**Build, part 3: the client.** `tests/sim/client.{h,cpp}`, without I/O like everything else:

```cpp
struct client_config {
    tick_t retry_after = 30;        // N: no answer → send the same request to the next node
    tick_t give_up_after = 500;     // M: record the operation as unknown
    tick_t no_leader_backoff = 5;   // not_leader without a hint: wait, then try the next node
    tick_t max_think = 5;           // pause between operations: 0…max_think ticks
    std::size_t operations = 20;    // then the client is done
    std::size_t keys = 3;           // operates on "k0", "k1", …
};

class client {
public:
    client(std::uint32_t id, std::map<std::string, raft::node_id> nodes, std::uint64_t seed, client_config cfg);
    void tick(tick_t now);
    void receive(const client_packet& packet, tick_t now);
    [[nodiscard]] std::vector<client_packet> take_output();
    [[nodiscard]] const std::vector<recorded_op>& history() const;
    [[nodiscard]] bool done() const;
};
```

What the client does:
1. Register (`client_id = 0`, `sequence = 0`). The answer `registered{id}` opens the session.
2. Then repeatedly, after a random think time: pick a random operation on a random key and send it to the
   current node. `get`, `put`, `remove` and `cas` are equally likely. Writes are numbered in the session
   (`sequence + 1`); a `get` goes without a session (`client_id = 0`, `sequence = 0`), like the CLI's in
   step 7.4. A numbered `get` would leave a gap in the session whenever a read is answered without the log, as
   the naive read of step 5.5 and ReadIndex in phase 8 do. Written values are unique (`"c2.17"`: client 2,
   operation 17), so the checker of step 5.4 can tell writes apart. `cas` expects the value this client last
   saw for the key.
3. Answers:
   - `result`: record it; the operation is done.
   - `not_leader` with a hint: send the same request to the hinted node at once. Without a hint: wait
     `no_leader_backoff` ticks, then try the next node.
   - `session_expired`: record **unknown**, because an earlier attempt may have run before the session was
     evicted (section 5.8). Then register again.
   - `malformed`, `too_large`: the client itself is broken; throw.
4. No answer within `retry_after`: send the **same** request (same sequence number) to the next node.
5. No answer within `give_up_after` of the first send: record **unknown**. After a write, register again.
   Continuing with the next sequence number is not possible: if the request never ran, that leaves a gap, and
   the state machine answers a gap with `malformed`. A `get` took no number, so the session goes on. Giving up
   on a registration records nothing; the client registers anew.

**Correlation.** Every operation, registrations included, gets a client-local `op_number`. The packet carries
it and the cluster echoes it. The client ignores answers with any other number. Without it, duplicates break
the history: the duplicated answer to operation 5 arrives after operation 6 was sent, and the client takes it
for the answer to 6. An answer to *any* attempt of the current operation is accepted, since deduplication makes
them all the same. Over TCP in phase 7 this is not needed: one connection carries one request.

**Recording.** `tests/sim/history.h`, which step 5.4 builds on:

```cpp
inline constexpr tick_t never = std::numeric_limits<tick_t>::max();

struct recorded_op {
    std::uint32_t client = 0;
    kv::operation op{};
    std::optional<kv::result> result{};   // nullopt = outcome unknown
    tick_t call = 0;                      // first send
    tick_t ret = 0;                       // answer received; never if unknown
    bool operator==(const recorded_op&) const = default;
};
```

Registrations are not recorded: they are not operations on the data. `cluster::add_client(cfg)` adds a client,
`cluster::operations()` returns the recorded operations of all clients, ordered by call tick.

**Why this way:**
- "Unknown" is a real outcome in distributed systems: the client cannot know whether a timed-out write took
  effect. The checker in the next step must handle it. Recording real tick times lets the checker know which
  operations overlapped in time.
- The client is sans-I/O like the replica, so it can be tested alone with hand-made packets before it runs
  inside the cluster.
- With the cluster as host, the simulation drives the real `submit()`/`take_output()` path, as step 5.1
  promised.
- Unique values cost nothing and make every `get` point at exactly one write.

**C++ notes:** `auto operator<=>(const endpoint&) const = default;` generates all six comparisons, memberwise in
declaration order (`role` first, then `id`). That satisfies `std::totally_ordered`, and so `routable`.

**Check:** `[sim]` tests:
- The client alone, with hand-made packets: it registers first and numbers its requests from 1; after
  `retry_after` it sends the same request to the next node; it follows a hint at once and waits after a
  `not_leader` without one; it ignores answers with an old `op_number`; after `give_up_after` it records unknown
  (`ret = never`) and registers again; `session_expired` is recorded as unknown; `malformed` throws.
- The chaos test of step 4.5 still passes, with submitted `get`s.
- Three clients, no faults: every operation completes (none unknown), `call ≤ ret`, and once every node has
  caught up, all state machines are equal.
- Loss and duplication on the client network only: retries still complete every operation, and the state
  machines are equal.
- The same seed gives the same recorded history.

#### Step 5.4: The linearizability checker

**Goal:** A function that decides whether a recorded history could have come from a single, correct copy of
the data.

**Build:** `tests/sim/linearizability.{h,cpp}`, on top of `recorded_op` from step 5.3 (`tests/sim/history.h`):

```cpp
// The first key (in key order) whose operations admit no valid order; nullopt if the history is linearizable.
[[nodiscard]] std::optional<std::string> non_linearizable_key(std::span<const recorded_op> history);
[[nodiscard]] inline bool is_linearizable(std::span<const recorded_op> history) {
    return !non_linearizable_key(history).has_value();
}
```

Returning the key, not only `false`, lets a failing chaos test print just the operations on that key.

**How it works (Wing & Gong search, with memoization):**
1. Split the history by key. Keys do not affect each other, so each key is checked alone; this keeps the
   search small. This is allowed because linearizability is **local** (Herlihy & Wing, 1990): a history is
   linearizable if and only if the operations on every single object are.
2. For one key, the model is `std::optional<std::string>` (absent, or a value). Search for an order of the
   operations that:
   - (a) respects real time: if A returned before B was called, A comes first;
   - (b) when replayed on the model, produces exactly the recorded results.
3. At each step, the candidates are operations that are **minimal**: no other remaining operation returned
   before they were called. Try each candidate on the model. If its result matches (an unknown result matches
   anything), recurse. Otherwise try the next candidate.
4. Remember `(set of done operations, model state)` pairs that already failed, so the same dead end is
   never searched twice.
5. Operations with unknown outcome may also be left out entirely. A timed-out write may simply never have
   happened. In the search this needs no extra branch: an unknown operation has `ret = never`, so it never forces
   another operation to wait for it, and the search succeeds as soon as every operation with a **known** result
   is placed. The unknown ones left over happen later, or never.

Details:
- **Same tick, no order.** Time is counted in whole ticks, so two events in the same tick cannot be ordered:
  A precedes B only if `A.ret < B.call`. Treating equal ticks as concurrent can never cause a false alarm.
- **An independent model.** The function that applies one operation to the model is written apart from
  `kv::state_machine`. A bug in the state machine is then not repeated in the checker that should catch it.
- **Malformed histories throw** `std::invalid_argument`: a registration (not an operation on the data),
  `call > ret`, and an unknown result whose `ret` is not `never`.

**Example.** Ticks are in brackets `[call, return]`:

| Client | Operation | Result | Time |
|---|---|---|---|
| 1 | `put x 1` | ok | [0, 10] |
| 2 | `get x` | `1` | [2, 5] |

This is linearizable: the put can "take effect" at tick 3, inside both intervals, before the get. Change the
get to `[12, 13]` returning `not_found`: the put had already returned at 10, so any order must put it first,
and the get must see `1`. Not linearizable.

**Why this way:** Invariants check Raft's internals. The linearizability checker checks what **clients**
experience, which is the promise we actually make. It is the same idea as Jepsen's Knossos and Porcupine,
in small.

**Check:** `[linearizability]` unit tests of the checker itself, with hand-written histories:
- Both examples above, and equal ticks counting as concurrent.
- A `cas` race.
- Unknown outcomes that must, or must not, be assumed to have happened.
- A history with a lost update must be rejected; so must the double execution of section 5.8, once a third
  client has seen the first run.
- The first bad key is reported; malformed histories throw.
- A long history (400 operations, up to five overlapping) is checked in milliseconds.

#### Step 5.5: Chaos tests with linearizability

**Goal:** Under random faults, recorded client histories are always linearizable.

**Build:** Combine steps 3.2, 4.5 and 5.3. Several clients, random faults, then heal and let all clients
finish, then run `is_linearizable` on the whole history. Keep the number of operations per key small (a few
dozen) so the check stays fast.

- Five nodes, four clients with 25 operations each on two keys: about 50 operations per key.
- Faults on both networks, changed every 50–300 ticks for 3000 ticks: the Raft network as in step 4.5; the
  client network with loss, duplication and delay, and sometimes one node that no client can reach.
- The clients think up to 150 ticks between operations, so their operations spread over the whole chaos
  phase. They give up after 150 ticks instead of 500, so faults leave operations with unknown outcomes, which
  the checker must handle.
- On failure the test prints the operations on the bad key (`non_linearizable_key`).
- The existing chaos tests of steps 3.2 and 4.5 get the `[chaos]` tag too.

**Why this way:** This is the strongest single test in the project. A deliberately broken variant shows that
the test has teeth. Temporarily answer `get` from the leader's local map without going through the log (the
naive read from section 5.9), and watch the test catch it within a few seeds. Then revert.

The experiment found a flaw in step 5.3 first: the simulated client numbered its `get`s. A `get` answered
without the log never reaches the session, so the next write had a gap and was rejected as `malformed`. Since
then a `get` goes without a session. With that fixed, the naive read fails 3 of 20 seeds, seed 1 among them: a
`cas` returns at tick 2107, and a `get` called at tick 2133 still returns the value from before the `cas`.

**Check:** `ctest --preset conan-debug -L chaos`. All seeds green. Record in the commit message how long the
suite takes.

---

### Phase 6: Persistence

#### Step 6.1: Crash and restart in the simulation

**Goal:** Nodes can crash and restart in the simulation, and all invariants and linearizability still hold.

**Build:**
- `cluster::crash(id)` destroys the replica (all volatile state is gone). While the node is down, packets to it
  are lost on arrival, on both networks. Packets it sent before the crash may still arrive: they had already
  left the machine. The routes of requests it had not answered are forgotten, as if the host process had died
  with its client connections; the clients time out and retry elsewhere.
- `cluster::restart(id)` creates a new replica from the **same** `memory_storage` (section 5.7). It gets a fresh
  random seed, as a real server does from `std::random_device`, so it does not repeat its election timeouts.
- `cluster::is_up(id)`, and `cluster::machine(id)` for tests. The cluster keeps only running replicas, so
  `leader()`, `caught_up()` and the invariant checks look at the nodes that are up.
- The chaos tests (steps 3.2, 4.5 and 5.5) now also crash and restart random nodes, at most a minority at the
  same time, so a majority stays up. Before the final checks, every crashed node is restarted.

**Why this way:** The core already persists through `storage` since step 2.1. Here we prove that the node
recovers correctly from what it persisted:
- the term and vote are respected,
- the log is intact,
- the commit index is re-learned,
- the state machine is rebuilt by replay, and so are the sessions.

**Check:** `[sim]`:
- Restarting a follower: it catches up.
- Restarting the leader: a new leader is elected, and the old one rejoins as follower.
- Restarting **all** nodes: committed data is still there, and the state machines are rebuilt.

`-L chaos` is green.

#### Step 6.2: Showing why persistence matters

**Goal:** A test that demonstrates Example 1 from section 5.7, so the reason for persistence is executable,
not just prose.

**Build:** A test that restarts a node with a **fresh, empty** `memory_storage` at exactly the right moment,
using a hand-scripted message sequence:
1. A votes for B in term 5.
2. A restarts empty.
3. C asks A for a vote in term 5.

The test asserts that the Election Safety checker **detects** two leaders in term 5.

The script needs exact control over every message, so it uses three `raft::node`s and the
`invariant_checker` directly, without the cluster. All three start in term 4, so the next election is in
term 5. A second section restarts A from its own disk instead: A remembers its vote, refuses C, and C stays a
candidate.

**Why this way:** It documents the reason in code, and it proves the invariant checker would catch the bug.
A checker that never fires might simply be broken.

**Check:** `[sim]` test passes: it expects the violation.

#### Step 6.3: File storage, part 1: hard state and RAII file handles

**Goal:** `term` and `voted_for` survive process restarts on disk, written atomically.

**Build:** `hammurabi_storage`:

```cpp
namespace hammurabi::storage {

// Owns one POSIX file descriptor. Move-only: exactly one owner closes it.
class file {
public:
    static file open(const std::filesystem::path& path, int flags, mode_t mode = 0644);  // throws std::system_error
    file(file&& other) noexcept;
    file& operator=(file&& other) noexcept;
    file(const file&) = delete;
    file& operator=(const file&) = delete;
    ~file();                                   // closes if still owned
    void write_all(std::span<const std::byte> data);
    void sync();                               // fsync, or fcntl(F_FULLFSYNC) on macOS
    void truncate(std::uint64_t size);
    [[nodiscard]] std::uint64_t size() const;
private:
    explicit file(int fd) : fd_{fd} {}
    int fd_ = -1;
};

class file_storage final : public raft::storage {
public:
    explicit file_storage(std::filesystem::path directory);  // creates the directory if needed
    // ... overrides
};

} // namespace hammurabi::storage
```

`save_hard_state` does the following:
1. Encode `[magic][version][term][has_vote][vote][crc32]`.
2. Write it to `hard_state.tmp`, then `sync()`.
3. `std::filesystem::rename` it to `hard_state`.
4. Open the directory and `sync()` it, so the rename itself is durable.

CRC32 is implemented in `hammurabi_wire` with a lookup table computed at compile time.

Additions while building it:
- `file::read_all()` reads the whole file with `pread` (for `load()`); `sync_directory(path)` opens a directory
  and syncs it.
- `file::sync()` falls back to `fsync` where a file system does not support `F_FULLFSYNC`.
- A **lock file.** `file_storage` takes an exclusive `flock` on `<dir>/lock` (`file::try_lock()`) and throws if
  another `file_storage` holds it. Two servers started with the same `--data-dir` would otherwise destroy each
  other's state, which is exactly the "new member pretending to be old" case of section 5.7.
- A corrupt `hard_state` (bad CRC, magic or version, or cut short) makes `load()` throw. The atomic rename
  makes a torn `hard_state` impossible, so this means a damaged disk. Starting over with term 0 and no vote
  could vote twice in one term.
- Until step 6.4, `file_storage` keeps the log in memory.
- The tests share `tests/support/temp_dir.h`: a directory from `mkdtemp`, removed when the test ends.

**Why this way:**
- **Atomic replace.** `rename` either fully happens or does not happen at all. After a crash we find either the
  old or the new `hard_state`, never a half-written one. Syncing the directory makes the rename durable.
- **std::fstream cannot `fsync`.** For durability we need the POSIX calls (`open`, `write`, `fsync`,
  `ftruncate`), so we wrap them in a small class.
- **RAII** ("resource acquisition is initialization"): the destructor closes the descriptor, so it is
  closed exactly once on every path, including exceptions. This is the one class in the project that needs
  the rule of five.
- **Errors throw `std::system_error`** with `errno`. The server stops (section 5.7).

**C++ notes:**
- `constexpr` functions (C++20 allows loops and local arrays in them) can build the CRC table at compile time:
  `constexpr auto crc_table = make_crc_table();`.
- Move-only types: deleting the copy operations and implementing the move operations models unique
  ownership, like `std::unique_ptr` does for memory.

**Check:** `[storage]` tests in a fresh temporary directory per test (`std::filesystem::temp_directory_path`
plus a unique name):
- Save and reload.
- A corrupt `hard_state` (a flipped byte) is detected via the CRC and throws.
- A leftover `hard_state.tmp` is ignored.
- `file` closes its descriptor (check via a moved-from object and a reopened path).

#### Step 6.4: File storage, part 2: the log file

**Goal:** Log entries are appended durably, truncated on conflict, and torn writes at the end are cut off at startup.

**Build:**
- The `log` file is a sequence of records `[u32 length][u32 crc32][payload = encoded log_entry]`.
- `file_storage` keeps the file offset of every record in memory, so `truncate(index)` is one `ftruncate` to
  the start of that record, plus a sync.
- `append` writes all records of the batch, then syncs **once**.
- `load()` reads records until the end. At the first incomplete record or bad CRC, it truncates the file
  there and logs a warning.

**Why it is safe to cut off a torn tail.** A record is only half-written if the process crashed during
`append`, which is before the `sync` returned. Before the sync returns, nobody was told about this entry:
no reply was sent and no vote was cast. Dropping it is the same as if the crash had happened one moment
earlier.

Details:
- The payload is `raft::encode(const log_entry&)`, the same layout an entry has inside `AppendEntries`, with
  `raft::decode_log_entry` as its counterpart. One format for entries, on the wire and on disk.
- The log is opened with `O_APPEND`, and the directory is synced after the file is created: a new file must
  not vanish in a crash together with the entries synced into it.
- A record is "broken" if its header is incomplete, its length runs past the end of the file, its CRC does
  not match (the length reached the disk, the data did not), or its payload does not decode.
- `file_storage::discarded_bytes()` reports how much `load()` cut off. The storage itself never prints; the
  host logs a warning (step 7.2).
- **Limit.** A damaged record in the middle of the log (bit rot) cannot be told apart from a torn tail, so
  everything after it is dropped too. A torn write can only ever be at the end. Production systems such as
  etcd refuse to start on damage in the middle. We trust the disk apart from torn writes; the README says so.

**Check:** `[storage]` tests:
- Append, reload, compare.
- Truncate in the middle, append again, reload.
- Append garbage bytes or half a record to the file: reload drops exactly the broken tail.
- A full node round trip: a `raft::node` on `file_storage` votes, appends, is destroyed, and is created
  again from the same directory with the same state.

---

### Phase 7: The real network

#### Step 7.1: UDP transport with coroutines

**Goal:** Two endpoints on localhost exchange Raft envelopes over real UDP.

**Build:** `hammurabi_net`, `udp_transport`:

```cpp
class udp_transport {
public:
    udp_transport(asio::any_io_executor executor, const asio::ip::udp::endpoint& bind_to);
    [[nodiscard]] asio::ip::udp::endpoint local_endpoint() const;  // after binding to port 0
    void send(const raft::envelope& env, const asio::ip::udp::endpoint& to);
    asio::awaitable<std::pair<raft::envelope, asio::ip::udp::endpoint>> receive();  // skips undecodable datagrams
private:
    asio::ip::udp::socket socket_;
};
```

`receive()` written out:

```cpp
asio::awaitable<std::pair<raft::envelope, asio::ip::udp::endpoint>> udp_transport::receive() {
    std::array<std::byte, 2048> buffer{};
    asio::ip::udp::endpoint sender;
    for (;;) {
        const std::size_t n = co_await socket_.async_receive_from(asio::buffer(buffer), sender, asio::use_awaitable);
        if (auto env = raft::decode_envelope(std::span{buffer}.first(n))) {
            co_return std::pair{std::move(*env), sender};
        }
        // malformed datagram: log at debug level and keep waiting
    }
}
```

`send` encodes into a `std::shared_ptr<std::vector<std::byte>>` and calls `async_send_to` with a completion
handler that captures the pointer, so the buffer lives until the send has finished. Send errors are logged
and ignored, because Raft treats them like lost packets.

**Why this way:**
- **Coroutines vs. callbacks.** With callbacks, the receive loop is a function that restarts itself from its
  own completion handler, as in the old `connector::receive`. Control flow is spread over several functions,
  and lifetimes are hard to follow. With a coroutine, the loop is a plain `for (;;)`. `co_await` suspends the
  function until data arrives, and the thread does other work meanwhile.
- **Binding to port 0** makes the OS choose a free port. Tests never collide on ports.

**C++ notes:**
- A function returning `asio::awaitable<T>` is a coroutine. Inside it, `co_await op(..., asio::use_awaitable)`
  starts an asynchronous operation and suspends until it completes; errors arrive as `std::system_error`
  exceptions.
- `co_return` returns the result.
- `asio::co_spawn(executor, coroutine(), asio::detached)` starts a coroutine.

Changes while building it:
- **The receive buffer is a member, 64 KiB** (the largest UDP payload), not a 2 KiB local. A datagram is then
  never cut short, so one that fails to decode really is malformed, and the buffer is allocated once instead
  of once per `receive()` call (a local in a coroutine lives in its heap-allocated frame). Hence: at most one
  `receive()` at a time.
- `receive()` uses `asio::as_tuple`, so errors arrive as values. Errors that concern one earlier packet
  (`connection_refused`, `connection_reset`, `message_size`) are logged and skipped; any other error, such as
  `operation_aborted` after `close()`, ends the loop with an exception.
- `close()` ends a waiting `receive()`. The host needs it to shut down (step 7.2).
- The logging helper of step 7.2 (`net/log.h`) arrives here already, because the transport logs.
  `net/address.h` formats endpoints as `"127.0.0.1:7001"`.
- `tests/integration/run.h`: `run(io, coroutine, timeout)` runs a coroutine to completion with
  `asio::use_future` and fails the test after the timeout.

**Check:** `[integration]` test: two transports on `127.0.0.1:0`. Send each message type and receive it
equal. Garbage sent with a plain socket is skipped. Run the `io_context` with `run_for(1s)` as a safety
timeout.

#### Step 7.2: The host and `hammurabi-server`

**Goal:** Real server processes form a cluster and elect a leader over UDP, with data on disk.

**Build:**
- `net::host` owns `file_storage`, `replica` and `udp_transport`, and runs two coroutines:

```cpp
asio::awaitable<void> host::tick_loop() {
    asio::steady_timer timer{executor_};
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        next += tick_duration;              // 10 ms; fixed rate, no drift
        timer.expires_at(next);
        co_await timer.async_wait(asio::use_awaitable);
        replica_.tick();
        flush();
    }
}

asio::awaitable<void> host::receive_loop() {
    for (;;) {
        auto [env, sender] = co_await transport_.receive();
        if (!is_configured_address(env.from, sender) || env.to != self_) continue;  // section 5.6
        replica_.receive(env);
        flush();
    }
}
```
- `flush()` takes the replica's output, sends all messages and hands responses to waiting clients
  (step 7.3).
- Members are declared in the order **storage, then replica**, because the replica holds a reference to the
  storage. C++ constructs members in declaration order and destroys them in reverse.
- `apps/server/main.cpp`:
  - CLI11 options: `--id 2 --data-dir data/2 --node 1=127.0.0.1:7001:8001 --node 2=… --node 3=…`, where each
    node is `id=host:raft_port:client_port`.
  - `--node` is parsed into `std::expected<node_address, std::string>` using `std::from_chars`.
  - `asio::signal_set` for SIGINT/SIGTERM stops the `io_context`.
  - A top-level `try`/`catch` prints the error and exits with code 1.
- A small logging helper `log::info(fmt, args...)` uses `std::println(stderr, ...)` with a timestamp and the
  node id. The host logs role changes by comparing the role before and after each event; the core itself
  never logs.

**Why this way:**
- The host contains no Raft logic, only plumbing, so it can stay short (about 150 lines).
- A fixed-rate timer (`next += tick`) does not drift when a tick runs late.

**C++ notes:** `std::format_string<Args...>` as the parameter type of the logging helper keeps compile-time
checking of format strings when we wrap `std::println`.

Changes while building it:
- **The host takes a bound `udp_transport`** (`host(executor, host_config, udp_transport)`), with
  `host_config{self, data_dir, nodes, tick_duration}`. Tests bind every socket to port 0 first and only then
  build the address table from the ports the OS chose. The TCP acceptor joins in step 7.3.
- `net/address.h`: `node_address{id, host, raft_port, client_port}` and
  `parse_node_address("2=127.0.0.1:7002:8002")`. Hosts must be numeric IP addresses (no DNS lookup at
  startup); the ports are split off from the right, so IPv6 addresses work too. `parse_endpoint("HOST:PORT")`
  is there for step 7.4.
- **The loops are not `detached`.** `co_spawn` gets a completion handler that rethrows the loop's exception.
  It leaves `io_context::run()`, `main` logs it and exits with 1. With `detached`, a failed disk write would
  vanish and the node would keep running with unknown state on disk (section 5.7).
- **`stop()`** cancels the timer (now a member) and closes the socket; both loops end. It does not touch the
  storage, so stopping looks like a crash to the rest of the cluster, which is fine.
- **After a long stall, missed ticks are skipped.** `next += tick` alone would fire all missed ticks at once
  after a laptop wakes up. `next = max(next, now - tick)` keeps the fixed rate without that burst.
- The random seed for election timeouts comes from `std::random_device`, in the host. The core only ever
  sees the seed (section 5.11).
- The host logs the term and log length at startup, a warning when `load()` cut off a torn record, and every
  change of role or term.
- `main` validates with CLI11: a malformed `--node`, a duplicate id or an `--id` that is not among the nodes
  is a usage error (CLI11's exit code 105). Other options: `--tick-ms` (1–1000) and `--verbose`.
- `tests/integration/test_cluster.h`: N hosts in one `io_context`, with `run_until(condition, timeout)`,
  `leader()`, `require_leader()` and `stop(id)`.

**Check:**
- `[integration]` test: three hosts in **one** `io_context`, each with its own temp data directory and port
  0. Bind all sockets first, then build the address table. A leader exists within 2 s.
- `[integration]` test: stop the leader; another node becomes leader in a higher term.
- `[integration]` test: `--node` parsing and its error messages.
- Manually: start three servers in three terminals and watch one become leader. Stop it with Ctrl-C and
  watch a new one take over.

#### Step 7.3: The client protocol over TCP

**Goal:** Clients can send requests over TCP; the server answers when the replica has an answer.

**Build:**
- Frame helpers: `co_await read_frame(socket)` reads a `u32` length, rejects more than 64 KiB, then reads
  the payload. `co_await write_frame(socket, bytes)` does the reverse.
- `host::accept_loop()` accepts connections and `co_spawn`s `serve_client(std::move(socket))`:

```cpp
asio::awaitable<void> host::serve_client(asio::ip::tcp::socket socket) {
    try {
        for (;;) {
            auto frame = co_await read_frame(socket);
            auto request = kv::decode_request(frame);
            kv::response response = request ? co_await submit(*request)
                                            : kv::response{kv::rejection::malformed};
            co_await write_frame(socket, kv::encode(response));
        }
    } catch (const std::system_error&) {
        // client disconnected or sent garbage: just end this coroutine
    }
}
```
- `submit` is the interesting part. It must **wait** until `flush()` finds the response, possibly many ticks
  later. We build our own awaitable operation with `asio::async_initiate`:

```cpp
template<typename CompletionToken>
auto host::async_submit(const kv::request& request, CompletionToken&& token) {
    return asio::async_initiate<CompletionToken, void(kv::response)>(
        [this, &request](auto handler) {
            const request_id id = next_request_id_++;
            waiting_.emplace(id, std::move(handler));  // std::map<request_id, asio::any_completion_handler<void(kv::response)>>
            replica_.submit(id, request);
            flush();
        },
        token);
}
// submit(request) == async_submit(request, asio::use_awaitable)
```
- In `flush()`, for every `(id, response)`, remove the handler from `waiting_` and **post** it:
  `asio::post(executor_, [h = std::move(handler), r = std::move(response)]() mutable { std::move(h)(std::move(r)); })`.

**Why this way:**
- `async_initiate` is Asio's standard way to write your own asynchronous operation. It works with coroutines,
  callbacks or futures; the caller chooses through the completion token.
- **Why post instead of calling the handler directly?** Calling it would resume the client's coroutine in
  the middle of `flush()`. That coroutine might call `submit` again, which calls `flush()` again, while
  we are still iterating over the first output. Posting runs the handler **after** `flush()` has finished.
  This is the "re-check after resume" pitfall from section 5.4, solved at the source.
- A request whose client has disconnected is still answered internally. The resumed coroutine fails to write
  and ends. Nothing leaks except during a long network split without a new leader, which is bounded by the
  number of requests made in that time.

Changes while building it:
- **`frame_stream` instead of free functions.** A small class owns the socket and offers `read()` and
  `write(payload)` as member coroutines. Free coroutines taking `tcp::socket&` would hold a reference across
  suspension points, which is easy to get wrong (and clang-tidy's `avoid-reference-coroutine-parameters`
  flags it). The client of step 7.4 uses the same class.
- **Socket errors are values, not exceptions.** `read()` returns
  `std::expected<std::vector<std::byte>, frame_error>` with `frame_error::closed` (hung up, broken, cancelled)
  or `frame_error::too_large`; `write()` returns `bool`. The sketch above catches `std::system_error` around
  the whole loop, but `submit` can throw a `std::system_error` too: a failed disk write. That catch would
  swallow it, and the node would keep running with unknown state on disk. Now `serve_client` has no `catch`
  at all and is spawned like the other loops: a disk error stops the server (section 5.7).
- **`too_large`: answer, then hang up.** The rest of the frame is still in the stream and will not be read,
  so the connection cannot continue. A malformed request inside a valid frame is answered with `malformed`,
  and the connection stays usable.
- **`async_submit` calls `replica_.submit` before it stores the handler**, so a disk error leaves no handler
  waiting. It is a member template defined in `host.cpp` before its first use (its return type is deduced).
- **`stop()` closes client connections too.** The host keeps them in
  `std::map<std::uint64_t, std::shared_ptr<frame_stream>>`. A stopped host answers nothing, like a crashed
  one; the client sees the connection close at once instead of waiting for its timeout.
- `accept_loop` ends on `operation_aborted` (after `stop()`); other accept errors, such as "too many open
  files", are logged and retried after 100 ms instead of stopping the node.
- The host takes a bound, listening `tcp::acceptor` like the UDP transport. `main` builds it from the node's
  client endpoint; a port that is taken ends the server with exit code 1.

**Check:** `[integration]` test with three hosts:
- Send a raw `put` frame to the leader → `ok`.
- To a follower → `not_leader` with the leader's address.
- A frame announcing 1 GB is rejected without allocating.

Added while building it: a malformed request gets `malformed` and the connection stays usable;
`frame_stream` keeps frame boundaries from 0 bytes up to `max_frame_bytes`; a header over the limit gives
`too_large` without waiting for the payload; a peer that hangs up mid-frame gives `closed`.

**Correction, found by the first CI run on Linux (pull request #1, after step 9.3):** the test of a peer that hangs
up mid-frame reads twice, and on Linux the second read never completed; the test failed after its 2-second timeout,
while macOS passed it. Asio uses epoll edge-triggered: after a read of 0 bytes (end-of-file) it waits for the next
readiness event before it tries again, and once the peer has hung up, none comes. With kqueue on macOS, Asio tries
the read at once and gets end-of-file again. `frame_stream` now remembers its first error, and every later `read()`
returns `closed` without touching the socket; after `too_large` the stream is out of step anyway. `serve_client` and
the client never read after an error, so only the test hung.

#### Step 7.4: `hammurabi-cli`

**Goal:** A command-line client that finds the leader, retries safely and reports clear results.

**Build:**
- `net::client` (reused by integration tests):

```cpp
class client {
public:
    client(asio::any_io_executor executor, std::vector<std::string> servers, std::chrono::milliseconds overall_timeout);
    asio::awaitable<std::optional<kv::result>> execute(kv::operation op);  // nullopt = outcome unknown
};
```
  `execute` works like this:
  1. Register first, except for `get`.
  2. Then try servers: the leader hint first, otherwise round-robin. Each connect, write and read has a
     per-attempt timeout via `asio::cancel_after(500ms)`.
  3. Retry with the **same** sequence number until the overall deadline.
- `apps/cli/main.cpp`: CLI11 subcommands `get KEY`, `put KEY VALUE`, `delete KEY`,
  `cas KEY [--expect VALUE | --expect-absent] NEW`. The global `--servers 127.0.0.1:8001,127.0.0.1:8002`
  defaults to the local script cluster.
- Exit codes:

| Code | Meaning |
|---|---|
| 0 | success |
| 1 | executed, but negative: `not_found`, `cas_failed` |
| 2 | unavailable or **outcome unknown** |
| CLI11's own codes | usage errors |

**Why this way:**
- "Outcome unknown" is reported honestly instead of guessing. Exit code 2 lets scripts handle it.
- `asio::cancel_after` attaches a timeout to a single operation. Without it, a coroutine would need a second
  timer racing the operation.

Changes while building it:
- **`execute` returns `std::expected<kv::result, client_error>`**, not `std::optional`. The caller must tell
  "surely not executed" from "maybe executed": `client_error` is `unavailable`, `outcome_unknown`,
  `too_large` or `protocol_error`. A write is `outcome_unknown` only if a whole request went out on some
  attempt; until then nobody can have executed it. A `get` is never `outcome_unknown`, since it changes
  nothing. `session_expired` also becomes `outcome_unknown`: the cluster forgot the session, so whether an
  earlier attempt with a lost answer ran can no longer be known.
- **One timeout per attempt, covering connect, write and read.** `frame_stream` hides its completion tokens,
  so the attempt runs as its own coroutine:
  `co_await co_spawn(executor, try_server(...), cancel_after(timeout, as_tuple(use_awaitable)))`. When the
  timer fires, the cancellation reaches whatever the attempt waits for at that moment. If it fires between two
  operations, the next `co_await` throws `operation_aborted` (Asio's `throw_if_cancelled` default);
  `try_server` catches exactly that error.
- The constructor takes parsed endpoints and `client_options{timeout = 5 s, attempt_timeout = 500 ms,
  retry_pause = 50 ms}`. A `not_leader` with an address is followed at once; without one, or after a failed
  attempt, the client pauses briefly and goes on round-robin. The server that answered last is tried first
  next time.
- A one-shot CLI registers once per write; the session it leaves behind is evicted eventually (section 5.8).
- `payload_bytes(op)` moved into `replica.h`, so the CLI checks sizes with the server's rule. Too large is a
  usage error (CLI11 code 105), like a malformed `--servers`. `cas` without `--expect`/`--expect-absent`
  is one too.
- The CLI prints the value for `get` and `ok` for writes; `not found` and `cas failed: …` go to stderr with
  exit code 1. Options `--timeout-ms` and `--verbose` (logs every attempt).

**Check:** `[integration]` test runs `client::execute` against three in-process hosts: put/get/delete/cas,
including stopping the leader host in the middle (the client must succeed via the new leader). Manually: three
servers plus `hammurabi-cli put a 1 && hammurabi-cli get a`.

Added while building it: no reachable server gives `unavailable` for writes and gets; against a fake server
that answers the registration and then swallows everything, a write gives `outcome_unknown` and a get
`unavailable`.

#### Step 7.5: Cluster script and smoke test

**Goal:** Start a local cluster of any size with one command; CI runs an end-to-end smoke test with real processes.

**Build:**
- `scripts/cluster.sh`. It must be compatible with **bash 3.2**, because macOS still ships it; that means no
  associative arrays.

```
scripts/cluster.sh start N     # N nodes; raft ports 7001…, client ports 8001…; data in run/data/<id>; logs in run/<id>.log
scripts/cluster.sh stop        # stop all (PIDs from run/<id>.pid)
scripts/cluster.sh status      # running nodes and their ports
scripts/cluster.sh kill ID     # stop one node (simulate a crash)
scripts/cluster.sh restart ID  # start it again with the same data directory
scripts/cluster.sh servers     # prints the --servers value for the CLI
scripts/cluster.sh wipe        # stop and delete run/ (only for the whole cluster!)
```
- `scripts/smoke_test.sh`:
  1. Start 3 nodes and write values.
  2. Kill the leader, write and read again.
  3. Restart the old leader and check that it serves the data.
  4. Stop the cluster.
- Add a CI job that runs the smoke test after the build.

**Why this way:** The integration tests run in one process. The smoke test is the only place where real
processes, real signals and the real CLI meet. Only `wipe` deletes data directories, and only for the
whole cluster at once. Deleting the data of a single node would make it a "new member" (section 5.7).

Changes while building it:
- **`kill` sends SIGKILL**, a real crash; `stop` sends SIGTERM and waits up to 5 s before it kills.
- `run/size` remembers N. `start` refuses while nodes run, and refuses a different N for an existing
  `run/`: that would be a membership change (out of scope).
- A node counts as running if its pid is alive **and** its command line contains `hammurabi-server`, so a
  reused pid is never killed by mistake. (`ps -o args=`, not `comm=`: Linux cuts `comm` off after 15
  characters.) Nodes start under `nohup`, so closing the terminal does not stop them.
- Environment variables: `HAMMURABI_SERVER`, `HAMMURABI_CLI`, `HAMMURABI_RUN_DIR`, `HAMMURABI_RAFT_BASE`,
  `HAMMURABI_CLIENT_BASE`. The smoke test uses a temporary run directory and ports 17001…/18001…, so it does
  not disturb a cluster started by hand.
- The smoke test finds the leader in the logs (the node whose last role change made it leader, in the highest
  term). Beyond the plan, it checks `cas`, exit code 1 for a missing key, and two more things: after the old
  leader restarts, another node is killed, so every majority needs the restarted node; finally the whole
  cluster is stopped and started again, and all values must still be there.
- CI: a step at the end of every build job (the sanitizer job included), not a separate job, because the
  binaries are already built there.

**Check:** `scripts/cluster.sh start 5`, then a few CLI commands, `kill` the leader, more commands,
`restart`, `stop`. `scripts/smoke_test.sh` passes locally and in CI.

---

### Phase 8: Fast linearizable reads (ReadIndex)

#### Step 8.1: ReadIndex in the Raft core

**Goal:** The leader can confirm a read without writing a log entry (section 5.9).

**Build:**
- New API: `[[nodiscard]] std::expected<void, not_leader> node::request_read(read_id id)`.
  `output` gains `std::vector<read_id> reads_ready` and `std::vector<read_id> reads_failed`.
- `append_entries` gains `std::uint64_t round`; `append_entries_reply` echoes it.
- Leader logic:
  1. A read waits until the leader has committed an entry in its current term. The no-op from step 4.3
     makes this quick. Before that, the leader's commit index may be behind its predecessor's.
  2. Then the read records `read_index = commit_index_` and `round = ++current_round_`, and the leader sends
     a heartbeat round right away.
  3. For each peer, the leader remembers the highest round it echoed with `reply.term == current term`.
     Success or failure does not matter: the reply proves the peer accepted us as leader of this term.
  4. A read is **confirmed** when 1 (the leader itself) plus the number of peers with an acknowledged
     round ≥ its round reaches a majority.
  5. A confirmed read is **ready** once `handed_out_ >= read_index`. `take_output()` lists `reads_ready`
     **after** `committed`, so the replica applies the entries first. This ordering is a documented part
     of the contract.
  6. Stepping down moves all waiting reads to `reads_failed`.

**Example.** Five nodes, leader A in term 4, commit index 20.
- A read arrives. `read_index = 20`, `round = 7`, heartbeats are sent.
- Replies from B (round 7) and C (round 7) arrive: A + B + C = 3 of 5 is a majority, so the read is confirmed.
- A's state machine has applied up to 20, so the read is ready.

Had A been cut off with only B, the read would never be confirmed, which is exactly what we want.

**Why the "round" number?** A reply only proves leadership at the time the peer **sent it**. A reply to a
heartbeat sent *before* the read arrived proves nothing about the moment after the read arrived. The round
number links each reply to a specific heartbeat. Only rounds ≥ the read's round count.

Changes while building it:
- `read_id` is a `std::uint64_t` chosen by the caller, like `request_id` in the replica.
- The raft `wire_version` goes from 1 to 2, because `append_entries` and its reply grew a field. Followers
  echo the round in **every** reply, the stale-term rejection included.
- Reads that arrive before the first commit of the term wait in `reads_before_commit`. When
  `maybe_advance_commit` commits the first entry of the term, they all start together with one round.
  After that, each read gets its own round and its own broadcast. Several reads in one event could share a
  round; that optimization is left out to keep the code short.
- Waiting reads live in a `std::deque` in `leader_state`. Rounds and read indexes only grow along it, so
  `take_output()` hands reads out from the front and stops at the first one that is not ready.
- `become_follower` calls `fail_reads()`. In this implementation a leader stops leading only through a
  higher term, which always ends in `become_follower`.
- **Limit:** a leader cut off from the majority does not notice by itself (no "check quorum"). Its reads stay
  unconfirmed until it hears the higher term; until then the client times out and asks another server.
  Correct, but slow for that client.

**Check:** `[read_index]` tests:
- A one-node cluster: the read is ready immediately.
- Three nodes: not ready before a majority echoes the round; ready after.
- Not ready before the no-op is committed.
- In the simulation: an isolated old leader never makes a read ready.
- A leader that steps down fails its waiting reads.

Added while building it: a follower refuses with a leader hint; an echo of an older round confirms nothing;
a rejection reply counts; a later round confirms earlier reads in order. The isolated-leader test runs five
`raft::node`s with a message filter in the unit tests rather than in the simulation, since only the node's
own output shows whether a read became ready.

#### Step 8.2: Use ReadIndex in the replica

**Goal:** `get` no longer writes to the log, and the system stays linearizable.

**Build:**
- In `replica::submit`, `get` calls `node.request_read(id)` and keeps `id → key` in a map.
- On `reads_ready`, the replica answers with `machine_.read(get)`. On `reads_failed`, it answers `not_leader`.
- The CLI no longer registers for `get`.

Changes while building it:
- **Only a get without a session uses ReadIndex.** A get inside a session (client id ≠ 0) still goes through
  the log. Otherwise its sequence number would never be used up, and the session's next request would look
  like a gap (malformed). Our clients send gets without a session anyway.
- The replica picks its own `read_id`s (a counter) and keeps `read_id → (request id, get)`. It answers
  `reads_ready` after applying `committed`, as the node's contract requires, and answers `reads_failed` with
  `not_leader` and the hint, like a pending write after a step-down.
- The CLI already sent gets without registering (step 7.4); nothing changed there.
- **The experiment, repeated.** The "naive read" (a leader answers from its state machine at once) fails
  the linearizability chaos test for 2 of 40 seeds. Seed 1: `cas "c3.10"→"c3.11"` returns `ok` at tick 976;
  a get that starts at tick 992 returns `"c3.10"`. That old leader was cut off and did not know it yet.
  With ReadIndex, all 40 seeds pass.

**Check:**
- `[replica]` test: 100 gets do not change the log length.
- `-L chaos`: linearizability holds with ReadIndex reads.
- Repeat the "naive read" experiment from step 5.5. It must fail, while the ReadIndex version passes.

Added while building it: a get inside a session goes through the log and uses up its number; a get at a
follower answers `not_leader`; a get at a leader that is cut off gets no answer while the leader is cut off,
then `not_leader` once it hears the new term; a single-node cluster answers a get at once.

---

### Phase 9: Finish

#### Step 9.1: Fuzzing the decoders

**Goal:** No input from the network can crash the server.

**Build:**
- `fuzz/decode_fuzzer.cpp` defines `LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)`. It passes
  the bytes to `raft::decode_envelope`, `kv::decode_request`, `kv::decode_response` and `kv::decode_operation`.
  When decoding succeeds, it encodes the result again and checks that the bytes are equal.
- The CMake option `HAMMURABI_FUZZ` (Clang only) builds it with `-fsanitize=fuzzer,address,undefined`.
- A CI job (Linux, Clang 19) runs it for 60 seconds, starting from a small corpus of valid messages
  produced by a unit test.

**Why this way:** The decoders are the only code that touches untrusted input. A fuzzer combined with ASan
finds out-of-bounds reads and giant allocations within seconds; the old `connector` would not have survived
it. Apple Clang does not ship libFuzzer, so this runs on Linux only.

Changes while building it:
- The decoders are `raft::decode_envelope`, `raft::decode_log_entry` (log file records), `kv::decode_request`,
  `kv::decode_response` and `kv::decode_command` (log entries). There is no `kv::decode_operation`.
- **Coverage in the libraries too.** With `HAMMURABI_FUZZ`, every target gets `-fsanitize=fuzzer-no-link`
  besides `address,undefined` (now the default for fuzz builds). Without it, libFuzzer would only see the
  branches of the fuzzer's own small file, not those inside the decoders, and could not steer.
- **The seed corpus comes from a tool, `fuzz/make_corpus DIR`, not from a unit test.** It writes one valid
  encoding of each message kind (23 files). A test that writes files when an environment variable is set
  would be a test with side effects.
- CMake refuses `HAMMURABI_FUZZ` with anything but LLVM Clang. Locally, Homebrew's LLVM works:
  `cmake -S . -B build/fuzz -G Ninja -DCMAKE_CXX_COMPILER=$(brew --prefix llvm)/bin/clang++
  -DCMAKE_CXX_STANDARD=23 -DCMAKE_PREFIX_PATH=$PWD/build/Debug/generators -DBUILD_TESTING=OFF
  -DHAMMURABI_FUZZ=ON` (the conan toolchain normally sets the standard; the generators directory provides
  the header-only dependencies).
- The CI job uploads the crashing input as an artifact when it fails.
- **Results.** 60 seconds locally: 2.7 million inputs (45,000 per second), 371 new coverage units, no crash.
  A planted bug (a boolean byte other than 1 decodes as `false`) is caught after about one second, with the
  4-byte input `01 01 02 02`: an optional flag of 2 decodes as "absent" and encodes back as 0, so the round
  trip fails.

**Check:** `cmake --preset conan-debug -DHAMMURABI_FUZZ=ON`, build, then
`./build/Debug/fuzz/decode_fuzzer -max_total_time=60`. No crash. The CI job is green.

#### Step 9.2: Documentation

**Goal:** A reviewer understands the project in five minutes and can run it in ten.

**Build:**
- `README.md`:
  - What it is.
  - The feature list and the scope table.
  - Quick start: build, `scripts/cluster.sh start 3`, CLI examples.
  - How to run the tests.
  - The testing strategy (simulation, invariants, linearizability, fuzzing).
  - Known limitations: no snapshots, no membership changes, do not delete a single node's data.
  - A link to `legacy-2019`.
- `docs/ARCHITECTURE.md` (2–3 pages):
  - The layer diagram from section 5.3.
  - The life of a write and of a read.
  - Sans-I/O and why.
  - Persistence and file format.
  - Sessions.
  - ReadIndex.
  - Key decisions with one-line reasons (taken from section 5 of this plan).

Changes while building it:
- The README opens with a short console session and the claim it proves (linearizable under crashes and lost
  messages), then features, scope, quick start, CLI and server reference with exit codes, tests, build
  options, a small diagram, limitations and history. Limitations name bit rot explicitly: a damaged record in
  the middle of the log is cut off like a torn tail, which can lose entries the node had confirmed.
- `docs/ARCHITECTURE.md` follows the outline above and adds the coroutines of the host, the test suites, and a
  table of the persisted files with their formats.
- Section 5.1 of this plan now names `reads_ready` and `reads_failed` instead of `reads`.

**Check:** A colleague, or a fresh clone, follows the README without help. `scripts/check.sh` still passes.

#### Step 9.3: Final review

**Goal:** Every rule of Figure 2 is implemented, tested and findable.

**Build:**
- Walk through Appendix A and fill in the test names.
- Add `HAMMURABI_SEEDS=<n>` to the chaos test, next to `HAMMURABI_SEED`. It runs seeds 1…n.
- Run the full CI matrix, a sanitizer build and a long chaos run (`HAMMURABI_SEEDS=1000`).
- Fix any remaining clang-tidy suppressions or justify them in a comment.

Changes while building it:
- Appendix A has a fourth column with the tests of each rule, and a note on the Figure 3 properties.
- `HAMMURABI_SEED` and `HAMMURABI_SEEDS` share one parser (`number_from_environment`), which rejects anything that
  is not a whole number.
- **Sanitizer build** (ASan and UBSan, own build directory): all 237 tests and the smoke test pass.
- **Full clang-tidy build**, warnings as errors, as in CI: one finding. `replica::waiting_read` left its `id`
  uninitialized: `kv::get` has a non-trivial default constructor, so the struct gets one too, and that one did
  not initialize the integer (`cppcoreguidelines-pro-type-member-init`). It is `= 0` now. The per-file runs while
  building step 8.2 had not shown it.
- Every `NOLINT` names its reason; one in `file_storage_tests.cpp` did not and got one.
- **The long run:** `HAMMURABI_SEEDS=1000` for all three chaos tests, 3000 runs: all pass, in 7.5 minutes in a
  Debug build (101 s, 138 s and 215 s). The comment that put a seed of the proposals test at 0.85 s was stale: it
  is 0.15 s in a Debug build and 0.4 s with sanitizers.
- **Correction, found while writing the handbook (after step 9.3):** that comment was not stale. The proposals
  test had become faster because it no longer replicated any command. Since step 8.2, a get without a session is
  answered by ReadIndex without a log entry, and those were exactly the requests the test submitted;
  `CHECK(submitted > 0)` only checked that it had submitted something. The test now submits puts in a session that
  was never registered: every state machine answers `session_expired`, and only the entry counts. About one per
  leader every 50 ticks leaves 50 to 120 commands in the final log and keeps a seed at 0.3 s in a Debug build
  (0.9 s with sanitizers). At the end the test checks that the leader's log holds commands; with the old gets that
  check fails (`0 > 0`). The long run again, 1000 seeds for all three chaos tests: all pass, in 10.5 minutes in a
  Debug build.
- **Not done here:** GCC 14, Clang 19 on Linux and the fuzz job run only in GitHub Actions, which needs a push.
  Locally covered: Apple Clang (Debug), ASan + UBSan, clang-tidy, and the fuzzer of step 9.1 with Homebrew LLVM.
  The first such run, for pull request #1, found a test of step 7.3 that hung on Linux; see the correction there.

**Check:** All CI jobs green. The 1000-seed chaos run passes.

---

### Phase 10: Snapshots (log compaction)

Section 5.13 explains the design. Each step keeps the handbook building and its line references right; the
handbook's chapter on snapshots comes with step 10.5.

#### Step 10.1: A snapshot of the state machine

**Goal:** `kv::state_machine` can write its whole state, data and sessions, into bytes and be rebuilt from them.
Equal states give equal bytes.

**Build:**
- `[[nodiscard]] std::vector<std::byte> state_machine::snapshot() const` and
  `[[nodiscard]] static std::expected<state_machine, wire::decode_error> state_machine::restore(
  std::span<const std::byte> bytes, std::size_t max_sessions = default_max_sessions)`.
- Format: `[u8 version 1][u32 key count]` then per key `[string key][string value]`, then
  `[u32 session count]` and per session `[u64 client id][u64 last sequence][u64 last used][u8 status]
  [optional string value]`. Keys and client ids in ascending order: the order of `std::map`.
- The decoder checks each count against the bytes that are left before it reserves memory (like
  `read_entries`, step 1.3). It rejects keys or client ids out of order or twice, unknown status codes, and more
  sessions than `max_sessions`.
- The fuzzer gets the round trip `restore` → `snapshot`; `make_corpus` adds one snapshot.

**Why this way:**
- The sessions belong to the state (section 5.13).
- Canonical bytes: two nodes with equal state machines write equal snapshots. Step 10.3 relies on it. It also
  makes the fuzzer's round trip exact: a decoder that accepted unsorted keys would accept two spellings of one
  state.
- `max_sessions` is configuration, not state, so it is not in the bytes.

**Changes while building it:**
- `restore` also rejects client id 0: it means "no session" (section 5.8), so no session can have it.
- A session's last result is encoded like a result in the client protocol. `write_result` and `read_result`
  now live next to `write(operation)` in `state_machine.cpp`, and `protocol.cpp` uses them too.
- `make_corpus` adds two snapshots: an empty one, and one with a key, a session and a stored result with a value.

**Check:** `[kv]` tests:
- An empty state machine and one with data and sessions survive the round trip (`operator==`).
- A restored state machine still answers a retry with the stored result and evicts the same session as the
  original would.
- Truncated input, trailing bytes, unsorted keys and a bad status are rejected.
- Equal state machines give equal bytes.

#### Step 10.2: Log compaction in the Raft core

**Goal:** A node can replace the beginning of its log with a snapshot, and after a restart it starts from that
snapshot.

**Build:**
- `struct snapshot { log_index last_index = 0; term_t last_term = 0; std::vector<std::byte> data{}; }`.
  `last_index` 0 means "no snapshot yet".
- `persistent_state` gains `snapshot snap`; its `log` now holds only the entries after `snap.last_index`.
- `storage` gains `virtual void save_snapshot(const snapshot& s) = 0`: store `s` durably, then remove the
  entries up to `s.last_index`; later entries stay. `truncate` keeps taking absolute indexes. `memory_storage`
  implements both.
- In `node`: a member `snapshot_`. Index `i` lives at `log_[i - snapshot_.last_index - 1]`,
  `last_log_index()` is `snapshot_.last_index + log_.size()`, and `term_at(snapshot_.last_index)` answers
  `snapshot_.last_term`. An index below that is a bug (assert). Every place that indexes `log_` changes:
  `term_at`, `truncate_log_from`, `send_append_entries` and `take_output`.
- `void node::compact(log_index up_to, std::vector<std::byte> state)`: requires
  `snapshot_.last_index < up_to <= handed_out_`. It saves the snapshot through the storage and drops the
  entries.
- `handle(append_entries)` with `prev_log_index` below the snapshot: the entries up to `snapshot_.last_index`
  are committed, so they equal the leader's. Skip them; the reply's `match_index` is at least
  `snapshot_.last_index`.
- `output` gains `std::optional<snapshot> restore`: the snapshot the state machine must start over from. It
  comes **before** `committed`, like `reads_ready` after it: rebuild from the snapshot, then apply the entries.
  This order is part of the contract.
- The constructor loads the snapshot, sets `commit_index_` and `handed_out_` to its index, and puts it into
  `restore` if there is one.
- Public: `snapshot_index()` and `last_log_index()`.
- A leader cannot send entries a follower needs if they are compacted. Until step 10.3 it sends nothing then;
  only tests compact in this step.

**Changes while building it:**
- `struct snapshot` lives in `raft/types.h`, next to `log_entry`, not in `node.h`: `raft/format.h` gives it a
  formatter for logs and test output, and that header knows only the types and the messages.
- In `handle(append_entries)` the snapshot needs three small changes: a `prev_log_index` inside the snapshot
  passes the consistency check, the loop that skips known entries also skips every index up to the snapshot,
  and `last_verified` is at least the snapshot's index.
- `file_storage::save_snapshot` throws `std::logic_error` until step 10.5. Nothing compacts a node on
  `file_storage` before then.
- The new tests got their own file, `tests/unit/raft_snapshot_tests.cpp`. The helpers it shares with
  `raft_node_tests.cpp` (building nodes, electing, delivering) moved to `tests/unit/raft_test_helpers.h`.

**Check:** `[snapshot]` tests on the node:
- `compact` drops the prefix, keeps the suffix and persists both (`memory_storage::load` shows them).
- `term_at` at the boundary; a proposal after compaction gets the next index.
- A follower accepts `append_entries` whose `prev_log_index` lies inside its snapshot.
- A node restarted from storage hands out the snapshot first, then only the entries after it.
- A leader with a compacted log still counts matches and commits correctly.

#### Step 10.3: InstallSnapshot in chunks

**Goal:** A follower that lacks entries the leader has compacted catches up through the snapshot, over the same
lossy datagrams.

**Build:**
- Messages:
  ```cpp
  struct install_snapshot {
      term_t term = 0;
      log_index last_index = 0;      // the snapshot's
      term_t last_term = 0;
      std::uint64_t offset = 0;      // where data starts within the snapshot
      std::vector<std::byte> data{}; // at most max_append_bytes
      bool done = false;             // the last chunk
      std::uint32_t crc = 0;         // CRC-32 of the whole snapshot
      std::uint64_t round = 0;       // ReadIndex, like append_entries
  };
  struct install_snapshot_reply {
      term_t term = 0;
      log_index last_index = 0;  // which snapshot this answers
      std::uint64_t offset = 0;  // bytes received so far
      bool done = false;         // installed
      std::uint64_t round = 0;
  };
  ```
  `wire_version` 3. Codec, formatters, the fuzzer's corpus.
- Leader: `send_append_entries(peer)` sends a chunk instead of entries when `next_index[peer]` is at most
  `snapshot_.last_index`. `leader_state` gains `snapshot_offset` per peer. Heartbeats and read rounds resend
  the current chunk.
- Leader, on a reply:
  - for another snapshot than the current one: only its round counts;
  - `done`: like a successful AppendEntries up to `last_index`, then send the entries after it;
  - otherwise remember its offset; progress sends the next chunk at once, no progress waits for the heartbeat.
- Follower, on a chunk: `become_follower(from)`, as for AppendEntries. Then:
  - If it has the snapshot's last entry already (inside its own snapshot, or the same index and term in its
    log), answer `done` at once, without the data.
  - Otherwise collect: a chunk at exactly the offset it has is appended; any other offset is answered with the
    offset it has. A chunk of another snapshot at offset 0 starts over.
  - After the last chunk: check the CRC (a mismatch starts over at 0), then install as in section 5.13. Set
    `commit_index_` and `handed_out_` to at least the snapshot's index, put it into `restore`, answer `done`.
- The chunks received so far are volatile, and they survive a change of term (section 5.13).

**Changes while building it:**
- Installing removes the entries after the snapshot's index *before* it saves the snapshot, not after as first
  planned in section 5.13 (updated there). A crash in between would otherwise leave the snapshot followed by
  entries of another history, which breaks Log Matching. A follower that has the snapshot's last entry installs
  nothing at all.
- The node computes the CRC of its snapshot once, whenever the snapshot changes (load, `compact`, install), and
  keeps it in `snapshot_crc_`; every chunk carries it.
- `compact` also affects transfers: on a leader it clears `snapshot_offset`, so transfers in progress start over
  with the new snapshot; on a follower it drops collected chunks the new snapshot covers.
- `reject_stale(install_snapshot)` answers with the current term, like `reject_stale(append_entries)`; a reply
  from an old term is dropped.
- The codec tests check that a full chunk fits into one datagram: 59 + 1300 = 1359 bytes.
- The lossy-link test runs a three-node cluster in which the link to the lagging node drops, duplicates and
  delays messages, over 20 seeds. The lagging node's election timeout is huge, so the test is about the
  transfer. The simulation tests with snapshots follow in step 10.4.

**Check:** `[snapshot]` tests:
- A lagging follower receives the snapshot in chunks of at most `max_append_bytes`, then the entries after it.
- Duplicated, reordered and lost chunks and replies still end in one correct install; the heartbeat resends.
- A new snapshot in the middle of a transfer starts over at offset 0.
- A follower that has the snapshot's last entry answers `done` without data.
- A wrong CRC starts over.
- A matching suffix after the snapshot is kept, a conflicting one dropped.
- Codec round trips for both messages.

#### Step 10.4: Snapshots in the replica and the simulation

**Goal:** Replicas take snapshots by themselves, and the chaos tests pass with frequent snapshots and transfers.

**Build:**
- The replica gets `snapshot_every`: the number of applied entries after which it takes the next snapshot
  (0: never). After applying, if `applied - node.snapshot_index() >= snapshot_every`, it calls
  `node_.compact(applied, machine_.snapshot())`.
- `restore` in the node's output: rebuild `machine_` with `state_machine::restore` before applying `committed`.
  A snapshot that does not decode throws, like a log entry that is not a valid command.
- The simulation: the cluster takes `snapshot_every` as a parameter. The invariant checker learns about
  compacted logs: Log Matching compares only indexes both logs still hold, and Leader Completeness skips
  indexes a new leader has compacted but checks its snapshot's last term against the committed entry there.
  `caught_up` compares `last_log_index()`.
- The chaos tests take `snapshot_every` from the seed: sometimes 0, mostly between 5 and 50, so both paths run.

**Changes while building it:**
- The cluster takes `cluster_options` with `snapshot_every` and `max_append_bytes`. The chaos tests draw both from
  the seed, from a generator of their own, so every seed keeps the faults it had: `snapshot_every` is 0 for one
  seed in four, else 5 to 50; `max_append_bytes` is 100 instead of 1300 for half the seeds. The states of the
  chaos tests are a few hundred bytes, so with 1300-byte pieces every snapshot went in one piece, and collecting
  pieces never ran under chaos. Counted for the default seeds: 57 of 90 chaos runs take snapshots, 34 send at
  least one, and 5 send one in several pieces.
- The invariant checker sees each log as a `log_view`: the snapshot's index and term, then the entries after it.
  The node gets `snapshot_term()` for it.
- The chaos test with proposals checked that the leader's log holds commands; after compaction it may hold none.
  The checker now counts committed entries by kind (`committed_count`), and the test checks that commands were
  committed.
- A restore also answers every pending request whose index the snapshot covers, with `not_leader`: the node never
  hands those entries out one by one. In practice the node is a follower by then, and the check at the end of
  `take_output` would redirect them anyway; the loop keeps the replica right whatever the host's call pattern.
- Two deliberately injected bugs were caught: a replica that ignores `restore`, and a snapshot that gets the state
  from before the batch just applied. Both targeted tests failed for every seed, the linearizability test for 5
  and 6 of 20 seeds.
- The long run: 1000 seeds of all three chaos tests pass in a Debug build in under seven minutes; the two
  targeted tests pass for 200 seeds.

**Check:**
- A follower that was down while the leader compacted catches up through InstallSnapshot, and its state machine
  equals the others'.
- After all nodes restart from their snapshots, the committed data is still there.
- The chaos tests with proposals and with linearizability pass; 1000 seeds of all chaos tests pass.

#### Step 10.5: Snapshots on disk and in the server

**Goal:** `file_storage` keeps a snapshot file and a log that starts after it, safely across crashes. The server
takes snapshots, and the handbook explains all of phase 10.

**Build:**
- Snapshot file `snapshot`: `[u32 magic "HMSN"][u8 version][u64 last index][u64 last term][data][u32 crc32]`,
  replaced atomically like `hard_state`. A corrupt snapshot stops the server.
- The log file gets a header: `[u32 magic "HMLG"][u8 version][u64 first index][u32 crc32]`. A new log file is
  written as `log.tmp` and renamed. `load` skips records up to the snapshot's index.
- `save_snapshot`: write the snapshot file; then write `log.tmp` with the header and the bytes of the records
  after the snapshot, copied from the current file; sync, rename, sync the directory, reopen.
- A log without the header comes from an older hammurabi: `load` says so and stops.
- Server: `--snapshot-every N` (default 10 000; 0: never), passed through `host_config` to the replica. The host
  logs the snapshot's index at startup.
- Smoke test: with `--snapshot-every 5`, kill a follower, write enough that the leader compacts past it,
  restart it, then kill another node: the restarted one is now in every majority, so writes and reads prove it
  caught up. Finally all restart, and the values are still there.
- Handbook: the Raft chapter on snapshots, the formats, the tests, the limits; the tour's links; README,
  ARCHITECTURE.md, Appendix A.

**Changes while building it:**
- `load` finishes an interrupted `save_snapshot`: whenever the log starts at or before the snapshot's index, it
  calls `replace_log(covered + 1)` after reading. Skipping the covered records is not enough. After an install,
  the old log can end before the snapshot (records 1 and 2, snapshot up to 5); appended to that file, entry 6
  would follow record 2 and be read back as index 3, which the snapshot covers, and be lost. The crash test puts
  the old log back in both cases; without the call, the second case loses the entry appended after the restart.
- `load` also stops on a log that starts after the snapshot ends: that gap can only come from outside, such as a
  deleted snapshot file.
- `file::read_from(offset)` reads the records to keep, so `replace_log` copies them byte for byte and shifts their
  offsets. `replace_file` (temp file, sync, rename, sync the directory) writes the hard state, the snapshot and
  every new log; `open_log` creates a missing log through it, with a header for index 1, so a log without a header
  never exists.
- `replica_output` gets `restored` and `compacted`. The host logs them ("installed the leader's snapshot up to
  index N", "compacted the log up to index N"), and the simulation writes them into its history. The snapshot from
  disk also comes out as `restored` at the first flush; the startup line already names it, so the host logs an
  install only for a snapshot beyond the one it logged last.
- `cluster.sh` passes `HAMMURABI_SNAPSHOT_EVERY` to every server as `--snapshot-every`. The smoke test sets it to
  5 for the whole run, so every part runs with snapshots, and it checks the restarted follower's log for the
  install. Five runs in a row passed, in about 4 seconds each.
- ASan and UBSan with `halt_on_error=1`: all 283 tests and the smoke test pass; clang-tidy is clean. The codecs
  did not change, so no new fuzzing; the file framing is covered by the corruption tests.
- Handbook: sections 13.7 (on disk, with a decision box on the log header) and 13.8 (the server); chapter 10 shows
  all four files and `replace_file`; Appendix A has both formats; the decisions, the limits (a new group for
  snapshots), chapters 1, 5, 9, 11 and 12 and the glossary follow. ARCHITECTURE.md gets a section on snapshots.

**Check:** `[storage]` tests:
- A snapshot survives a restart; after compaction the log holds only later entries, and appending continues.
- The crash between the two steps: a test puts the old log file back after `save_snapshot`, and `load` skips
  the covered records.
- A corrupt snapshot is detected; a log without header is rejected.

The smoke test passes, and so do the sanitizer build and clang-tidy.

---

### Phase 11: Membership changes

Section 5.14 explains the design. As in phase 10, the handbook's chapter grows with every step.

#### Step 11.1: Configurations in the Raft core

**Goal:** The members come from storage and the log, not from the command line. A node counts votes, matches
and read confirmations only from the voters of its current configuration.

**Build:**
- Types:
  ```cpp
  struct member {
      node_id id = 0;
      std::string raft_address;   // "HOST:PORT"; the core never parses it
      std::string client_address; // "HOST:PORT", for leader hints
      bool voter = true;          // false: a learner
  };
  struct configuration {
      std::vector<member> members{}; // ascending ids, each once
  };
  ```
  with small helpers (`find`, `is_voter`, `voter_count`).
- `entry_kind::configuration` (3). Its data is the encoded configuration:
  `[u32 count]` then per member `[u32 id][string raft address][string client address][bool voter]`.
- `snapshot` gains `configuration config`: the configuration as of its last index. The snapshot's chunked
  payload becomes `[configuration][state bytes]`; the snapshot file's version goes to 2. `wire_version` 4.
- `config::members` is replaced by `std::optional<configuration> bootstrap`. On an empty storage (no snapshot,
  no entries) the node saves `snapshot{.last_index = 0, .last_term = 0, .config = *bootstrap}` and uses it.
  Without `bootstrap` it starts without members and waits for a leader.
- The node keeps `configuration_` and `configuration_index_`: the latest configuration entry in its log, else
  its snapshot's. `append_to_log`, `truncate_log_from` (search back), `compact` and installing keep them
  current.
- Counting: `majority()` of the voters; `maybe_advance_commit` counts the voters' match indexes, the leader's
  own only if it votes; `become_leader_if_won` counts votes of voters; `confirmed()` counts rounds of voters.
  Only a voter starts an election. A leader sends to every member but itself, and adds or drops peers in its
  maps when its configuration changes.
- The replica takes leader hints from `node_.configuration()`; its `client_addresses` parameter goes.
- The host parses the members' addresses from the node's configuration and parses again when
  `configuration_index()` changes. The server gets `--bootstrap`; `cluster.sh start` passes it.
- The simulation bootstraps every node with voters 1…n.

**Check:** `[membership]` tests:
- Bootstrap writes the snapshot at index 0 once; a restart with a different `bootstrap` keeps the stored one.
- A configuration entry takes effect when appended and reverts when truncated away.
- A learner is sent entries but counts neither for commits nor for votes; a vote from a non-member does not count.
- A non-voter never starts an election.
- A snapshot carries the configuration as of its index.
- Codec round trips; every earlier test passes with a bootstrap configuration.

**Changes while building it:**
- Bootstrapping is strict: only a storage without term, vote, snapshot and entries is bootstrapped. A node that
  ran before keeps its stored configuration, even an empty one, so a second `--bootstrap` never overwrites
  anything, and `cluster.sh start` can pass it every time. Tests that start a node on prepared storage put the
  first configuration there themselves (`bootstrapped({1, 2, 3})` in `raft_test_helpers.h`).
- The accessor is `current_configuration()`: a member function named `configuration` would hide the type inside
  the class.
- `slice_of_two` cuts the pieces from the encoded configuration and the state as if they were one buffer, without
  copying the state. `wire::crc32` takes an optional previous value, so the payload's CRC is
  `crc32(state, crc32(config))`, computed once in `set_snapshot`.
- A complete payload whose configuration cannot be decoded is answered like a CRC mismatch: drop it, offset 0.
- `compact` moves `configuration_index_` up to the snapshot's index, so after compacting the configuration's
  entry it says the same as after a restart.
- The host compares configurations, not `configuration_index()`: `compact` moves the index without a change, and
  a truncation followed by another configuration at the same index changes it without moving the index. `flush`
  follows the configuration first, then drops messages to nodes without an address (debug log).
- At startup the host checks that the stored configuration has this node at the addresses of its own `--node`
  entry, and stops with a message otherwise: the others would go on sending to the stored addresses. `from_member`
  stays strict in this step (members only, from their configured address); step 11.3 relaxes it.
- The replica's hint is `leader_hint.and_then(address)`: no address when the leader is not (yet) a member.
- Snapshot files of version 1 are refused, since step 10.5 was never released; index 0 must come with term 0.
  `read_configuration` checks the member count against the remaining bytes (at least 13 per member), and
  `read_log_entry` rejects a configuration entry whose data is not a configuration: a node uses the entry as soon
  as it has it.
- A corner case: a node that joins later gets its log from index 1 and knows no configuration for the indexes
  before the entry that added it. If it compacts there, its snapshot carries an empty configuration. That is safe,
  since an empty configuration counts nothing and starts no election, and the CRC tells such a snapshot apart from
  the leader's for the same index.
- The first reason given for rule 1 (the leader needs the new configuration to count that entry's commit) does
  not hold for single-server changes, whose majorities overlap either way. The real reason is when servers switch:
  they learn of commits at different times and forget them on a restart. Rule 1, the handbook and the code comment
  now say so. The two truncation tests use five voters, because with three the leader of the next term could not
  have been elected without the entry.
- 299 tests pass (16 new: 9 `[membership]` tests in `raft_membership_tests.cpp`, 5 codec, 2 storage), also with
  ASan and UBSan (`halt_on_error=1`); clang-tidy is clean. 60 seconds of fuzzing with the new decoders and seeds
  (about 2 million runs) found nothing. 300 seeds of `[chaos]` and of `[snapshot]` pass, and the smoke test passes
  three times in a row. A scratch cluster logs "members: 1, 2, 3 (configuration of index 0)", survives a kill and
  a restart, stops with a clear message when a node restarts on other ports, and a node without `--bootstrap`
  waits, writing only the lock and an empty log.
- Handbook: chapter 14 begins (the idea, configurations in the core, who counts, the first configuration,
  snapshots, the host, tests), with four decision boxes. Chapters 1 to 4, 6, 8, 9, 11, 12, 13 and 15, Appendix A
  and the glossary follow. TOUR.md gets station 17 (members), ARCHITECTURE.md a section on members.

#### Step 11.2: Changing the configuration

**Goal:** A leader changes its members one server at a time, following the rules of section 5.14.

**Build:**
- `[[nodiscard]] std::expected<log_index, change_error> node::propose_configuration(configuration next)`, where
  `change_error` says why not: not the leader (with a hint), the previous change is not committed yet, no entry
  of this term is committed yet, or the change is invalid (more than one voter differs, no voter left, ids out
  of order or twice).
- Promotion: whenever a match index grows, the leader promotes the first learner whose match index has reached
  the commit index, if a change may be proposed now.
- A leader whose committed configuration no longer lists it as a voter steps down, and never starts an
  election afterwards.
- `receive` ignores `request_vote` while this node leads, or follows a known leader and
  `election_elapsed_ < election_timeout_ticks`.

**Example (the 2015 bug).** Four voters S1–S4, S1 leads term 1, S5 is a learner.
1. S1 appends a configuration that makes S5 a voter. It reaches only S5.
2. S2 wins term 2 with the votes of S2, S3 and S4; from then on its messages reach only S3. Without rule 3 it at
   once proposes removing S4; the new configuration {S1, S2, S3} needs 2 of 3, so S2 and S3 commit it.
3. S1 times out and asks for votes in term 3, counting with its own configuration of five voters. S4 (which
   never saw an entry of term 2) and S5 vote for it: S1, S4 and S5 are 3 of 5. S1 leads term 3 and overwrites
   the committed entry.

With rule 3, S2 first commits its no-op, on three of S1–S4. If S1 is among them, the no-op replaces S1's
configuration entry (rule 1), and S1 counts four voters again. If not, S3 and S4 both hold an entry of term 2
and refuse S1's older log, so S1 cannot reach three votes.

**Check:** `[membership]` tests:
- Each refusal reason; a valid change appends one entry.
- A learner is promoted once it has caught up, and not before.
- A leader that removes itself steps down after the commit, not before, and meanwhile does not count itself.
- Followers and the leader ignore `request_vote` within the lease; a removed server cannot depose the leader.
- The example above with five nodes and delivery by hand: S1 never gets three votes.

**Changes while building it:**
- The parameter is `const configuration&`: clang-tidy flags a parameter taken by value and only read.
  `change_error` is `std::variant<not_leader, change_refused>`, and `change_refused` names the three other reasons:
  `change_pending`, `term_not_committed` and `invalid`.
- Validity is checked first: an invalid change stays invalid, a blocked one may pass later, so the caller hears
  the lasting reason at once. "Invalid" also covers what the decoder would refuse (ids not ascending, twice or 0),
  because every node counts with the entry as soon as it has it, and an entry too large for one `append_entries`,
  as for commands.
- After appending, `propose_configuration` calls `maybe_advance_commit`: with fewer voters, an entry that is on
  enough of them already may be committed at once.
- `maybe_change_members` handles rules 4 and 5 and runs last in both handlers that raise a match index (a
  successful `append_entries_reply` with progress, and the `done` branch of `install_snapshot_reply`), because
  stepping down ends the leader state the handler uses. Promotion walks the leader's `match_index` map, in
  ascending ids, and stops after the first promotion; rule 2 would refuse a second one anyway. Rule 5 needs no
  state of its own: a committed configuration without this node as a voter makes it step down, and `tick` lets
  only voters start elections.
- Rule 6 broke two tests that deposed a leader with a `request_vote` of a higher term. They now use an
  `append_entries_reply` and an `append_entries` from the leader of a later term.
- The 2015 test delivers in rounds (`deliver_round`: collect every output first, then deliver), because
  delivering while walking the nodes committed the new leader's no-op within the voting round. Restarting all
  five nodes drops the leases of rule 6, so the logs alone decide S1's election.
- The learner test is split in two: entries, votes and commits; and read confirmations.
- Rule 6 protects only while the leader's heartbeats arrive: a follower that misses them for the minimum
  election timeout takes a removed server's higher term and carries it to the leader with its next answer, as in
  the dissertation. The handbook says so.
- 307 tests pass (8 new `[membership]` tests, one of them from the split), also with ASan and UBSan
  (`halt_on_error=1`); clang-tidy is clean. 300 seeds of `[chaos]` and of `[snapshot]` pass, and so does the
  smoke test.
- Handbook: chapter 14 gets a table of the seven rules and five sections (proposing a change, the 2015 bug,
  promoting learners, a leader that removes itself, removed servers), three decision boxes and four questions.
  The disturber in chapter 5 now has its RequestVote ignored and deposes the leader with its answer to a
  heartbeat. Chapters 1, 3, 8, 12, 15 and 16, the glossary and the answers follow; TOUR.md station 17 and
  ARCHITECTURE.md section 7 cover the changes.

#### Step 11.3: Adding and removing servers from outside

**Goal:** An operator adds and removes servers with `hammurabi-cli`, and `cluster.sh` does it for a local
cluster.

**Build:**
- Client protocol version 2. A request is either a key-value request or an admin request: `add_member{id, raft
  address, client address}`, `remove_member{id}`, `get_members{}`. New answers: the member list, and two
  rejections, `change_in_progress` and `invalid_change`.
- The replica turns admin requests into `propose_configuration`: `add_member` adds a learner, `remove_member`
  drops the member. It answers `ok` when the entry commits, or at once if nothing needs to change.
  `get_members` answers from the leader's configuration, with a flag if a change is not committed yet.
- The host accepts datagrams from senders outside the configuration and answers them at the source address.
- `hammurabi-cli add-node ID=HOST:RAFT_PORT:CLIENT_PORT`, `remove-node ID`, `members`.
- `cluster.sh add ID` starts a node without `--bootstrap` and adds it; `cluster.sh remove ID` removes it and
  stops it. The list of nodes replaces the fixed size.
- Smoke test: add node 4 and wait until `members` lists it as a voter; remove node 1; write and read; restart
  all; the values are still there.

**Check:** protocol and replica tests for the admin requests; an integration test with real hosts in which a
fourth host joins, catches up and votes, and one host is removed; the smoke test.

**Changes while building it:**
- `kv::client_request` is `std::variant<request, admin_request>`. A kind byte after the version tells them apart
  (1 key-value, 2 admin), and an admin request has a type byte of its own (1 `add_member`, 2 `remove_member`,
  3 `get_members`). Node ids are `std::uint32_t` there, because `hammurabi_kv` does not depend on `hammurabi_raft`.
  The decoder checks a member count against the bytes that follow (13 per member at least) before it reserves
  memory.
- Admin requests need no session: each names the state it wants, so a retry that finds that state changes nothing.
  `add_member` for a member with the same addresses, learner or voter, changes nothing; with other addresses it is
  `invalid_change` (remove the member first). `remove_member` for a node that is not a member changes nothing.
- "At once if nothing needs to change" became: `change_in_progress` while the current configuration is not
  committed, because its entry may still be cut off, and ok after a ReadIndex round otherwise. `get_members` goes
  through ReadIndex too: a deposed leader that does not know it yet must not vouch for a list that a newer leader
  may have changed. A waiting read now remembers what it answers (`read_answer`: a `get`, the members, or a fixed
  result), and `read_then_answer` starts one.
- `change_pending` and `term_not_committed` both become `change_in_progress`; both pass within milliseconds.
  `invalid` becomes `invalid_change`. The client retries `change_in_progress` after its retry pause until the
  deadline.
- Only the host parses addresses, so it checks those of `add_member` before the replica sees them: each must parse
  and read exactly as the host writes it (`to_string(parse_endpoint(x)) == x`), else `invalid_change`. Addresses
  are compared as text, by the replica (is this member there already?) and by a restarted server (does the
  configuration expect me here?). `hammurabi-cli add-node` writes them in that form.
- `from_member` became `accept_from` and `endpoint_of`. The host remembers at most 64 strangers and starts over
  when the table is full, a bound against made-up ids; a real stranger sends again with the next heartbeat, and
  the datagram that just arrived is always answered. Ids 0 and the host's own are refused. A stranger that becomes
  a member leaves the table.
- For a change, the client reports `outcome_unknown` if an attempt may have reached a server without an answer
  (`send_result::unanswered`), `change_in_progress` if the last answer said so, and `unavailable` otherwise.
  `members` never reports `outcome_unknown`.
- `cluster.sh` keeps the node list in `run/nodes` (an old `run/size` is converted). `start` without N starts the
  existing cluster again, `add` is safe to repeat, and `remove` keeps the data directory. Commands check for a
  cluster before any `$(…)`, because `die` inside a command substitution would only end the subshell.
- The CLI runs one client call through a template, `finish(io, call)`: clang-tidy flags a coroutine that takes
  its parameters by reference (`cppcoreguidelines-avoid-reference-coroutine-parameters`).
- The replica test harness drops messages to members it has no replica for, such as a learner just added.
- The smoke test also checks that node 4 caught up through the leader's snapshot (its log says "installed the
  leader's snapshot").
- 318 tests pass (7 replica, 2 protocol and 2 integration tests are new), also with ASan and UBSan
  (`halt_on_error=1`); clang-tidy is clean. 300 seeds of `[chaos]` and of `[snapshot]` pass, the fuzzer ran 60 s
  on a new corpus (1.7 million inputs, no finding), and the smoke test passed three times.
- Handbook: chapter 14 gets a section on admin requests (protocol, replica, host, tools) with a sequence figure, a
  table of the answers, three decision boxes, test bullets and five questions. Chapters 1, 5, 9, 11, 12, 15 and
  16, Appendix A (client protocol version 2), the glossary and the answers follow; so do README, ARCHITECTURE.md
  section 7 and TOUR.md.

**Correction, found by the first CI run of pull request #2 (after step 11.4):** the integration test "an admin
request with an address the host cannot parse is an invalid change" failed in both gcc-14 jobs. The configuration
had two members instead of one, and the host warned about node 4's address `localhost:7004`. `serve_client` chose
its answer with a nested `?:`, with `co_await async_submit(...)` in the last branch, and GCC 14 runs that
`co_await` whenever the outer condition picks the inner `?:`, even when the inner one then picks `invalid_change`.
The request reached the replica and was committed, while the client heard `invalid_change`. Clang and Apple Clang
compile the expression as written. A small program without Asio shows it with g++-14 14.2 at `-O0` and `-O2`:
only the nested form with class-type results runs the `co_await`, not a single `?:` with them, not a nested one
with `int` results, and not the `stopped_ || !co_await write(...)` after it. Plain `if` statements now choose the
answer. Built with GCC 14 in Ubuntu 24.04, like the CI, the test fails without the change and passes with it, and
all 335 tests and the smoke test pass. This step had added the second condition; before it, a single `?:` chose
between `malformed` and the replica.

#### Step 11.4: Membership changes under chaos

**Goal:** The simulation changes members at random, under faults, and every safety property and
linearizability hold. The handbook explains all of phase 11.

**Build:**
- The cluster can add a node (empty storage, no bootstrap) and send admin requests. Removed nodes stop.
- The invariant checker checks that consecutive configurations in a log differ in at most one voter.
- A chaos test adds and removes nodes at random while nodes crash, the network splits, drops and duplicates,
  snapshots are taken, and clients run. At the end: heal, a stable leader, all caught up, equal state machines,
  a linearizable history.
- 1000 seeds of every chaos test.
- Handbook: the Raft chapter on membership changes, the formats, the tests, the limits; the tour's links;
  README, ARCHITECTURE.md, Appendix A.

**Check:** the new chaos test and the long run pass, and so do the sanitizer build, clang-tidy and the fuzzer.

**Changes while building it:**
- The cluster got `start_node`, `add_member`, `remove_member` and `stop_removed`, and a simulated admin
  (`tests/sim/admin.h`) that works like `hammurabi-cli add-node`: one request at a time, at the node that last
  looked like the leader; it follows a hint at once, asks the same node again after `change_in_progress`, and
  never gives up. That is safe because admin requests are idempotent, and the chaos test needs a fixed end to
  compare the configuration with. Any other rejection throws: it means a broken test. The simulated clients
  learned to `learn` a node started later.
- The invariant checker checks the configurations in every log, not only the leader's: a configuration is in
  effect when appended, on every node. Each configuration entry after the snapshot is compared with the one
  before it; entries already checked are remembered by index and term, which Log Matching makes safe. A node that
  joined has a snapshot without members, so its first configuration is compared with nothing and not remembered.
  The node got `snapshot_configuration()` for this.
- A configuration entry must fit into one message: five members with addresses like `n12` take 112 bytes. The
  chaos seeds that set `max_append_bytes` to 100 failed with `invalid_change`, so the membership chaos test
  raises it to at least 150.
- **Rule 8, found by the chaos test.** In the first run of 1000 seeds, seed 960 ended stuck: a leader had
  appended its own removal and lost its leadership before the entry was committed. The only voter of the new
  configuration lacked the entry and still counted with the old one, so it needed the old leader's vote, which
  the old leader refused because the voter's log was behind; and the old leader, no longer a voter, never asked
  for votes. This is Figure 4.6 of the dissertation, whose §4.2.2 says that a server outside its own latest
  configuration should still start elections until that configuration is committed. `node::may_campaign` now lets
  a former voter do so (section 5.14, rule 8); a former learner still never asks, as nobody needs its vote. Two
  unit tests cover it, one with the two servers of Figure 4.6; both fail without the rule.
- **The test model, in three versions.** The first kept three to five members and removed any of them. Besides
  seed 960, seed 910 failed with `invalid_change`: the test had removed voters while the nodes it added were still
  learners (down or behind) until one voter with three learners was left, and removing the last voter is refused.
  The system was right. The second version waited, like a careful operator, until every added node was a voter.
  All 1000 seeds passed, but mutation runs showed that the test had gone blind: without rule 2 it no longer failed,
  because changes hardly ever overlapped with promotions, and without rule 8 neither, because with at least three
  voters the deadlock above ends once every node is up. The third version, the one kept, acts like an impatient
  operator: one to five members, no waiting for promotions, but no removal while the leader's configuration has
  fewer than two voters (`leader_voters`).
- Mutation runs: each rule switched off with `false &&` in front of its condition, against the unit tests and
  the simulation tests tagged `[membership]` and 1000 seeds of the membership chaos test.

  | Rule switched off | Unit tests | Simulation, targeted | Chaos, 1000 seeds |
  |---|---|---|---|
  | 2: one change at a time | 3 fail | pass | 7 fail: 6 break safety (State Machine Safety, Leader Completeness), 1 `invalid_change` |
  | 3: first an entry of the leader's term | 2 fail | pass | pass |
  | 5: a leader that removes itself leads until the commit | 3 fail | "a removed leader steps down" fails | pass |
  | 6: ignore RequestVote while a leader is heard | 2 fail | "a removed node that missed its removal" fails | pass |
  | 8: a former voter asks for votes | 2 fail | pass | 127 stuck, among them seeds 8, 14 and 20 |

  Rule 3 needs an exact sequence of events across two leaders that chance does not hit in 1000 runs; its unit
  test replays it message by message. Rules 5 and 6 concern availability, and the chaos test stops removed nodes
  at the next epoch anyway. Without rule 2 the per-log check "one voter per change" stays silent: every step in a
  log still differs in one voter; the danger is two open steps that different nodes have taken to different
  extents, and it shows in its consequences.
- With seeds 1 to 20, a run makes 3 to 20 changes; 18 runs remove the leader at least once, 7 a node that had just
  crashed, and 13 shrink the cluster to a single server for a while.
- 335 tests pass (15 new in the simulation: 8 admin, 1 client, 1 checker, 4 cluster and 1 chaos test; 2 new unit
  tests for rule 8), also with ASan and UBSan (`halt_on_error=1`); clang-tidy is clean. 1000 seeds of every
  chaos test, 4000 runs, pass in just over nine minutes (555 s) in a Debug build. The fuzzer ran 60 s on a new
  corpus (1.8 million inputs, no finding), and the smoke test passed three times.
- Handbook: chapter 14 gets rule 8 with two figures and a decision box, the operator's wait after `add-node`, and
  two questions; chapter 12 the simulation of members, the checker's configurations, the membership chaos test
  with its three versions and the mutation table. Chapters 1, 15, 16 and the answers follow; so do README,
  ARCHITECTURE.md, Appendix A and TOUR.md.
- The first CI run of pull request #2 found a bug of step 11.3 that only GCC shows; see the correction there.

---

## Appendix A: Raft rules and where they live

Test names are quoted from `tests/unit/raft_node_tests.cpp` unless a file is named. Run one with
`./build/Debug/tests/unit/unit_tests "<name>"` (escape a comma in a name as `\,`).

| Rule (paper, Figure 2 unless noted) | Step | Function | Tests |
|---|---|---|---|
| Any message with higher term → update term, become follower | 2.2 | `node::receive` | "newer term -> becomes follower and grants"; "leaders and candidates step down when they see a higher term" |
| Follower: election timeout → become candidate | 2.1 | `node::tick` | "timeout is random but reproducible"; "one-node cluster elects itself leader" |
| Candidate: increment term, vote for self, reset timer, send RequestVote | 2.1 | `become_candidate` | "three-node cluster sends exactly two request_vote messages"; "votes are persisted" |
| Candidate: majority of votes → leader | 2.3 | `handle(request_vote_reply)` | "exactly one leader"; "a reply delivered twice is still one vote"; "a vote from an older term does not count" |
| Candidate: AppendEntries from new leader → follower | 2.3 | `handle(append_entries)` | "leaders and candidates step down when they see a higher term" |
| RequestVote: reply false if term < currentTerm | 2.2 | `node::receive` → `reject_stale` | "older term -> refused, and the reply carries our term" |
| RequestVote: grant if votedFor is null/candidate and log up to date (§5.4.1) | 2.2 | `handle(request_vote)` | "already voted another node -> refused"; "same node asks again -> granted"; "candidate refuses another candidate in the same term"; "vote only for a candidate whose log is at least as up to date" |
| Persist currentTerm, votedFor, log before responding | 2.1, 2.2, 4.1, 6.3–6.4 | `storage` calls | "votes are persisted"; "after granting -> load() shows voted_for saved"; "leader appends a proposed command, persists it and sends it to every peer"; `file_storage_tests.cpp`: "a node votes, appends, and comes back with the same state"; `sim_tests.cpp`: "persistence: a node that forgets its vote lets two leaders win the same term" |
| Leader: heartbeats to prevent elections | 2.3 | `tick`, `send_append_entries` | "heartbeats prevent elections over 1000 ticks"; "a heartbeat resends entries the peers have not confirmed" |
| Leader: append client command, respond after applied | 4.1, 5.1 | `propose`, `replica` | "leader appends a proposed command, persists it and sends it to every peer"; `replica_tests.cpp`: "put then get returns the value" |
| Leader: send entries from nextIndex; on failure decrement nextIndex | 4.1, 4.2, 4.4 | `send_append_entries`, `handle(append_entries_reply)` | "a leader brings lagging and conflicting followers up to date in one heartbeat round"; "after a rejection, the leader jumps back to just past the follower's last entry"; "duplicated and reordered replies leave next_index/match_index correct"; "a lagging follower catches up in batches that each fit in one datagram" |
| Leader: commit N if majority matchIndex ≥ N and log[N].term == currentTerm (§5.4.2) | 4.3 | `maybe_advance_commit` | "figure 8, situation 3"; "1-node cluster commits immediately"; "a proposal on a 3-node cluster is committed on all nodes and appears in committed exactly once" |
| AppendEntries: reply false if term < currentTerm | 2.3 | `node::receive` → `reject_stale` | "leader refuses append_entries from an older term" |
| AppendEntries: reply false if log lacks prevLogIndex/prevLogTerm | 4.1 | `handle(append_entries)` | "follower accepts append_entries only if it has the entry at prev_log_index (Figure 7)" |
| AppendEntries: delete conflicting entries and all after | 4.1 | `handle(append_entries)` | "follower ends up with the leader's log once prev_log_index matches (Figure 7)"; "a late, older append_entries does not truncate matching entries" |
| AppendEntries: append new entries | 4.1 | `handle(append_entries)` | "follower replicates leader's log" |
| AppendEntries: commitIndex = min(leaderCommit, index of last new entry) | 4.1 | `handle(append_entries)` | "follower commits only as far as it has verified" |
| All servers: apply entries up to commitIndex in order | 4.3, 5.1 | `take_output`, `replica` | "a proposal on a 3-node cluster is committed on all nodes and appears in committed exactly once"; `replica_tests.cpp`: "followers apply committed entries too"; `sim_tests.cpp`: "cluster: chaos with proposals keeps every safety invariant" (State Machine Safety) |
| Client sessions / at-most-once execution (§8, dissertation §6.3) | 5.2 | `state_machine::apply` | `kv_tests.cpp`: "a retry executes once and answers the same result twice", "a retried put does not undo another client's later write", "eviction removes the least recently used session"; `replica_tests.cpp`: "a retried cas at the new leader answers ok, not cas_failed" |
| Linearizable reads (§8, dissertation §6.4) | 5.1, 8.1, 8.2 | `request_read`, `replica::submit` | all `[read_index]` tests, e.g. "read_index: a leader cut off from the majority never confirms a read"; `sim_tests.cpp`: "cluster: under chaos, the clients' history stays linearizable" |
| No-op entry at the start of each term (§8) | 4.3 | `become_leader` | "figure 8, situation 3"; "read_index: a new leader's read waits until an entry of its term is committed" |
| Each server compacts its own committed entries into a snapshot; the snapshot keeps the last index and term (§7) | 10.2, 10.4 | `node::compact`, `replica::take_output` | `raft_snapshot_tests.cpp`: "compact replaces the handed-out prefix with a snapshot and persists both", "a node whose log is all snapshot still compares logs by the snapshot's last term"; `replica_tests.cpp`: "a replica takes a snapshot every snapshot_every applied entries" |
| Leader: send InstallSnapshot to a follower whose next entry is compacted (§7) | 10.3 | `send_append_entries`, `send_snapshot_piece` | `raft_snapshot_tests.cpp`: "a leader sends its snapshot in pieces, one at a time, then the entries after it"; "the heartbeat sends again the piece a follower has not confirmed"; "a new snapshot in the middle of a transfer starts it over" |
| InstallSnapshot: reply immediately if term < currentTerm (Figure 13) | 10.3 | `node::receive` → `reject_stale` | `raft_snapshot_tests.cpp`: "an install_snapshot from an older term is answered with the current term and dropped" |
| InstallSnapshot: write the chunk at its offset, wait for more until done (Figure 13) | 10.3 | `handle(install_snapshot)` | `raft_snapshot_tests.cpp`: "a follower collects a snapshot piece by piece and installs it after the last one"; "a piece that does not continue the collected bytes is answered with where to go on"; "pieces that do not add up to the announced CRC are dropped" |
| InstallSnapshot: keep the log after a matching last entry, else discard it; reset the state machine (Figure 13) | 10.3, 10.4 | `handle(install_snapshot)`, `install`, `replica::take_output` | `raft_snapshot_tests.cpp`: "a follower that has the snapshot's last entry needs no snapshot"; "installing a snapshot drops a conflicting suffix first, then replaces the whole log"; `replica_tests.cpp`: "a follower behind the leader's snapshot gets the leader's state from it" |
| Membership rule 1: a configuration takes effect when appended, the previous one when it is truncated (dissertation §4.1) | 11.1 | `append_to_log`, `truncate_log_from`, `configuration_at` | `raft_membership_tests.cpp`: "a configuration entry takes effect when appended, and the one before when it is truncated away"; "of several configuration entries the latest counts, and truncation goes back to the one before" |
| Only voters count: votes, commits, read confirmations (§4) | 11.1 | `become_leader_if_won`, `maybe_advance_commit`, `confirmed` | `raft_membership_tests.cpp`: "a learner is sent entries, but counts for neither votes nor commits"; "a learner's answer confirms no read"; "a learner, or a node that never was a member, starts no election" |
| A snapshot carries the configuration at its last index (§4, §5) | 11.1 | `compact`, `install` | `raft_membership_tests.cpp`: "a snapshot carries the configuration as of its last index"; "a follower takes the configuration from the leader's snapshot" |
| Rules 2 and 3: one change at a time, and only after an entry of the leader's term is committed (§4.1; the 2015 bug) | 11.2 | `propose_configuration`, `change_blocked` | `raft_membership_tests.cpp`: "a leader refuses a configuration change, and says why"; "a new leader changes the configuration only after an entry of its term is committed" |
| Rule 4: new servers join as learners and are promoted once caught up (§4.2.1) | 11.2, 11.3 | `maybe_change_members`, `replica::submit(admin_request)` | `raft_membership_tests.cpp`: "a learner is promoted once it has caught up, and not before"; `replica_tests.cpp`: `[replica][membership]`; `sim_tests.cpp`: "cluster: a node started later is added, catches up through a snapshot and becomes a voter" |
| Rule 5: a leader that removes itself leads until the change is committed, then steps down (§4.2.2) | 11.2 | `maybe_change_members` | `raft_membership_tests.cpp`: "a leader that removes itself leads until the change is committed, then steps down"; `sim_tests.cpp`: "cluster: a removed leader steps down, and the others elect a new one" |
| Rule 6: ignore RequestVote while a leader is heard (§4.2.3) | 11.2 | `node::receive`, `hears_from_leader` | `raft_membership_tests.cpp`: "a node that hears from a leader ignores request_vote (rule 6)"; "a removed server cannot depose the leader"; `sim_tests.cpp`: "cluster: a removed node that missed its removal cannot depose the leader" |
| Rule 7: messages count regardless of the configuration (§4) | 11.1 | `node::receive` | `raft_membership_tests.cpp`: "a node without bootstrap has no members, and waits for a leader"; `integration/membership_tests.cpp` |
| Rule 8: a former voter asks for votes until the change that took its vote away is committed (§4.2.2, Figure 4.6) | 11.4 | `node::tick`, `may_campaign` | `raft_membership_tests.cpp`: "a former voter campaigns until its removal is committed, a former learner never"; "a leader that removed itself and lost its leadership wins again, to commit its removal"; `sim_tests.cpp`: "cluster: members change under chaos, and the history stays linearizable" |

The four safety properties of Figure 3 are checked continuously by `tests/sim/invariant_checker.cpp`
(Election Safety, Log Matching, Leader Completeness, State Machine Safety; tests "invariant_checker: …"), and so,
since step 11.4, is the rule behind single-server changes: consecutive configurations in every log differ in at
most one voter ("invariant_checker: consecutive configurations in a log differ in at most one voter"). The chaos
test "cluster: members change under chaos, and the history stays linearizable" runs all of them while servers
join and leave.
Leader Append-Only holds by construction: only `handle(append_entries)` truncates the log, and it asserts that
this node is not the leader.

## Appendix B: Ideas beyond this plan

| Idea | What it would add |
|---|---|
| Pre-vote (dissertation §9.6) | A node that was cut off would no longer disrupt a healthy leader with a higher term when it returns. This is a liveness improvement only; safety does not change. |
| Check-quorum | A leader that cannot reach a majority steps down by itself, so clients find the real leader faster. |
| Joint consensus (paper §6) | Changing several servers in one step. Phase 11 changes one at a time. |
| Leadership transfer (dissertation §3.10) | A leader that is about to be removed or stopped hands over at once, instead of the cluster waiting an election timeout. |
| Entries kept behind the snapshot | A follower that is only a little behind would get entries instead of the whole snapshot. |
| Leader leases | Even faster reads, at the cost of assuming bounded clock drift. |
| Code coverage report in CI | `llvm-cov`/`gcovr` to show which branches the simulation reaches. |
| Benchmarks | Throughput and latency with `hammurabi-cli` in a loop, or a small load generator. |
