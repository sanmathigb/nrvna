#!/usr/bin/env bash
set -euo pipefail

bin_dir="${1:?usage: primitive-contract.sh <engine-bin-dir>}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

help="$("$bin_dir/nrvnad" --help)"
case "$help" in
    *'See the installed CONFIGURATION.md.'*) ;;
    *) echo "nrvnad help does not point to the installed configuration guide" >&2; exit 1 ;;
esac
case "$help" in
    *'Development reference (may differ from this release)'*)
        echo "nrvnad help points users to mismatched development docs" >&2; exit 1 ;;
esac
case "$help" in
    *'nrvnad <workspace> <model> [options]'*'Each job starts with fresh context.'*) ;;
    *) echo "nrvnad help does not explain its workspace-first job model" >&2; exit 1 ;;
esac

flw_help="$("$bin_dir/flw" --help)"
case "$flw_help" in
    *'wait for a tagged batch'*'read tagged results as NDJSON'*) ;;
    *) echo "flw help does not distinguish batch barriers from collection" >&2; exit 1 ;;
esac

wrk_help="$("$bin_dir/wrk" --help)"
case "$wrk_help" in
    *'--json-schema <path>'*'--grammar <path>'*) ;;
    *) echo "wrk help omits structured output options" >&2; exit 1 ;;
esac
case "$wrk_help" in
    *'wrk prints the job ID.'*'A file path alone does not read that file.'*) ;;
    *) echo "wrk help does not explain prompt input and job ID output" >&2; exit 1 ;;
esac
case "$flw_help" in
    *'One job: 0 done; 1 failed, missing, or error; 2 queued or running'*) ;;
    *) echo "flw help does not scope job-result exit codes" >&2; exit 1 ;;
esac
case "$flw_help" in
    *'With -w, provide a job ID as an argument or through stdin.'*) ;;
    *) echo "flw help does not require an explicit wait job ID" >&2; exit 1 ;;
esac

for bad_flag in --nonsense --jsonn -x; do
    if "$bin_dir/flw" "$tmp" "$bad_flag" >/dev/null 2>&1; then
        echo "flw accepted unknown option: $bad_flag" >&2
        exit 1
    fi
done

done_id="00001781482179019396_4090_000000"
mkdir -p "$tmp/output/$done_id"
printf 'unrelated\n' > "$tmp/output/$done_id/result.txt"

if printf '' | "$bin_dir/flw" "$tmp" -w >/dev/null 2>&1; then
    echo "flw -w accepted empty piped input" >&2
    exit 1
fi

# A validly-shaped but absent ID is missing, not merely "not ready".
missing_id="00001781482179019395_4090_999999"
missing_rc=0
"$bin_dir/flw" "$tmp" "$missing_id" >/dev/null 2>&1 || missing_rc=$?
[ "$missing_rc" -eq 1 ] || { echo "missing job should exit 1, got $missing_rc" >&2; exit 1; }

if "$bin_dir/flw" "$tmp" "$done_id" "$missing_id" >/dev/null 2>&1; then
    echo "flw accepted multiple job IDs" >&2; exit 1
fi

if "$bin_dir/wrk" "$tmp" "audio" --stt >/dev/null 2>&1; then
    echo "wrk accepted the removed --stt option" >&2; exit 1
fi

# Attaching audio submits a complete transcription job. Submission validates
# the path and extension without starting inference.
audio_ws="$tmp/audio"
dummy_wav="$tmp/memo.wav"
printf 'RIFFdummyWAVE' > "$dummy_wav"
audio_id="$("$bin_dir/wrk" "$audio_ws" -a "$dummy_wav")"
[ -n "$audio_id" ] || { echo "wrk -a audio.wav did not print a job id" >&2; exit 1; }
audio_dir="$audio_ws/input/ready/$audio_id"
[ -d "$audio_dir" ] || { echo "audio-only job was not published" >&2; exit 1; }
[ "$(cat "$audio_dir/type.txt")" = "stt" ] || { echo "audio-only job did not default to STT" >&2; exit 1; }
# Audio paired with a conflicting output mode is still rejected.
if "$bin_dir/wrk" "$audio_ws" "speak" --audio "$dummy_wav" --tts >/dev/null 2>&1; then
    echo "wrk accepted --audio combined with --tts" >&2; exit 1
