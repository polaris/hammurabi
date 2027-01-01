# hammurabi

A distributed key-value store built on the Raft consensus algorithm, written in C++23.

Three or five `hammurabi-server` processes keep identical copies of a key-value map. They elect a leader, replicate
every write to a majority before confirming it, survive crashes and restarts with their data on disk, and serve
**linearizable** reads and writes: once a write has returned, every later read sees it, no matter which servers
crash or which messages get lost.

The Raft core does no I/O at all. A deterministic simulation drives it through millions of steps with lost,
duplicated and delayed messages, network partitions and crashes, and checks Raft's safety properties and the
linearizability of every client history on the way.

```console
$ scripts/cluster.sh start 3
$ hammurabi-cli put city Babylon
ok
$ hammurabi-cli cas city --expect Babylon Ur
ok
$ scripts/cluster.sh kill 2          # suppose node 2 was the leader
$ hammurabi-cli get city             # a new leader is elected within a few hundred milliseconds
Ur
```

## Features

- **Leader election and log replication** (Raft paper §5), with randomized election timeouts, the no-op entry
  of a new leader, batching under a datagram size limit, and fast log backtracking.
- **Persistence:** term, vote, snapshot and log on disk with `fsync` (`F_FULLFSYNC` on macOS), atomic replacement
  of the hard state and the snapshot, CRC-32 per log record, torn-write detection, and a lock against two servers
  on one directory.
- **Snapshots** (Raft paper §7): each server compacts its log on its own; a follower that is too far behind gets
  the leader's snapshot in chunks over UDP (InstallSnapshot).
- **Membership changes** (dissertation §4): servers join and leave a running cluster, one voter at a time. A new
  server catches up as a learner, and the leader makes it a voter once it has the whole log.
- **Client sessions** (dissertation §6.3): every write runs at most once, even when the client retries after a
  lost answer.
- **Linearizable reads with ReadIndex** (dissertation §6.4): a read costs a heartbeat round, not a log entry.
- **Real network:** UDP between servers, length-prefixed TCP frames for clients, Asio coroutines on one thread.
- **A client that tells the truth:** it finds the leader, retries safely, and reports *outcome unknown* instead
  of guessing when a write's answer is lost.
- **Testing:** unit tests, a deterministic simulation with fault injection and invariant checks, a
  linearizability checker, integration tests over real sockets, an end-to-end smoke test with real processes,
  and a fuzzer for every decoder. CI builds with GCC 14, Clang 19 and Apple Clang, runs ASan/UBSan and
  clang-tidy.

| Included | Not included |
|---|---|
| Leader election, log replication, commit rules | Joint consensus, leadership transfer |
| Persistence of term, vote, snapshot and log | Pre-vote, check-quorum, leader leases |
| Snapshots, InstallSnapshot in chunks | Authentication, encryption |
| `get`, `put`, `delete`, `cas` | Windows |
| Client sessions: each write at most once | |
| Membership changes, one server at a time | |
| ReadIndex reads | |

## Quick start

Prerequisites: a C++23 compiler (GCC 14, Clang 19 with libstdc++ 14, or Apple Clang 17), CMake 3.23 or newer, and
Python 3. Conan, Ninja, clang-format and clang-tidy come from `requirements.txt`, so everyone uses the same
versions as CI.

```sh
python3 -m venv .venv && source .venv/bin/activate && pip install -r requirements.txt
conan profile detect --exist-ok
conan install . --build=missing -s build_type=Debug -s compiler.cppstd=23 -c tools.cmake.cmaketoolchain:generator=Ninja
cmake --preset conan-debug
cmake --build --preset conan-debug
```

The first `conan install` may build the dependencies from source; later runs reuse Conan's cache.

Start a local cluster and talk to it:

