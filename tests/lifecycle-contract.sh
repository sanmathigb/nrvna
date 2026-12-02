#!/usr/bin/env bash
set -euo pipefail

bin_dir="${1:?usage: lifecycle-contract.sh <engine-bin-dir>}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

# Lifecycle subcommands own their help and do not execute.
status_help="$("$bin_dir/nrvnad" status --help)"
case "$status_help" in
    *'Usage: nrvnad status <workspace> [--json]'*) ;;
    *) echo "status --help did not show status help" >&2; exit 1 ;;
esac
stop_help="$("$bin_dir/nrvnad" stop --help)"
case "$stop_help" in
    *'Usage: nrvnad stop <workspace> [--timeout <1-3600>]'*) ;;
    *) echo "stop --help did not show stop help" >&2; exit 1 ;;
esac
daemon_help="$("$bin_dir/nrvnad" --help)"
case "$daemon_help" in
    *'nrvnad <workspace> <model> [options]'*) ;;
    *) echo "daemon help does not show workspace-first run syntax" >&2; exit 1 ;;
esac

# An option cannot stand in for the required workspace.
status_out="$tmp/status-option.out"
status_err="$tmp/status-option.err"
if "$bin_dir/nrvnad" status --json >"$status_out" 2>"$status_err"; then
    echo "status accepted --json as a workspace" >&2; exit 1
fi
[ ! -s "$status_out" ] || { echo "invalid status wrote to stdout" >&2; exit 1; }
grep -q 'Usage: nrvnad status' "$status_err" || {
    echo "invalid status did not print usage" >&2; exit 1;
}
if "$bin_dir/nrvnad" stop --bogus >/dev/null 2>&1; then
    echo "stop accepted an option as a workspace" >&2; exit 1
fi

# status on a workspace with no daemon: exit 1, says not running
mkdir -p "$tmp/ws1"
if "$bin_dir/nrvnad" status "$tmp/ws1"; then
    echo "status on empty workspace should exit 1" >&2; exit 1
fi

# status on a missing workspace: exit 1, no crash
if "$bin_dir/nrvnad" status "$tmp/nope"; then
    echo "status on missing workspace should exit 1" >&2; exit 1
fi

# stale pid/ready/info files are cleaned up when no lock is held
mkdir -p "$tmp/ws2"
echo "999999" > "$tmp/ws2/.nrvnad.pid"
echo "stale" > "$tmp/ws2/.nrvnad.ready"
echo "{}" > "$tmp/ws2/.nrvnad.info"
"$bin_dir/nrvnad" status "$tmp/ws2" && { echo "stale files should read as not running" >&2; exit 1; }
[ ! -f "$tmp/ws2/.nrvnad.pid" ]   || { echo "stale pid not cleaned" >&2; exit 1; }
[ ! -f "$tmp/ws2/.nrvnad.ready" ] || { echo "stale ready not cleaned" >&2; exit 1; }
[ ! -f "$tmp/ws2/.nrvnad.info" ]  || { echo "stale info not cleaned" >&2; exit 1; }

# --json shape when not running
json="$("$bin_dir/nrvnad" status "$tmp/ws1" --json || true)"
case "$json" in
    *'"running":false'*) ;;
    *) echo "status --json missing running:false: $json" >&2; exit 1 ;;
esac

# stop when nothing is running: exit 0, quiet success
mkdir -p "$tmp/ws3"
"$bin_dir/nrvnad" stop "$tmp/ws3" || { echo "stop with no daemon should exit 0" >&2; exit 1; }

# Lifecycle verbs reject unknown, incomplete, and misplaced options.
if "$bin_dir/nrvnad" stop "$tmp/ws3" --timeout >/dev/null 2>&1; then
    echo "stop accepted a missing timeout value" >&2; exit 1
fi
if "$bin_dir/nrvnad" stop "$tmp/ws3" --bogus 5 >/dev/null 2>&1; then
    echo "stop accepted an unknown option" >&2; exit 1
fi
if "$bin_dir/nrvnad" status "$tmp/ws3" --bogus >/dev/null 2>&1; then
    echo "status accepted an unknown option" >&2; exit 1
fi
if "$bin_dir/nrvnad" "$tmp/ws3" --workers 1 >/dev/null 2>&1; then
    echo "daemon accepted a missing model" >&2; exit 1