fi
# Help advertises the alias and the default.
case "$wrk_help" in
    *'-a, --audio'*) ;;
    *) echo "wrk help omits the -a audio alias" >&2; exit 1 ;;
esac

# Structured output is part of the durable job contract. JSON Schema input is
# preserved, converted to effective GBNF before publication, and identified in
# metadata so consumers do not need to infer the format from filenames.
schema="$tmp/answer.schema.json"
structured_ws="$tmp/structured"
printf '{"type":"object","properties":{"answer":{"type":"string"}},"required":["answer"]}\n' > "$schema"
structured_id="$("$bin_dir/wrk" "$structured_ws" "Return the answer" --json-schema "$schema")"
structured_dir="$structured_ws/input/ready/$structured_id"
[ -s "$structured_dir/schema.json" ] || { echo "schema.json was not preserved" >&2; exit 1; }
[ -s "$structured_dir/grammar.gbnf" ] || { echo "effective grammar.gbnf was not written" >&2; exit 1; }
cmp -s "$schema" "$structured_dir/schema.json" || { echo "schema.json changed during submission" >&2; exit 1; }
grep -q '^root ::=' "$structured_dir/grammar.gbnf" || { echo "effective GBNF has no root rule" >&2; exit 1; }
case "$(cat "$structured_dir/meta.json")" in
    *'"output_format": "json_schema"'*) ;;
    *) echo "structured output format missing from metadata" >&2; exit 1 ;;
esac
structured_rc=0
structured_json="$("$bin_dir/flw" "$structured_ws" "$structured_id" --json)" || structured_rc=$?
[ "$structured_rc" -eq 2 ] || { echo "queued structured job should exit 2" >&2; exit 1; }
case "$structured_json" in
    *'"output_format":"json_schema"'*) ;;
    *) echo "flw JSON omitted output_format: $structured_json" >&2; exit 1 ;;
esac

grammar="$tmp/answer.gbnf"
printf 'root ::= "yes" | "no"\n' > "$grammar"
grammar_id="$("$bin_dir/wrk" "$structured_ws" "Answer yes or no" --grammar "$grammar")"
grammar_dir="$structured_ws/input/ready/$grammar_id"
cmp -s "$grammar" "$grammar_dir/grammar.gbnf" || { echo "GBNF grammar was not preserved" >&2; exit 1; }
case "$(cat "$grammar_dir/meta.json")" in
    *'"output_format": "gbnf"'*) ;;
    *) echo "GBNF output format missing from metadata" >&2; exit 1 ;;
esac

if "$bin_dir/wrk" "$structured_ws" "embed this" --embed --json-schema "$schema" >/dev/null 2>&1; then
    echo "wrk accepted structured output for an embedding job" >&2; exit 1
fi

printf '{not json}\n' > "$tmp/invalid.schema.json"
if "$bin_dir/wrk" "$structured_ws" "invalid" --json-schema "$tmp/invalid.schema.json" >/dev/null 2>&1; then
    echo "wrk accepted invalid JSON Schema" >&2; exit 1
fi
if "$bin_dir/wrk" "$structured_ws" "missing" --grammar "$tmp/missing.gbnf" >/dev/null 2>&1; then
    echo "wrk accepted a missing GBNF file" >&2; exit 1
fi
if "$bin_dir/wrk" "$structured_ws" "ambiguous" --json-schema "$schema" --grammar "$grammar" >/dev/null 2>&1; then
    echo "wrk accepted two structured output formats" >&2; exit 1
fi
ln -s "$schema" "$tmp/schema-link.json"
if "$bin_dir/wrk" "$structured_ws" "linked" --json-schema "$tmp/schema-link.json" >/dev/null 2>&1; then
    echo "wrk accepted a symlinked JSON Schema" >&2; exit 1
