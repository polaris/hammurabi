#!/usr/bin/env bash
# Runs a local hammurabi cluster: N server processes on 127.0.0.1, one data directory each.
# Works with bash 3.2 (the one macOS ships), so: no associative arrays, no mapfile.
#
#   scripts/cluster.sh start N      N nodes; raft ports 7001…, client ports 8001…; data in run/data/<id>
#                                   (a new cluster starts with all N as members: --bootstrap)
#   scripts/cluster.sh stop         stop all nodes (SIGTERM)
#   scripts/cluster.sh status       which nodes run, and their ports
#   scripts/cluster.sh kill ID      kill one node with SIGKILL (a crash)
#   scripts/cluster.sh restart ID   start it again, with the same data directory
#   scripts/cluster.sh servers      the --servers value for hammurabi-cli
#   scripts/cluster.sh wipe         stop all nodes and delete run/ (the whole cluster only!)
#
# Never delete the data directory of a single node: it would come back as a new member that has forgotten its
# votes and its log, and Raft's safety relies on both (PLAN.md, section 5.7).
#
# Environment: HAMMURABI_SERVER (server binary), HAMMURABI_RUN_DIR (default: run/ in the repository),
# HAMMURABI_RAFT_BASE and HAMMURABI_CLIENT_BASE (node i uses BASE + i; defaults 7000 and 8000),
# HAMMURABI_SNAPSHOT_EVERY (passed to every server as --snapshot-every, if set).
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
server="${HAMMURABI_SERVER:-$root/build/Debug/apps/server/hammurabi-server}"
run_dir="${HAMMURABI_RUN_DIR:-$root/run}"
raft_base="${HAMMURABI_RAFT_BASE:-7000}"
client_base="${HAMMURABI_CLIENT_BASE:-8000}"

die() {
    echo "cluster.sh: $*" >&2
    exit 1
}

usage() {
    sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

cluster_size() {
    [ -f "$run_dir/size" ] || die "no cluster in $run_dir (run: $0 start N)"
    cat "$run_dir/size"
}

check_id() {
    local id="$1" size
    size="$(cluster_size)"
    case "$id" in
        '' | *[!0-9]*) die "'$id' is not a node id" ;;
    esac
    [ "$id" -ge 1 ] && [ "$id" -le "$size" ] || die "no node $id in a cluster of $size"
}

pid_of() {
    cat "$run_dir/$1.pid" 2>/dev/null || true
}

# True if node $1 runs. Checks the command line too, in case the pid was reused by another process. (args, not
# comm: Linux cuts comm off after 15 characters, "hammurabi-serve".)
is_running() {
    local pid
    pid="$(pid_of "$1")"
    [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null && ps -p "$pid" -o args= | grep -q hammurabi-server
}

# Starts node $1. With --bootstrap as $2, the nodes of the cluster become its first configuration; a server whose
# data directory holds a configuration already keeps that one.
start_node() {
    local id="$1" size i
    size="$(cluster_size)"
    is_running "$id" && die "node $id runs already"
    local args=()
    for ((i = 1; i <= size; i++)); do
        args+=(--node "$i=127.0.0.1:$((raft_base + i)):$((client_base + i))")
    done
    if [ "${2:-}" = --bootstrap ]; then
        args+=(--bootstrap)
    fi
    if [ -n "${HAMMURABI_SNAPSHOT_EVERY:-}" ]; then
        args+=(--snapshot-every "$HAMMURABI_SNAPSHOT_EVERY")
    fi
    mkdir -p "$run_dir/data"
    # nohup: the node keeps running when the terminal that started it closes.
    nohup "$server" --id "$id" --data-dir "$run_dir/data/$id" "${args[@]}" >>"$run_dir/$id.log" 2>&1 &
    echo $! >"$run_dir/$id.pid"
}

# Waits up to 5 s for node $1 to exit after a signal.
wait_for_exit() {
    local id="$1" pid tries=0
    pid="$(pid_of "$id")"
    while is_running "$id" && [ "$tries" -lt 50 ]; do
        sleep 0.1
        tries=$((tries + 1))
    done
    if is_running "$id"; then
        echo "node $id did not stop, killing it" >&2
        kill -KILL "$pid" 2>/dev/null || true
    fi
    rm -f "$run_dir/$id.pid"
}

cmd_start() {
    local size="${1:-}" i
    case "$size" in
        '' | *[!0-9]*) die "usage: $0 start N" ;;
    esac
    [ "$size" -ge 1 ] || die "a cluster needs at least one node"
    [ -x "$server" ] || die "no server binary at $server (build first, or set HAMMURABI_SERVER)"
    if [ -f "$run_dir/size" ]; then
        local old
        old="$(cat "$run_dir/size")"
        [ "$old" = "$size" ] || die "$run_dir holds a cluster of $old nodes; membership changes are not supported (wipe it first)"
        for ((i = 1; i <= size; i++)); do
            is_running "$i" && die "node $i runs already (stop the cluster first)"
        done
    fi
    mkdir -p "$run_dir"
    echo "$size" >"$run_dir/size"
    for ((i = 1; i <= size; i++)); do
        start_node "$i" --bootstrap
    done
    sleep 0.3
    cmd_status
}

cmd_stop() {
    local size i
    [ -f "$run_dir/size" ] || return 0
    size="$(cluster_size)"
    for ((i = 1; i <= size; i++)); do
        if is_running "$i"; then
            kill -TERM "$(pid_of "$i")" 2>/dev/null || true
        fi
    done
    for ((i = 1; i <= size; i++)); do
        wait_for_exit "$i"
    done
}

cmd_status() {
    local size i
    size="$(cluster_size)"
    for ((i = 1; i <= size; i++)); do
        if is_running "$i"; then
            echo "node $i: running (pid $(pid_of "$i")), raft 127.0.0.1:$((raft_base + i)), clients 127.0.0.1:$((client_base + i))"
        else
            echo "node $i: down"
        fi
    done
}

cmd_kill() {
    local id="${1:-}"
    check_id "$id"
    is_running "$id" || die "node $id is not running"
    kill -KILL "$(pid_of "$id")"
    wait_for_exit "$id"
    echo "node $id: killed"
}

cmd_restart() {
    local id="${1:-}"
    check_id "$id"
    start_node "$id"
    sleep 0.2
    is_running "$id" || die "node $id did not start; see $run_dir/$id.log"
    echo "node $id: running (pid $(pid_of "$id"))"
}

cmd_servers() {
    local size i out=""
    size="$(cluster_size)"
    for ((i = 1; i <= size; i++)); do
        out="$out${out:+,}127.0.0.1:$((client_base + i))"
    done
    echo "$out"
}

cmd_wipe() {
    cmd_stop
    rm -rf "$run_dir"
}

command="${1:-}"
shift || true
case "$command" in
    start) cmd_start "$@" ;;
    stop) cmd_stop ;;
    status) cmd_status ;;
    kill) cmd_kill "$@" ;;
    restart) cmd_restart "$@" ;;
    servers) cmd_servers ;;
    wipe) cmd_wipe ;;
    *) usage ;;
esac
