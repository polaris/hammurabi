#!/usr/bin/env bash
# End-to-end test with real processes, real signals and the real CLI (PLAN.md, steps 7.5, 10.5 and 11.3):
# three nodes, writes, a crashed leader, its restart, a follower that catches up through the leader's snapshot,
# a node that joins and one that is removed, and a restart of the whole cluster. The servers take a snapshot every
# 5 entries, so all of it runs with snapshots.
# Uses its own run directory and ports, so it does not disturb a cluster started by hand.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
cli="${HAMMURABI_CLI:-$root/build/Debug/apps/cli/hammurabi-cli}"
tmp="${TMPDIR:-/tmp}"
export HAMMURABI_RUN_DIR="${HAMMURABI_RUN_DIR:-$(mktemp -d "${tmp%/}/hammurabi-smoke.XXXXXX")}"
export HAMMURABI_RAFT_BASE="${HAMMURABI_RAFT_BASE:-17000}"
export HAMMURABI_CLIENT_BASE="${HAMMURABI_CLIENT_BASE:-18000}"
export HAMMURABI_SNAPSHOT_EVERY="${HAMMURABI_SNAPSHOT_EVERY:-5}"
cluster="$root/scripts/cluster.sh"

[ -x "$cli" ] || { echo "no CLI binary at $cli (build first, or set HAMMURABI_CLI)" >&2; exit 1; }

show_logs() {
    local log
    for log in "$HAMMURABI_RUN_DIR"/*.log; do
        [ -f "$log" ] || continue
        echo "--- $log" >&2
        tail -n 20 "$log" >&2
    done
}

finish() {
    local status=$?
    if [ "$status" -ne 0 ]; then
        echo "smoke test FAILED" >&2
        show_logs
    fi
    "$cluster" wipe >/dev/null 2>&1 || true
    exit "$status"
}
trap finish EXIT

fail() {
    echo "FAIL: $*" >&2
    exit 1
}

kv() {
    "$cli" --servers "$("$cluster" servers)" --timeout-ms 10000 "$@"
}

expect_value() {
    local key="$1" want="$2" got
    got="$(kv get "$key")" || fail "get $key failed"
    [ "$got" = "$want" ] || fail "get $key: expected '$want', got '$got'"
    echo "ok: $key = $want"
}

# The node whose last role change in its log made it leader, in the highest term.
leader() {
    local id best_term=-1 best_id="" line term
    for ((id = 1; id <= 3; id++)); do
        line="$(grep -E '(follower|candidate|leader) in term' "$HAMMURABI_RUN_DIR/$id.log" | tail -n 1 || true)"
        case "$line" in
            *"leader in term"*)
                term="${line##* }"
                if [ "$term" -gt "$best_term" ]; then
                    best_term="$term"
                    best_id="$id"
                fi
                ;;
        esac
    done
    echo "$best_id"
}

echo "== start three nodes in $HAMMURABI_RUN_DIR"
"$cluster" start 3

echo "== write and read"
kv put city Babylon >/dev/null || fail "put city"
kv put king Hammurabi >/dev/null || fail "put king"
expect_value city Babylon
kv cas city --expect Babylon Ur >/dev/null || fail "cas city"
expect_value city Ur
status=0
kv get nothing-here >/dev/null 2>&1 || status=$?
[ "$status" -eq 1 ] || fail "get of a missing key: exit code $status, expected 1"
echo "ok: a missing key gives exit code 1"

echo "== kill the leader"
old_leader="$(leader)"
[ -n "$old_leader" ] || fail "no leader found in the logs"
"$cluster" kill "$old_leader"
kv put law 282 >/dev/null || fail "put after the leader was killed"
expect_value law 282
expect_value king Hammurabi

echo "== restart the old leader, then kill another node: now every majority needs the restarted one"
"$cluster" restart "$old_leader"
other=$((old_leader % 3 + 1))
"$cluster" kill "$other"
kv put era old-babylonian >/dev/null || fail "put with the restarted node in the majority"
expect_value era old-babylonian
expect_value law 282
"$cluster" restart "$other"

echo "== kill a follower and write until the leader has compacted past it; then it needs the leader's snapshot"
current="$(leader)"
[ -n "$current" ] || fail "no leader found in the logs"
follower=$((current % 3 + 1))
third=$((follower % 3 + 1))
"$cluster" kill "$follower"
# Each put is two log entries, the CLI's session and the put: 12 entries, more than two snapshots' worth.
for i in 1 2 3 4 5 6; do
    kv put "tablet$i" "line $i" >/dev/null || fail "put tablet$i"
done
grep -q "compacted the log" "$HAMMURABI_RUN_DIR/$current.log" || fail "node $current never compacted its log"
lines_before="$(wc -l <"$HAMMURABI_RUN_DIR/$follower.log")"
"$cluster" restart "$follower"
"$cluster" kill "$third" # now every majority needs the restarted follower
kv put seal cylinder >/dev/null || fail "put with the restarted follower in the majority"
expect_value seal cylinder
expect_value tablet6 "line 6"
tail -n +"$((lines_before + 1))" "$HAMMURABI_RUN_DIR/$follower.log" | grep -q "installed the leader's snapshot" ||
    fail "node $follower did not install the leader's snapshot"
echo "ok: node $follower caught up through the leader's snapshot"
"$cluster" restart "$third"

echo "== add node 4: it catches up (through a snapshot: the log is compacted), then the leader makes it a voter"
"$cluster" add 4
voter=""
for _ in $(seq 1 50); do
    if kv members 2>/dev/null | grep -q '^4 .* voter$'; then
        voter=yes
        break
    fi
    sleep 0.1
done
[ -n "$voter" ] || fail "node 4 did not become a voter"
grep -q "installed the leader's snapshot" "$HAMMURABI_RUN_DIR/4.log" || fail "node 4 did not get the leader's snapshot"
echo "ok: node 4 got the leader's snapshot and is a voter"

echo "== remove node 1, whatever its role; the others go on without it"
"$cluster" remove 1
members="$(kv members)" || fail "members after node 1 was removed"
echo "$members" | grep -q '^1 ' && fail "node 1 is still a member: $members"
kv put code "282 laws" >/dev/null || fail "put after node 1 was removed"
expect_value code "282 laws"
expect_value seal cylinder

echo "== stop the whole cluster and start it again: snapshots, logs and the members were on disk"
"$cluster" stop
"$cluster" start >/dev/null
expect_value code "282 laws"
expect_value city Ur
expect_value king Hammurabi
expect_value law 282
expect_value era old-babylonian
expect_value tablet1 "line 1"
expect_value seal cylinder

echo "smoke test passed"
