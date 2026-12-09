#!/usr/bin/env bash
# The shipped guides must name only options that exist and only workspace files
# that the contract declares. This stops a guide from drifting away from the
# installed commands, and it catches a stale example before a release.
set -euo pipefail

bin_dir="${1:?usage: docs-contract.sh <engine-bin-dir>}"
cd "$(dirname "$0")/.."

docs="README.md AGENTS.md ADVANCED.md CONFIGURATION.md INSTALL.md llms.txt
docs/README.md docs/how-it-works.md"

# One flag per line. A guide flag must equal one of these tokens in full, so a
# typo cannot pass inside a longer option such as --wait-idle.
help_flags="$(
    {
        "$bin_dir/wrk" --help
        "$bin_dir/nrvnad" --help
        "$bin_dir/flw" --help
    } 2>&1 | grep -ohE -- '--[a-z][a-z0-9-]+' | sort -u
)"
[ -n "$help_flags" ] || { echo "no flags found in --help output" >&2; exit 1; }

status=0

# Flags from other tools that the guides show. They are listed here, not
# filtered by pattern, so the guides stay honest about which commands they use.
foreign=" --agent --build --global --skill --test-dir --output-on-failure --init --recursive --config "

for doc in $docs; do
    [ -f "$doc" ] || continue
    for flag in $(grep -ohE -- '--[a-z][a-z0-9-]+' "$doc" | sort -u); do
        case "$foreign" in
            *" $flag "*) continue ;;
        esac
        if ! printf '%s\n' "$help_flags" | grep -qxF -- "$flag"; then
            echo "$doc: names $flag, which no command offers" >&2
            status=1
        fi
    done
done

# Every path and filename the contract declares, read from contract.hpp so a
# new constant is covered without a second list to update here.
declared="$(
    grep -ohE 'constexpr const char\* k[A-Za-z]+ *= *"[^"]+"' include/nrvna/contract.hpp |
        sed -E 's/.*"([^"]+)"/\1/' | sort -u
)"
if [ -z "$declared" ]; then
    echo "include/nrvna/contract.hpp: no workspace names found" >&2
    exit 1
fi

is_declared() {
    printf '%s\n' "$declared" | grep -qxF -- "$1"
}

# Names outside the job contract: files the caller supplies, model files, and
# this guide's own name. The contract cannot declare them.
outside_contract=" notes.txt tokenizer_config.json generation_config.json llms.txt "

for doc in $docs; do
    [ -f "$doc" ] || continue
    for name in $(grep -ohE '[a-z0-9_-]+\.(txt|json|wav|gbnf)' "$doc" | sort -u); do
        case "$outside_contract" in
            *" $name "*) continue ;;
        esac
        if ! is_declared "$name"; then
            echo "$doc: names $name, which contract.hpp does not declare" >&2
            status=1
        fi
    done
    # A state path such as output/<id>/ must name a declared directory. Check
    # the literal directory part and stop at the first <placeholder> segment.
    for path in $(grep -ohE '(input|output|processing|failed)/[A-Za-z0-9._<>/-]*' "$doc" | sort -u); do
        trimmed="${path%/}"
        IFS='/' read -r -a parts <<< "$trimmed"
        prefix=""
        for segment in "${parts[@]}"; do
            [[ "$segment" == *'<'* ]] && break
            prefix="${prefix:+$prefix/}$segment"
        done
        if [ -z "$prefix" ] || ! is_declared "$prefix"; then
            echo "$doc: names $path, which contract.hpp does not declare" >&2
            status=1
        fi
    done
done

if [ "$status" -eq 0 ]; then
    echo "docs-contract: docs match the commands"
fi
exit "$status"
