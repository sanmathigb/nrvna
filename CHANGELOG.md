# Changelog

## 0.2.5 (2026-12-22)

Documentation-only release. The binaries behave as in 0.2.4. This release
rebuilds the archives so the bundled guides match the repository.

- Rebuild the first-run path in `README.md`: install, one text job, and a table
  that starts from the symptom. The model guidance stays at the class level.
- State the fastest entry point in `README.md`: paste `AGENTS.md` into an agent,
  make sure you have a model for your hardware and task, and go.
- Name the owner of each contract decision, and state that `tests/` checks both
  headers.
- Keep each model requirement in one page. The speech-generation requirements
  move into `INSTALL.md`, and the duplicate copies go away.

Known limitation: the guides cannot show that model output is correct. Check
every required fact against the source before you rely on it.

## 0.2.4 (2026-12-08)

Harden job input and artifact handling. Update the guides and release archives
for the current primitives.

- Read referenced media through a bounded file descriptor. Fail when media
  changes or cannot be read safely.
- Refuse symlinked job artifacts when reading results. Preserve result bytes and
  write embeddings with full float precision.
- Fail jobs with missing or unreadable metadata instead of inventing defaults.
- Add `llms.txt` and the matching guides to release archives. Clarify setup,
  recovery, and the limits of the three-command interface.

Known limitation: real-model coverage remains limited across speech, vision,
hardware, and operating systems. Run the optional backend smoke check with
compatible local models before relying on a model and modality.

## 0.2.3 (2026-12-08)

Documentation-only release. The binaries behave as in 0.2.2. This release
rebuilds the archives so the bundled guides match the shipped commands.

- State what nrvna is not: no server, no queue product, no cache, no context
  store, and not the only tool of this kind. Compare tools by the interface.
- State who owns what. The caller chooses the model, orders and retries jobs,
  and validates results. `nrvnad` still resolves and loads the model.
- Define durable as a process crash. A power loss can lose files. Files are not
  encrypted.
- Repeat that `--parent` records lineage only, and that valid JSON passes a
  format check only.
- Name Photosynth as one app on nrvna, and state that no app is required.
- Add `tests/docs-contract.sh`. It fails when a guide names a flag that no
  command offers, or a workspace file that the contract does not declare.

Known limitation: the guides cannot show that a summary is correct. Check
model output against the source before you rely on it.

## 0.2.2

Updates the llama.cpp backend, so the binaries change from 0.2.1. Hardens job
completion, workspace file handling, and bounded image input.

- Update llama.cpp for Inkling 2 support. Parse its structured chat output so
  saved results contain answer text, not reasoning or control markers.
- Add `NRVNA_REASONING_EFFORT` for templates that accept that setting. An
  explicit value overrides `NRVNA_THINKING=0`.
- Fail jobs when generation reaches its token limit before the model signals
  completion. Preserve any partial response with the failure.
- Reject unsupported numeric JSON Schema bounds at submission. Fail invalid or
  oversized jobs visibly instead of leaving them out of the queue.
- Reject unsafe lifecycle and metadata files. Keep job status readable while
  recovery moves jobs back to the ready queue.
- Bound the number, file size, and total pixels of images in each job. Read and
  decode each image from the same checked file contents.
- Include model, projector, and vocoder file names in completion metadata and
  `flw --json`. Do not store their full paths.
- Reduce repeated history scans while waiting for tagged jobs.

Known limitation: real-model coverage remains limited across speech, vision,
hardware, and operating systems. Run the optional backend smoke check with
compatible local models before relying on a model and modality.

## 0.2.1 (2026-11-25)

Documentation-only release. The binaries are unchanged from 0.2.0. This release
rebuilds the archives so the bundled guides match the shipped commands.

- Remove the `--stt` flag from the README work-type table. The 0.2.0 binary
  already rejects `--stt`; use `--audio` for transcription.
- Stop suggesting a specific model. The guides tell the caller to bring a
  compatible GGUF, and examples use `./models/your-model.gguf`.
- Show the required `--mmproj` projector in the README vision example and list
  its prerequisites.
- Split the agent chaining example at retrieval, so the validation step comes
  before the next submission.
- State nrvna's limits directly: no token streaming, no response-time
  guarantee, no always-on endpoint, and no transactions. The caller owns those.
- Correct wording: a job is a directory, not a file. List `why.md` in the agent
  index. Remove the stale landing-page draft and unreferenced demo files.
- Known limitation: runtime coverage is still limited across models,
  modalities, and hardware. Validate speech, vision, TTS, GPU, and Linux paths
  on your own hardware.

## 0.2.0 (2026-11-23)

- Install matching agent and reference guides alongside the commands. Include
  referenced docs and the optional agent skill in release archives.
- Clarify release syntax differences, batch use, model setup, result validation,
  and application restart behavior in the agent guide.

- Update the llama.cpp submodule to v1.0.0. Use its memory-fit API for automatic
  GPU placement in text, vision, and transcription runs when supported. TTS
  models and vocoders remain CPU-only.
- Add `wrk --id` for caller-addressable, idempotent submissions. Repeated IDs
  return the existing job; callers use a new ID for retries.
- Reference image and audio inputs by path by default. Use `wrk --keep-files`
  to copy and retain them in the job. Add `nrvnad clean` to preview or remove
  copied attachments from terminal jobs.
- Breaking CLI change: remove the redundant `--stt` flag. Use `--audio` to
  submit a transcription job.
- Installed macOS executables search `../lib` for shared backend libraries.
- Breaking CLI change: start a daemon with `nrvnad <workspace> <model>`.
  Lifecycle commands remain unchanged.
- Experimental: support [Liquid AI LFM3-VL-2B GGUF](https://huggingface.co/LiquidAI/LFM3-VL-2B-GGUF)
  on the tested llama.cpp CPU build b11960 (`8642541b2`). Tested Q4_K_M weights
  and a Q8_0 projector. Use temperature 0.1, top-k 50, top-p 1.0, min-p 0,
  and repeat penalty 1.1. Pass `--mmproj` when the projector filename does not
  match the model filename. One full-resolution screenshot task completed, but this does
  not establish accuracy for all images or prompts. It took many minutes on
  CPU. nrvna's job interface does not support video or mixed audio and video
  jobs.
