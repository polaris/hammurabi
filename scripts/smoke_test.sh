#!/usr/bin/env bash
# End-to-end test with real processes, real signals and the real CLI (PLAN.md, step 7.5):
# three nodes, writes, a crashed leader, its restart, and a restart of the whole cluster.
# Uses its own run directory and ports, so it does not disturb a cluster started by hand.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
cli="${HAMMURABI_CLI:-$root/build/Debug/apps/cli/hammurabi-cli}"
tmp="${TMPDIR:-/tmp}"
export HAMMURABI_RUN_DIR="${HAMMURABI_RUN_DIR:-$(mktemp -d "${tmp%/}/hammurabi-smoke.XXXXXX")}"
export HAMMURABI_RAFT_BASE="${HAMMURABI_RAFT_BASE:-17000}"
export HAMMURABI_CLIENT_BASE="${HAMMURABI_CLIENT_BASE:-18000}"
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

echo "== stop the whole cluster and start it again: the data was on disk"
"$cluster" stop
"$cluster" start 3 >/dev/null
expect_value city Ur
expect_value king Hammurabi
expect_value law 282
expect_value era old-babylonian

echo "smoke test passed"
