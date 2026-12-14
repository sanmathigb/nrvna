# Benchmark: caption a folder of photos

Goal: measure one real batch job two ways before any announcement: nrvna, and a
script around `llama-server`. Kill both halfway. Compare finished jobs, time,
memory, and glue code.

State: nrvna arm measured on a small batch. The `llama-server` arm cannot run in
this environment yet. No 500-image run has been done.

## Done

- Machine: Intel Core i7-7920HQ, 16 GB, 8 cores, macOS x86_64, CPU inference only.
- Vision works through nrvna on the CPU: 512x512 photo, one tile, 64 tokens, one
  worker, `NRVNA_GPU_LAYERS=0 NRVNA_MAX_CTX=2048 NRVNA_PREDICT=64`.
  Result: encode 34.0 s, decode 8.0 s, job 46.1 s. Caption was correct.
- Peak resident memory for that run: 650 MB, from `/usr/bin/time -l`.
- A 1024x768 photo splits into four slices and takes more than 4 minutes, so
  image size decides the batch cost.
- Crash test with five queued vision jobs, `kill -9` at 100 s:
  two in `output/`, one orphaned in `processing/`, two still in `input/ready/`.
  The next `nrvnad --drain` printed `Recovered 1 orphaned job(s)`, finished the
  three remaining jobs in 145 s, and left five in `output/` and none in `failed/`.
  The two earlier results kept their original mtimes, so they were not recomputed.
  The recovered job reports `recovery_attempts: 1`.

## In progress

Nothing. The `llama-server` arm is blocked on the environment.

## Learned

- Metal is broken in this checkout: `GGML_ASSERT(buf_src) failed` at
  `ggml-metal-device.m:2403`, raised from `mtmd_init_from_file`. It aborts for
  every model, and upstream `llama-mtmd-cli` aborts the same way, so the fault is
  in the vendored backend, not in nrvna. All numbers above are CPU only.
- `third_party/llama.cpp/build/bin/llama-server` cannot start: it wants
  `libllama-common.0.dylib` through an rpath that still points at
  `/Users/sanmathi.bharamgouda/ws/nrvna-ai/third_party/llama.cpp/build/bin`, a
  checkout that no longer exists. That tree also holds dylibs from four ggml
  versions. Only `build-srv/bin/llama-server` runs, and it reports 0.4.1-dev.
- Default settings are expensive on this hardware: one one-sentence text job with
  `Qwen 3.5 4B` took 261.9 s, because thinking is on, `n_predict` is 2048, and the
  model declares 262144 context. Swap reached 7.0 GB of 8.0 GB.
- A 500-photo run at 46 s per photo is about 6.4 hours per arm, which fits one
  night but not one session.
- Memory cannot separate the arms: both load the same llama.cpp model. Any
  difference is file bookkeeping, not inference.
- A naive `llama-server` loop that writes JSONL as it goes keeps its finished
  lines, so it does not lose everything on a kill. What it lacks is a rule for
  which line to redo and which to trust.

## Open questions

- Rebuild `llama-server` from the submodule, or compare against a script that
  calls `llama-mtmd-cli` per photo? The second needs no server and is closer to a
  fair glue-code comparison.
- Report the Metal abort to llama.cpp? It reproduces with the upstream tool.
- Is `image_max_tokens` or a smaller slice count worth setting for batch work?

## Next step

Fix or build a working server binary, then repeat the five-job crash test on the
other arm with the same photo and the same flags. Only then decide the README
line, and write it with the machine, the per-photo time, and the kill result.