fi
if "$bin_dir/nrvnad" "$tmp/correct-workspace" definitely-missing-model >"$tmp/missing-model.out" 2>"$tmp/missing-model.err"; then
    echo "daemon accepted a missing model file" >&2; exit 1
fi
grep -Fq "Model not found: definitely-missing-model" "$tmp/missing-model.err" || {
    echo "daemon did not treat the first positional as the workspace" >&2; exit 1;
}
test -d "$tmp/correct-workspace" || {
    echo "daemon did not create the first positional workspace" >&2; exit 1;
}
: > "$tmp/model.gguf"
if "$bin_dir/nrvnad" "$tmp/model.gguf" "$tmp/ws3" --drain >"$tmp/reversed.out" 2>"$tmp/reversed.err"; then
    echo "daemon accepted model-first arguments" >&2; exit 1
fi
grep -q 'arguments appear reversed; use nrvnad <workspace> <model>' "$tmp/reversed.err" || {
    echo "daemon did not explain reversed arguments" >&2; exit 1;
}
if "$bin_dir/nrvnad" "$tmp/ws3" "$tmp/model.gguf" --workers 2oops >/dev/null 2>&1; then
    echo "daemon accepted a partially numeric worker count" >&2; exit 1
fi

# A lock link must never redirect startup writes or maintenance locking.
mkdir -p "$tmp/unsafe-lock"
echo 'keep this file' > "$tmp/lock-target"
ln -s "$tmp/lock-target" "$tmp/unsafe-lock/.nrvnad.lock"
if "$bin_dir/nrvnad" "$tmp/unsafe-lock" definitely-missing-model > /dev/null 2>"$tmp/unsafe-lock.err"; then
    echo "daemon accepted a linked lock" >&2; exit 1
fi
[ "$(cat "$tmp/lock-target")" = 'keep this file' ] || {
    echo "daemon overwrote the lock link target" >&2; exit 1;
}
grep -q 'workspace lock' "$tmp/unsafe-lock.err"
if "$bin_dir/nrvnad" clean "$tmp/unsafe-lock" >/dev/null 2>&1; then
    echo "maintenance accepted a linked lock" >&2; exit 1
fi
echo 'stale' > "$tmp/unsafe-lock/.nrvnad.pid"
"$bin_dir/nrvnad" status "$tmp/unsafe-lock" >/dev/null 2>&1 && exit 1
[ -f "$tmp/unsafe-lock/.nrvnad.pid" ] || {
    echo "status acquired a linked lock and cleaned lifecycle files" >&2; exit 1;
}
mkdir -p "$tmp/fifo-lock"
mkfifo "$tmp/fifo-lock/.nrvnad.lock"
"$bin_dir/nrvnad" "$tmp/fifo-lock" definitely-missing-model >/dev/null 2>"$tmp/fifo-lock.err" && exit 1
grep -q 'workspace lock is not a regular file' "$tmp/fifo-lock.err"
if "$bin_dir/nrvnad" clean "$tmp/fifo-lock" >/dev/null 2>&1; then
    echo "maintenance accepted a FIFO lock" >&2; exit 1
fi

# Status and stop must reject special lifecycle files without blocking.
mkdir -p "$tmp/fifo-runtime"
mkfifo "$tmp/fifo-runtime/.nrvnad.pid"
mkfifo "$tmp/fifo-runtime/.nrvnad.info"
"$bin_dir/nrvnad" status "$tmp/fifo-runtime" >/dev/null 2>&1 && {
    echo "status treated FIFO lifecycle files as a running daemon" >&2; exit 1;
}
"$bin_dir/nrvnad" stop "$tmp/fifo-runtime" >/dev/null 2>&1 || true

# PID publication replaces the link itself, not its target.
mkdir -p "$tmp/unsafe-pid"
echo 'keep this file' > "$tmp/pid-target"
ln -s "$tmp/pid-target" "$tmp/unsafe-pid/.nrvnad.pid"
"$bin_dir/nrvnad" "$tmp/unsafe-pid" definitely-missing-model >/dev/null 2>&1 && exit 1
[ "$(cat "$tmp/pid-target")" = 'keep this file' ]
[ ! -L "$tmp/unsafe-pid/.nrvnad.pid" ]
grep -Eq '^[0-9]+$' "$tmp/unsafe-pid/.nrvnad.pid"

echo "lifecycle-contract: all checks passed"