```sh
scripts/cluster.sh start 3                    # raft ports 7001-7003, client ports 8001-8003, data in run/
cli=./build/Debug/apps/cli/hammurabi-cli
$cli put greeting hello                       # ok
$cli get greeting                             # hello
$cli cas greeting --expect hello servus       # ok
$cli cas greeting --expect hello again        # cas failed: the current value is "servus" (exit code 1)
$cli delete greeting                          # ok
scripts/cluster.sh status                     # which nodes run
scripts/cluster.sh kill 1                     # SIGKILL one node: a crash
scripts/cluster.sh restart 1                  # back, with the same data directory
scripts/cluster.sh add 4                      # start node 4 and add it to the cluster
$cli --servers "$(scripts/cluster.sh servers)" members   # one line per server: id, addresses, voter or learner
scripts/cluster.sh remove 1                   # remove node 1 from the cluster, then stop it
scripts/cluster.sh stop                       # stop all nodes
scripts/cluster.sh start                      # start the nodes of the existing cluster again
scripts/cluster.sh wipe                       # stop everything and delete run/
```

`scripts/cluster.sh start 5` starts five nodes; `scripts/cluster.sh servers` prints the matching `--servers` value
for the CLI. The CLI's default `--servers` are nodes 1 to 3, so after `add` and `remove` pass the value explicitly.

### The CLI

```
hammurabi-cli [--servers HOST:PORT,...] [--timeout-ms N] [--verbose] COMMAND
  get KEY
  put KEY VALUE
  delete KEY
  cas KEY (--expect VALUE | --expect-absent) NEW
  add-node ID=HOST:RAFT_PORT:CLIENT_PORT     add a server; it votes once it has caught up
  remove-node ID                             remove a server
  members                                    list the servers, one per line
```

The admin commands need no session: repeating one is harmless, because adding a member that is there already, or
removing one that is gone, changes nothing. While another change is not committed yet (the promotion of a new
server, say), the CLI retries until its timeout.

| Exit code | Meaning |
|---|---|
| 0 | Success. `get` prints the value, `members` the list, writes and admin commands print `ok`. |
| 1 | Executed, but negative: `not found`, `cas failed`. |
| 2 | Not executed, or nobody knows: no server answered in time, a write's answer was lost (*outcome unknown*), or the cluster refused a change of its members. |
| 100+ | Usage errors (CLI11), including keys and values over 1 KiB. |

### The server

```sh
hammurabi-server --id 2 --data-dir run/data/2 --bootstrap \
    --node 1=127.0.0.1:7001:8001 --node 2=127.0.0.1:7002:8002 --node 3=127.0.0.1:7003:8003
```

Each `--node` is `ID=HOST:RAFT_PORT:CLIENT_PORT`. The server's own entry says where it listens. With `--bootstrap`,
on an empty data directory, all entries become the members of a new cluster; after that the configuration in the
data directory counts, and a restart needs only the server's own entry. Without `--bootstrap`, a server on an
empty data directory has no members and waits for a leader to add it (`hammurabi-cli add-node`).
`scripts/cluster.sh start N` passes the flag.
`--snapshot-every N` takes a snapshot after every N applied entries (default 10 000; 0: never), and `--tick-ms`
sets the length of a Raft tick (default 10). The server stops on SIGINT or SIGTERM, and on any disk error (after a
failed `fsync`, nobody knows what is on disk).

## Tests

```sh
ctest --preset conan-debug              # everything: 335 tests, a few seconds
ctest --preset conan-debug -L chaos     # only the randomized fault-injection tests
ctest --preset conan-debug -L integration
HAMMURABI_SEED=7 ./build/Debug/tests/sim/sim_tests "[chaos]"   # replay one seed of the chaos tests
HAMMURABI_SEEDS=1000 ./build/Debug/tests/sim/sim_tests "[chaos]" # a long run: seeds 1 to 1000 (about 9 minutes)
scripts/smoke_test.sh                   # real processes, signals, the CLI and snapshots
scripts/check.sh                        # formatting, build and all tests: run before pushing
```

**How the tests are built up:**

