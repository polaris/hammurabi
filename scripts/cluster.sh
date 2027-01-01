#!/usr/bin/env bash
# Runs a local hammurabi cluster: server processes on 127.0.0.1, one data directory each.
# Works with bash 3.2 (the one macOS ships), so: no associative arrays, no mapfile.
#
#   scripts/cluster.sh start N      a new cluster of nodes 1…N (--bootstrap); raft ports 7001…, client ports 8001…
#   scripts/cluster.sh start        start the nodes of the existing cluster again
#   scripts/cluster.sh stop         stop all nodes (SIGTERM)
#   scripts/cluster.sh status       which nodes run, and their ports
#   scripts/cluster.sh add ID       start node ID without --bootstrap and add it to the cluster (hammurabi-cli add-node)
#   scripts/cluster.sh remove ID    remove node ID from the cluster (hammurabi-cli remove-node), then stop it
#   scripts/cluster.sh kill ID      kill one node with SIGKILL (a crash)
#   scripts/cluster.sh restart ID   start it again, with the same data directory
#   scripts/cluster.sh servers      the --servers value for hammurabi-cli
#   scripts/cluster.sh wipe         stop all nodes and delete run/ (the whole cluster only!)
#
# Never delete the data directory of a single node: it would come back as a new member that has forgotten its
# votes and its log, and Raft's safety relies on both (PLAN.md, section 5.7). A removed node keeps its directory too.
#
# Environment: HAMMURABI_SERVER and HAMMURABI_CLI (the binaries), HAMMURABI_RUN_DIR (default: run/ in the repository),
# HAMMURABI_RAFT_BASE and HAMMURABI_CLIENT_BASE (node i uses BASE + i; defaults 7000 and 8000),
# HAMMURABI_SNAPSHOT_EVERY (passed to every server as --snapshot-every, if set).
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
server="${HAMMURABI_SERVER:-$root/build/Debug/apps/server/hammurabi-server}"
cli="${HAMMURABI_CLI:-$root/build/Debug/apps/cli/hammurabi-cli}"
run_dir="${HAMMURABI_RUN_DIR:-$root/run}"
raft_base="${HAMMURABI_RAFT_BASE:-7000}"
client_base="${HAMMURABI_CLIENT_BASE:-8000}"

die() {
    echo "cluster.sh: $*" >&2
    exit 1
}

usage() {
    sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

# The ids of the cluster's nodes, one per line, in ascending order. run/nodes replaced run/size (a fixed 1…N) when
# membership changes came; an old run directory is converted.
node_ids() {
    if [ ! -f "$run_dir/nodes" ] && [ -f "$run_dir/size" ]; then
        seq 1 "$(cat "$run_dir/size")" >"$run_dir/nodes"
        rm -f "$run_dir/size"
    fi
    [ -f "$run_dir/nodes" ] || die "no cluster in $run_dir (run: $0 start N)"
    cat "$run_dir/nodes"
}

# Every command that needs a cluster calls this first: node_ids inside $(…) could only end its subshell.
require_cluster() {
    node_ids >/dev/null
}

has_node() {
    grep -qx "$1" "$run_dir/nodes"
}

check_number() {
    case "$1" in
        '' | *[!0-9]* | 0*) die "'$1' is not a node id" ;;
    esac
}

check_id() {
    check_number "$1"
    require_cluster
    has_node "$1" || die "no node $1 in the cluster (nodes: $(node_ids | tr '\n' ' '))"
}

