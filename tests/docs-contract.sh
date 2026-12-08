#!/usr/bin/env bash
# The shipped guides must name only options that exist and only workspace files
# that the contract declares. This stops a guide from drifting away from the
# installed commands, and it catches a stale example before a release.
set -euo pipefail

bin_dir="${1:?usage: docs-contract.sh <engine-bin-dir>}"
cd "$(dirname "$0")/.."

docs="README.md AGENTS.md ADVANCED.md CONFIGURATION.md INSTALL.md llms.txt
docs/README.md docs/how-it-works.md docs/why.md"

help_all="$("$bin_dir/wrk" --help; "$bin_dir/nrvnad" --help; "$bin_dir/flw" --help)"
status=0

# Flags from the other tools that the guides show. They are listed here, not
# filtered by pattern, so the guides stay honest about which commands they use.
foreign=" --build --test-dir --output-on-failure --init --recursive --config "

for doc in $docs; do
    [ -f "$doc" ] || continue
    for flag in $(grep -ohE -- '--[a-z][a-z0-9-]+' "$doc" | sort -u); do
        case "$foreign" in
            *" $flag "*) continue ;;
        esac
        case "$help_all" in
            *"$flag"*) ;;
            *)
                echo "$doc: names $flag, which no command offers" >&2
                status=1
                ;;
        esac
    done
done

for literal in input/ready processing output failed prompt.txt type.txt \
        result.txt error.txt embedding.json transcript.txt audio.wav meta.json; do
    if ! grep -q "$literal" include/nrvna/contract.hpp; then
        echo "contract.hpp does not declare $literal" >&2
        status=1
    fi
done

if [ "$status" -eq 0 ]; then
    echo "docs-contract: docs match the commands"
fi
exit "$status"