- **Unit tests** for the codec, the Raft node (every rule of the paper's Figure 2), the state machine, sessions,
  the replica and the file storage, including torn writes and corrupt files.
- **Deterministic simulation** (`tests/sim`): whole clusters in one process, with a simulated network that loses,
  duplicates, delays and reorders messages and splits the cluster, plus crashes and restarts, and a simulated
  admin that adds and removes servers. One seed reproduces a run exactly.
- **Invariants** checked after every step: Election Safety, Log Matching, Leader Completeness and State Machine
  Safety, and that consecutive configurations in every log differ in at most one voter.
- **Linearizability checker:** simulated clients record every operation with its start and end; a search in the
  style of Wing & Gong checks that some order of the operations explains every answer. A deliberately broken read
  path (the leader answers from its own map) is caught; the real one passes.
- **Integration tests** run real hosts over real sockets on localhost, including a leader that stops mid-test.
- **Smoke test:** three server processes, a SIGKILLed leader, a restart, a node that joins and one that is
  removed, and a full cluster restart that must keep all values.
- **Fuzzing** (`fuzz/`): libFuzzer feeds every decoder that sees outside bytes and checks that whatever decodes
  encodes back to the same bytes.

### Build options

Pass these to `cmake --preset conan-debug`:

| Option | Default | Effect |
|---|---|---|
| `-DHAMMURABI_WARNINGS_AS_ERRORS=ON` | `OFF` | Treat compiler warnings as errors |
| `-DHAMMURABI_SANITIZERS=address,undefined` | empty | Build with the given sanitizers, passed to `-fsanitize=` |
| `-DHAMMURABI_CLANG_TIDY=ON` | `OFF` | Run clang-tidy on hammurabi's own code while compiling |
| `-DHAMMURABI_FUZZ=ON` | `OFF` | Build `fuzz/decode_fuzzer` (LLVM Clang with libFuzzer) |

## How it is built

```
hammurabi-cli ──TCP──▶ hammurabi-server
                         host            Asio: UDP, TCP, timer, coroutines (one thread)
                          └─ replica     Raft node + key-value state machine + waiting clients
                               ├─ raft::node          pure logic: no sockets, no clock, no files
                               └─ kv::state_machine   the data and the client sessions
                         file_storage    term, vote and log on disk
```

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): the layers, the life of a write and of a read, the file
  format, and the key decisions with their reasons.
- [docs/PLAN.md](docs/PLAN.md): the step-by-step plan the project was built from, with every decision and what
  changed while building it.
- [docs/handbuch/](docs/handbuch/): a system handbook in German, written in Typst: Raft in detail, the design, the
  architecture and the code, with diagrams and the reasons behind each decision. Build it with
  `typst compile --root . docs/handbuch/handbuch.typ` (Typst 0.15; the packages fletcher and cetz are fetched on
  first use).
- [docs/TOUR.md](docs/TOUR.md): a guided tour through the code in German, station by station from the wire format
  to the programs, with questions and answers. It goes with the handbook.

## Known limitations

- **Snapshots pause the server.** A snapshot serializes the whole state and writes it with `fsync` on the
  server's one thread. The node keeps the last snapshot's bytes to send it, so the state is in memory twice, and a
  follower behind the snapshot gets all of it.
- **Data directories of earlier versions cannot be read.** A log from before snapshots has no header, and a
  snapshot file from before configurations has version 1; the server says so and stops. Start the whole cluster
  again with empty data directories (`scripts/cluster.sh wipe`).
- **One server at a time.** There is no joint consensus, so replacing a server takes two changes, and no
  leadership transfer: a leader that removes itself leaves the cluster without a leader for an election timeout.
  A configuration must fit into one log entry, which allows about 30 members with addresses like
  `127.0.0.1:7001`. `add-node` answers once the new server is a learner; wait until `members` lists it as a voter
  before removing another server, because a learner does not count yet.
- **Never delete the data directory of a single node.** It would come back as a member that has forgotten its
  votes and its log; Raft's safety depends on both. To replace a node, remove it and add a new one under a new id
  (`scripts/cluster.sh remove` and `add`); `scripts/cluster.sh wipe` deletes the whole cluster at once.
- **Bit rot is treated like a torn write.** A damaged record in the middle of the log cuts off everything after
  it, which can lose entries this node had confirmed. Telling the two apart needs more than a per-record checksum.
- **Small values.** Key and value together are limited to 1 KiB, so that every command fits into one UDP datagram.
- **No security.** A datagram from a member is accepted only from the address that the configuration gives for
  it; that catches some misconfiguration, not attackers. A server that is not a member, such as one that is
  joining, is heard from any address, and there is no cluster id: a misconfigured server of another cluster whose
  id is not a member here can disturb this one.

## History

This is a rewrite of a 2019 version; the old code is tagged [`legacy-2019`](../../tree/legacy-2019).
docs/PLAN.md, section 4, lists what was wrong with it and how the new design rules each problem out.

## License

See [LICENSE](LICENSE).
