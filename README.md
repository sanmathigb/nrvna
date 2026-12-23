# nrvna

[![CI](https://github.com/sanmathigb/nrvna/actions/workflows/build.yml/badge.svg)](https://github.com/sanmathigb/nrvna/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)
[![Built on llama.cpp](https://img.shields.io/badge/built%20on-llama.cpp-orange.svg)](https://github.com/ggml-org/llama.cpp/tree/7778de0c3fe4c4b05857d0abaad6195e470b6515)

Submit local inference work without waiting for the model.

nrvna separates prompt submission from inference. `wrk` saves work without
waiting for a model. `nrvnad` processes that work. `flw` reads status and results.
This separation makes the work asynchronous.

| Command | Purpose |
| --- | --- |
| `wrk` | Save a job in a workspace and return its ID. |
| `nrvnad` | Load a local model and process jobs from that workspace. |
| `flw` | Read job status and saved results. |

Run each command on its own, like a Unix utility. They share files in a
workspace directory. Jobs and results remain after the commands exit.
Each job starts with fresh context.

Keep a daemon running to process incoming jobs, or use `--drain` to process
the queue and exit. Submission works in either mode, or without a daemon.

**Experimental developer preview.** nrvna runs on macOS and Linux, and it is not
production-ready. The primitives are small and the design is settled, but it is
lightly exercised. It needs more users, more machines, more models, more use
cases, and far more jobs actually run. Try it, report what breaks, and check its
output before you rely on it.

If you will run the commands yourself, skip to [Install](#install). The next
section is for handing the work to an agent.

## Give it to your agent

Paste [AGENTS.md](AGENTS.md) into your Codex, Claude, or other shell-capable
agent, make sure you have a model for your hardware and task, and you are good
to go. The guide covers installation, model setup, first jobs, and application
design.

```text
Read the attached nrvna AGENTS.md. Install nrvna if needed.
Continue with the guide shipped with the installed release.
Use my local model: [path, or help me choose a compatible model].
Task: [describe the work or application].

Use independent durable jobs. Submit independent work before waiting.
First prove the setup with one text job that prints the exact output I name.
Validate results and report job IDs, artifact paths, and failures.
```

You can attach the file, paste its contents, or share its link. Shell access
and normal download permissions are needed. The guide does not grant extra permissions.
After installation, the default guide is `~/.local/share/nrvna/AGENTS.md`.
The installer prints its location for custom installations.

Agents can also use the optional [nrvna skill](skills/nrvna/SKILL.md).
Applications use the same commands and durable file contract.

## Install

Install the prebuilt commands for macOS Apple Silicon, macOS Intel, or Linux
x86-64:

```sh
curl -fsSL https://github.com/sanmathigb/nrvna/raw/main/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"
```

The installer downloads the latest published release. Use the guides installed
with those commands. Docs on `main` can describe newer commands. Check `--help`
before using a command.

The installer does not download a model. Follow [Install](INSTALL.md) to choose
a model or build from source. For a first model, use one instruction-tuned text
model at `Q4_K_M` quantization in the 3B to 4B parameter range: about 2 to 3 GB
on disk, and 8 GB of memory is enough on the CPU. See [a first
model](INSTALL.md#a-first-model).

The `PATH` change applies to this terminal. Add it to your shell startup file
for future terminals.

## Use the three commands

```sh
wrk <workspace> "<prompt>"      # save a job, print its ID (no model needed)
nrvnad <workspace> <model>      # process the workspace (--drain exits when idle)
flw <workspace> <job>           # read status and result
```

That is the whole interface: submit, process, read. A job is a directory in the
workspace, so it waits there until a model runs it.

Run a text job with a compatible local model:

```sh
job=$(wrk ./ws "Reply with exactly: ready")
nrvnad ./ws ./models/text-model.gguf --drain
flw ./ws "$job"
```

`flw` prints the saved result for a finished job, here `ready`. Add `--json` to
read the job ID, status, and artifact path.

The work type is a flag on `wrk`:

| Flag | Work | Result |
| --- | --- | --- |
| *(prompt only)* | text | `result.txt` |
| `--image <file>` | vision | `result.txt` |
| `--audio <file>` | transcription | `transcript.txt` |
| `--tts` | speech | `audio.wav` |
| `--embed` | embedding, for search | `embedding.json` |

Vision needs an image, a compatible vision model, and its matching projector:

```sh
job=$(wrk ./ws "Describe this image." --image photo.jpg)
nrvnad ./ws ./models/vision-model.gguf --mmproj ./models/mmproj.gguf --drain
flw ./ws "$job"
```

Speech generation needs a model that supports it, and one extra file: a vocoder
or a projector. It runs on the CPU in this release.

Submit one job or a thousand. Each result is a durable file. Stop if submission
or inference fails, and check model output against its source before you use it.

### If this happens

| What you see | What to do |
| --- | --- |
| A job stays queued | No daemon is running. Start `nrvnad`, or pass `--drain`. |
| `nrvnad` stops at startup | A daemon already owns that workspace. `nrvnad status` reports it. Use that daemon or stop it. |
| A job has no answer | The job is in `failed/` with `error.txt`. `flw --json` reports the state and the artifact path. |
| The answer is wrong or cut short | Read `response.txt` for partial text. Give one small question per job. When the answer is cut short, raise `NRVNA_PREDICT`, or `NRVNA_MAX_CTX` when the context limit is the cause. |

These cover a first run. For model setup, see [Install](INSTALL.md). For
settings, see [Configuration](CONFIGURATION.md).

## How it's used

Pick a mode for the work:

- **Drain** - run a batch and exit. Best for bounded jobs, swapping models, and
  tight hardware. `nrvnad ./ws model.gguf --drain`
- **Service** - keep a model loaded for repeated, low-latency work.
  `nrvnad ./ws model.gguf`. Submit from any terminal, a script, or your phone
  over Tailscale. nrvna exposes no port, so the only remote path is your own SSH.

Because it is CLI commands over a file contract, anything that runs a command or
reads a file can build on it, in any language, with no SDK or network API. The
commands and workspace files are the integration API:

- **Apps** - wrap the commands in a product. The app owns the experience; nrvna
  owns the work. Photosynth is one: a macOS app that keeps OCR and vision
  results in nrvna workspaces. The earlier `imgsrch` and `bckbrnr` apps now
  live outside this repository.
- **Workflows and recipes** - a script, a cron job, or a Makefile that composes
  `wrk`, `nrvnad`, and `flw` into a repeatable pipeline.
- **Agents** - hand an agent [AGENTS.md](AGENTS.md); it uses the commands directly.

This repository ships the primitives. Apps built on nrvna ship in their own
projects, and anyone can build one on the same three commands. No app is
required to use nrvna.

See [composition examples](ADVANCED.md), [work types](docs/how-it-works.md#work-types),
and [model settings](INSTALL.md#use-model-specific-settings).

## What nrvna is not

These limits keep the description accurate.

- **Not a server.** There is no port and no HTTP API. The caller starts a
  process and reads a file.
- **Not a queue product.** nrvna does not set priority, order jobs, or apply a
  configured queue limit. Storage capacity is still a physical limit. It does
  not retry a job that failed. A job left in `processing/` after a process
  crash is different: a new daemon recovers it and runs it again. The caller
  decides what to do with a failure, using files and commands.
- **Not a cache.** A job ID is a name, not a content hash of the input. Two
  callers that want one result from one input must agree on the ID.
- **Not a context store.** Each job starts fresh. A recovered job starts again
  from the start.
- **Not the only tool of this kind.** Other tools overlap. LocalAI and vLLM
  serve local models without a chat client. Task Spooler queues shell work
  without a server. Compare them by the interface: nrvna is three commands over
  a job directory.

## The contract

```text
input/ready/ → processing/ → output/
                         └→ failed/
```

The workspace holds job state and results. Text, embeddings, transcripts, and
generated audio remain files under `output/<job-id>/`. After a process crash, a
new daemon can recover abandoned work. A recovered job starts again; token
generation does not resume. Execution is at least once, with a recovery ceiling.

Use a separate workspace for each model role. Put prior results in the next
prompt when needed. `--parent` records lineage; it does not pass context or
control execution order.

The caller owns model selection, document extraction, workflow order, retries,
and result validation. nrvna provides independent durable inference jobs.

## Why

Prompt submission should not depend on inference. Work should remain available
when the caller exits or the model stops. Files provide that shared record.

- [Asynchronous. Inference. Primitives.](https://sanmathigb.com/asynchronous-inference-primitives/)
- [GAI before AGI?](https://sanmathigb.com/generallyavailableintelligence/)

## Reference

[Documentation](docs/README.md) · [Agent guide](AGENTS.md) ·
[Configuration](CONFIGURATION.md) · [Architecture](ARCHITECTURE.md) ·
[Domain language](CONTEXT.md) · [Changelog](CHANGELOG.md) · [Contributing](CONTRIBUTING.md) ·
[Security](SECURITY.md)

Built with C++17 and llama.cpp. MIT licensed. Model licenses remain
model-specific.