fi

bad_id="00001781482179019397_4090_000001"
mkdir -p "$tmp/input/ready/$bad_id"
counts="$("$bin_dir/flw" "$tmp" --json)"
case "$counts" in
    *'"queued":0'*) ;;
    *)
        echo "malformed ready job counted as queued: $counts" >&2
        exit 1
        ;;
esac

queued_id="$("$bin_dir/wrk" "$tmp" "queued job")"
queued_rc=0
"$bin_dir/flw" "$tmp" "$queued_id" --json >/dev/null || queued_rc=$?
[ "$queued_rc" -eq 2 ] || { echo "queued JSON job should exit 2, got $queued_rc" >&2; exit 1; }

# ── Output artifact rule through flw --json ──────────────────────────────
embed_id="00001781482179019398_4090_000002"
mkdir -p "$tmp/output/$embed_id"
printf '{"dim":1,"vector":[0.5]}\n' > "$tmp/output/$embed_id/embedding.json"
printf '{"submitted_at":"2026-01-01T00:00:00.000000Z","mode":"embed","status":"done","model_name":"embed.gguf"}\n' > "$tmp/output/$embed_id/meta.json"
json="$("$bin_dir/flw" "$tmp" "$embed_id" --json)"
case "$json" in
    *'"artifact_kind":"embedding"'*) ;;
    *) echo "embedding artifact_kind missing: $json" >&2; exit 1 ;;
esac
case "$json" in
    *'"artifact_path":"'*embedding.json'"'*) ;;
    *) echo "embedding artifact_path missing: $json" >&2; exit 1 ;;
esac
case "$json" in
    *'"model_name":"embed.gguf"'*) ;;
    *) echo "model_name missing from job JSON: $json" >&2; exit 1 ;;
esac

# Priority: result.txt beats transcript.txt in the same job dir
both_id="00001781482179019399_4090_000003"
mkdir -p "$tmp/output/$both_id"
printf 'the result\n' > "$tmp/output/$both_id/result.txt"
printf 'the transcript\n' > "$tmp/output/$both_id/transcript.txt"
json="$("$bin_dir/flw" "$tmp" "$both_id" --json)"
case "$json" in
    *'"artifact_kind":"result"'*) ;;
    *) echo "artifact priority broken: $json" >&2; exit 1 ;;
esac

# A symlinked artifact or job directory is not this workspace's own file.
sym_target="$tmp/outside-secret.txt"
printf 'outside secret\n' > "$sym_target"
sym_id="00001781482179019404_4090_000008"
mkdir -p "$tmp/output/$sym_id"
ln -s "$sym_target" "$tmp/output/$sym_id/result.txt"
if "$bin_dir/flw" "$tmp" "$sym_id" >"$tmp/sym.out" 2>/dev/null; then
    echo "flw read a symlinked result artifact" >&2; exit 1
fi
if grep -q 'outside secret' "$tmp/sym.out"; then
    echo "flw printed bytes from a symlinked result artifact" >&2; exit 1
fi
dir_id="00001781482179019405_4090_000009"
ln -s "$tmp/output/$embed_id" "$tmp/output/$dir_id"
if "$bin_dir/flw" "$tmp" "$dir_id" >/dev/null 2>&1; then
    echo "flw read a symlinked job directory" >&2; exit 1
fi

# A symlinked state directory is not a job location either.
linked_ws="$tmp/linked-state-ws"
state_id="00001781482179019406_4090_000010"
mkdir -p "$linked_ws/real-output/$state_id" "$linked_ws/input/ready"
printf 'hidden\n' > "$linked_ws/real-output/$state_id/result.txt"
printf '{"submitted_at":"t","mode":"text"}\n' > "$linked_ws/real-output/$state_id/meta.json"
ln -s real-output "$linked_ws/output"
if "$bin_dir/flw" "$linked_ws" "$state_id" >/dev/null 2>&1; then
    echo "flw read a job through a symlinked state directory" >&2; exit 1
