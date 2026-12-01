#!/usr/bin/env bash
# Opt-in regression with a local text model. No downloads.
set -euo pipefail
python3 - "${1:?usage: generation-limit.sh <bin-dir> <text-model>}" "${2:?text model required}" <<'PY'
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

bin_dir = Path(sys.argv[1]).resolve()
model = Path(sys.argv[2]).resolve()
root = Path(tempfile.mkdtemp(prefix="nrvna-generation-limit-"))
print(f"Regression artifacts: {root}", flush=True)
answer = "one two three four five six seven eight nine ten"
grammar = root / "count.gbnf"
grammar.write_text('root ::= "' + answer + '"\n')
template = root / "plain.jinja"
template.write_text("{{ messages[0]['content'] }}\n")
env = dict(os.environ, NRVNA_GPU_LAYERS="0", NRVNA_MAX_CTX="512",
           NRVNA_TEMP="0", NRVNA_CHAT_TEMPLATE_FILE=str(template))

for name, budget in [("limited", 4), ("complete", 64)]:
    ws = root / name
    job = subprocess.check_output(
        [str(bin_dir / "wrk"), str(ws), "Write one through ten in words.",
         "--grammar", str(grammar)], text=True).strip()
    with (root / f"{name}.log").open("w") as log:
        drain = subprocess.run(
            [str(bin_dir / "nrvnad"), str(ws), str(model), "--drain"],
            env=dict(env, NRVNA_PREDICT=str(budget)), stdout=log, stderr=log)
    result = subprocess.run([str(bin_dir / "flw"), str(ws), job, "--json"],
                            capture_output=True, text=True)
    record = json.loads(result.stdout)
    if name == "limited":
        assert drain.returncode == result.returncode == 1, record
        assert record["status"] == "failed", record
        assert "generation limit" in record["error"].lower(), record
        partial = record["partial"]
        assert partial and partial != answer and answer.startswith(partial), record
        assert (ws / "failed" / job / "response.txt").read_text() == partial
        assert "response.txt" in record["artifacts"], record
        assert not (ws / "output" / job).exists()
    else:
        assert drain.returncode == result.returncode == 0, record
        assert record["status"] == "done" and record["result"] == answer, record

print("Generation limit and natural completion checks passed.")
PY