node_entry() {
    echo "$1=127.0.0.1:$((raft_base + $1)):$((client_base + $1))"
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
# data directory holds a configuration already keeps that one. Without it, a new server waits until a leader adds it.
start_node() {
    local id="$1" i
    is_running "$id" && die "node $id runs already"
    local args=()
    for i in $(node_ids); do
        args+=(--node "$(node_entry "$i")")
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

stop_node() {
    if is_running "$1"; then
        kill -TERM "$(pid_of "$1")" 2>/dev/null || true
    fi
    wait_for_exit "$1"
}

cmd_start() {
    local size="${1:-}" i
    [ -x "$server" ] || die "no server binary at $server (build first, or set HAMMURABI_SERVER)"
    if [ -z "$size" ]; then
        require_cluster
        for i in $(node_ids); do
            is_running "$i" || start_node "$i"
        done
    else
        case "$size" in
            *[!0-9]*) die "usage: $0 start [N]" ;;
        esac
        [ "$size" -ge 1 ] || die "a cluster needs at least one node"
        if [ -f "$run_dir/nodes" ] || [ -f "$run_dir/size" ]; then
            require_cluster
            [ "$(node_ids | tr '\n' ' ')" = "$(seq 1 "$size" | tr '\n' ' ')" ] ||
                die "$run_dir holds a cluster of nodes $(node_ids | tr '\n' ' ')(start it with '$0 start', or wipe it first)"
            for i in $(node_ids); do
                is_running "$i" && die "node $i runs already (stop the cluster first)"
            done
        fi
        mkdir -p "$run_dir"
        seq 1 "$size" >"$run_dir/nodes"
        for i in $(node_ids); do
            start_node "$i" --bootstrap
        done
    fi
    sleep 0.3
    cmd_status
}

cmd_stop() {
    local i
    [ -f "$run_dir/nodes" ] || [ -f "$run_dir/size" ] || return 0
    require_cluster
    for i in $(node_ids); do
        if is_running "$i"; then
            kill -TERM "$(pid_of "$i")" 2>/dev/null || true
        fi
    done
    for i in $(node_ids); do
        wait_for_exit "$i"
    done
}

cmd_status() {
    local i
    require_cluster
    for i in $(node_ids); do
        if is_running "$i"; then
            echo "node $i: running (pid $(pid_of "$i")), raft 127.0.0.1:$((raft_base + i)), clients 127.0.0.1:$((client_base + i))"
        else
            echo "node $i: down"
        fi
    done
}

# Adds node $1: starts it without --bootstrap, then asks the cluster to add it. Safe to repeat, for example after a
# timeout: the node is started only if it does not run, and adding a member twice changes nothing.
cmd_add() {
    local id="${1:-}" servers
    check_number "$id"
    require_cluster
    [ -x "$cli" ] || die "no CLI binary at $cli (build first, or set HAMMURABI_CLI)"
    servers="$(cmd_servers)" # the members so far: a new node cannot answer yet
    if ! has_node "$id"; then
        { node_ids; echo "$id"; } | sort -n >"$run_dir/nodes.new"
        mv "$run_dir/nodes.new" "$run_dir/nodes"
    fi
    is_running "$id" || start_node "$id"
    "$cli" --servers "$servers" --timeout-ms 10000 add-node "$(node_entry "$id")" >/dev/null ||
        die "node $id runs, but adding it failed; try '$0 add $id' again, or '$0 remove $id'"
    echo "node $id: added (a learner until it has caught up, then a voter)"
}

# Removes node $1 from the cluster, then stops it. Its data directory stays.
cmd_remove() {
    local id="${1:-}"
    check_id "$id"
    [ -x "$cli" ] || die "no CLI binary at $cli (build first, or set HAMMURABI_CLI)"
    "$cli" --servers "$(cmd_servers)" --timeout-ms 10000 remove-node "$id" >/dev/null ||
        die "removing node $id failed; it is still a member"
    stop_node "$id"
    node_ids | grep -vx "$id" >"$run_dir/nodes.new" || true
    mv "$run_dir/nodes.new" "$run_dir/nodes"
    echo "node $id: removed and stopped"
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
    local i out=""
    require_cluster
    for i in $(node_ids); do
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
    add) cmd_add "$@" ;;
    remove) cmd_remove "$@" ;;
    kill) cmd_kill "$@" ;;
    restart) cmd_restart "$@" ;;
    servers) cmd_servers ;;
    wipe) cmd_wipe ;;
    *) usage ;;
esac