fi
counts="$("$bin_dir/flw" "$linked_ws" --json)"
case "$counts" in
    *'"done":0'*) ;;
    *) echo "symlinked state directory counted as done: $counts" >&2; exit 1 ;;
esac

# ── flw sets: --tag selection, NDJSON, --children ────────────────────────
tag_a="00001781482179019400_4090_000004"
tag_b="00001781482179019401_4090_000005"
child="00001781482179019402_4090_000006"
child_empty="00001781482179019403_4090_000007"
mkdir -p "$tmp/output/$tag_a" "$tmp/output/$tag_b" "$tmp/failed/$child" "$tmp/failed/$child_empty"
printf 'alpha\n' > "$tmp/output/$tag_a/result.txt"
printf '{\n  "submitted_at": "t",\n  "mode": "text",\n  "tags": ["night"]\n}\n' > "$tmp/output/$tag_a/meta.json"
printf 'beta\n' > "$tmp/output/$tag_b/result.txt"
printf '{\n  "submitted_at": "t",\n  "mode": "text",\n  "tags": ["night", "extra"]\n}\n' > "$tmp/output/$tag_b/meta.json"
printf 'boom\n' > "$tmp/failed/$child/error.txt"
printf '{"answer":"first"\n' > "$tmp/failed/$child/response.txt"
printf '{\n  "submitted_at": "t",\n  "mode": "text",\n  "parent": "%s"\n}\n' "$tag_a" > "$tmp/failed/$child/meta.json"
printf 'boom-empty' > "$tmp/failed/$child_empty/error.txt"
touch "$tmp/failed/$child_empty/response.txt"
printf '{\n  "submitted_at": "t",\n  "mode": "text",\n  "parent": "%s"\n}\n' "$tag_a" > "$tmp/failed/$child_empty/meta.json"

# plain mode: ids one per line, both tagged jobs, nothing else
ids="$("$bin_dir/flw" "$tmp" --tag night)"
[ "$(printf '%s\n' "$ids" | wc -l | tr -d ' ')" = "2" ] || { echo "tag selection wrong count: $ids" >&2; exit 1; }
case "$ids" in *"$tag_a"*"$tag_b"*) ;; *) echo "tag ids wrong/order: $ids" >&2; exit 1 ;; esac

# NDJSON: one object per line, artifact fields present
nd="$("$bin_dir/flw" "$tmp" --tag night --json)"
[ "$(printf '%s\n' "$nd" | wc -l | tr -d ' ')" = "2" ] || { echo "ndjson wrong line count" >&2; exit 1; }
case "$nd" in *'"artifact_kind":"result"'*'"result":"alpha'*) ;; *) echo "ndjson missing artifact/result: $nd" >&2; exit 1 ;; esac

# children selection finds the failed child with its error, and the JSON
# collect exit code reports the set's failure (exit 1)
kids_rc=0
kids="$("$bin_dir/flw" "$tmp" --children "$tag_a" --json)" || kids_rc=$?
case "$kids" in *"$child"*'"status":"failed"'*'"error":"boom'*) ;; *) echo "children selection broken: $kids" >&2; exit 1 ;; esac
case "$kids" in *'"partial":"{\"answer\":\"first\"'* ) ;; *) echo "children selection missing partial payload: $kids" >&2; exit 1 ;; esac
[ "$kids_rc" -eq 1 ] || { echo "json collect of failed set should exit 1, got $kids_rc" >&2; exit 1; }

empty_rc=0
empty_kids="$("$bin_dir/flw" "$tmp" --children "$tag_a" --json)" || empty_rc=$?
case "$empty_kids" in *"$child_empty"*'"status":"failed"'*'"error":"boom-empty'*'"partial":""'*) ;; *) echo "children selection missing empty partial payload: $empty_kids" >&2; exit 1 ;; esac
[ "$empty_rc" -eq 1 ] || { echo "json collect of empty failed set should exit 1, got $empty_rc" >&2; exit 1; }

# scoped -W on an already-finished set returns immediately; failed child = exit 1
if "$bin_dir/flw" "$tmp" -W --children "$tag_a"; then
    echo "-W --children with a failed child should exit 1" >&2; exit 1
fi
barrier_output="$("$bin_dir/flw" "$tmp" -W --tag night --json)" || {
    echo "-W --tag with all-done set should exit 0" >&2; exit 1;
}
[ -z "$barrier_output" ] || {
    echo "tag barrier should not print selected results: $barrier_output" >&2; exit 1;
}

# Caller IDs reuse the original input, including after terminal failure.
stable_ws="$tmp/stable"
[ "$("$bin_dir/wrk" "$stable_ws" "original" --id extract-one)" = extract-one ]
[ "$("$bin_dir/wrk" "$stable_ws" "replacement" --id extract-one)" = extract-one ]
[ "$(cat "$stable_ws/input/ready/extract-one/prompt.txt")" = original ]
mv "$stable_ws/input/ready/extract-one" "$stable_ws/failed/"
printf 'test failure\n' > "$stable_ws/failed/extract-one/error.txt"
[ "$("$bin_dir/wrk" "$stable_ws" "retry" --id extract-one)" = extract-one ]
[ ! -e "$stable_ws/input/ready/extract-one" ]
[ "$(cat "$stable_ws/failed/extract-one/prompt.txt")" = original ]
if "$bin_dir/wrk" "$stable_ws" "invalid" --id ../escape >/dev/null 2>&1; then
    echo "wrk accepted a path as a caller ID" >&2; exit 1
fi

# Reference submissions do not copy audio; kept inputs survive ordinary cleanup.
[ ! -d "$audio_dir/audio" ]
case "$(cat "$audio_dir/meta.json")" in
    *'"input_paths"'*'memo.wav'*) ;;
    *) echo "reference input path missing" >&2; exit 1 ;;
esac
kept_id="$("$bin_dir/wrk" "$audio_ws" -a "$dummy_wav" --keep-files)"
kept_dir="$audio_ws/output/$kept_id"
mv "$audio_ws/input/ready/$kept_id" "$kept_dir"
printf 'transcribed\n' > "$kept_dir/transcript.txt"
[ -f "$kept_dir/audio/audio_000000.wav" ]
"$bin_dir/nrvnad" clean "$audio_ws" --include-kept --json >/dev/null
[ -f "$kept_dir/audio/audio_000000.wav" ]
"$bin_dir/nrvnad" clean "$audio_ws" --apply --json >/dev/null
[ -f "$kept_dir/audio/audio_000000.wav" ]
"$bin_dir/nrvnad" clean "$audio_ws" --apply --include-kept --json >/dev/null
[ ! -e "$kept_dir/audio" ]
[ -f "$kept_dir/meta.json" ]
[ "$(cat "$kept_dir/transcript.txt")" = transcribed ]
[ -f "$dummy_wav" ]

# Structured output rejects schema rules a grammar cannot enforce (#3).
printf '{"type":"integer","minimum":1,"maximum":5}' > "$tmp/bounded.schema.json"
if "$bin_dir/wrk" "$tmp/schema-ws" "pick a number" --json-schema "$tmp/bounded.schema.json" \
        >/dev/null 2>"$tmp/schema.err"; then
    echo "wrk accepted an unenforceable numeric-bound schema" >&2; exit 1
fi
grep -q "cannot be enforced" "$tmp/schema.err"

# An oversize prompt stays visible to counts; the daemon fails it, never hides
# it. A lower daemon limit used to strand such a job in ready/ forever (#4).
big_ws="$tmp/oversize"
big_id="$("$bin_dir/wrk" "$big_ws" "abcdefghij")"
queued="$(NRVNA_MAX_PROMPT_SIZE=3 "$bin_dir/flw" "$big_ws" --json)"
case "$queued" in
    *'"queued":1'*) ;;
    *) echo "oversize job hidden from counts: $queued" >&2; exit 1 ;;
esac
[ -d "$big_ws/input/ready/$big_id" ]

echo "primitive-contract: all checks passed"
