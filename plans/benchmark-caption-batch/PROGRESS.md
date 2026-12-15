# Benchmark: caption a folder of photos

Goal: measure one real batch job two ways before any announcement: nrvna, and a
script around `llama-server`. Kill both halfway. Compare finished jobs, time,
memory, and glue code.

State: both arms measured on the same machine with the same model, photos, prompt,
and kill test. No 500-image run has been done. Nothing is pushed.

## Done

- Machine: Intel Core i7-7920HQ, 16 GB, 4 cores / 8 threads, macOS x86_64, CPU
  inference only (`NRVNA_GPU_LAYERS=0`).
- Model and projector: `LFM2.5 VL 1.6B GGUF.gguf` and
  `mmproj-LFM2.5-VL-1.6B-Q8_0.gguf`. The nrvna tree and `~/ws/llama.cpp` are the
  same llama.cpp commit, `7778de0c3`, both Release builds, both with Accelerate
  BLAS and Metal compiled in and OpenMP disabled.
- Photo: `small.jpg`, a 512x512 blue square and red oval on a light background.
  Prompt: "Describe the image in one short sentence." Five copies, one job each.
- nrvna arm: `wrk` then `nrvnad <ws> <model> --mmproj <mmproj> --drain` with
  `NRVNA_GPU_LAYERS=0 NRVNA_MAX_CTX=2048 NRVNA_PREDICT=64`.
  Fresh job: 43.3 s (`duration_s`), encode 33.1 s, decode 8.0 s, peak RSS
  2,013,499,392 bytes (2.01 GB) under `/usr/bin/time -l`. Caption was correct.
  The earlier 650 MB figure in this file was wrong and is withdrawn.
- nrvna crash test, five jobs, `kill -9` at 100 s:
  two in `output/`, one orphaned in `processing/`, two in `input/ready/`.
  The next `--drain` printed `Recovered 1 orphaned job(s)`, finished the three
  remaining jobs in 145 s, left five in `output/` and none in `failed/`. Earlier
  results kept their mtimes. The recovered job reports `recovery_attempts: 1`.
- `llama-server` arm: `build/bin/llama-server` from `~/ws/llama.cpp` (version
  1.0.0-dev, build 12647, commit 7778de0c3) with
  `-ngl 0 -dev none --no-mmproj-offload -c 2048 -n 64 --no-webui`.
  On CPU, `-ngl 0` alone still loads the projector on Metal and hits
  `GGML_ASSERT(buf_src) failed` at `ggml-metal-device.m:2403`; adding
  `-dev none --no-mmproj-offload` avoids it. Server start to health is 4 s.
- Server fresh photo: 11 s (first request, prompt eval 12.3 s, decode 1.1 s).
  Later copies of the same photo take 1-2 s each because the server reuses the
  cached prompt (`f_sim_best = 1.000`). Distinct photos would pay the full 11 s.
- Server peak RSS: 2,165,161,984 bytes with default `-np 4`, and
  2,159,226,880 bytes with `-np 1`, under `/usr/bin/time -l`. The four-slot
  default is not the cause of the difference.
- Server crash test with the same script (`plans/benchmark-caption-batch/caption.sh`),
  `kill -9` on script and server 13 s after the script starts:
  three in `out/`, one empty `0004.txt.tmp` left by the killed curl, one not
  started. Restarting the server (4 s) and rerunning the script skipped the three
  finished files, redid `0004` in 12 s and did `0005` in 1 s, and left five in
  `out/`. Total wall time from first start to finish, including the second server
  start, was 31 s. Caption text was correct.
- Glue code: the server arm needed a 13-line shell loop
  (`plans/benchmark-caption-batch/caption.sh`) that builds the JSON request,
  posts it with curl, parses the response with python3, writes to a temp file,
  renames it, and skips photos that already have output. It also needs the operator
  to start and restart the server. The nrvna arm used three commands and a
  workspace directory.

## In progress

Nothing.

## Learned

- Crash preservation is not unique to nrvna. A script that writes one file per
  photo atomically and skips existing files keeps finished work across a kill.
  The in-flight photo is lost and redone in both arms. What nrvna provides is the
  rule, the state folders, the orphan recovery, and the failure folder without
  writing or maintaining that glue.
- Both arms need someone to restart the process after a kill: `nrvnad --drain`
  or the server plus the script. Neither auto-restarts the other.
- On this machine the server arm was about 4x faster than nrvna for a fresh
  photo (11 s vs 45 s) even though both link the same llama.cpp commit. User CPU
  was 75 s for the server run and 309 s for the nrvna run. The cause is not
  known. Candidates are nrvna's 8 vision threads against the server's 4, and
  nrvna's larger default batch/ubatch (2048 against the server's defaults).
- Memory is close: nrvna 2.01 GB, server 2.16 GB peak RSS. Memory does not
  separate the arms in any practical way.
- The server's prompt cache makes repeated identical photos look much cheaper
  than they are. A real folder of different photos costs about 11 s per photo
  on this CPU, about 1.5 h for 500 photos. nrvna at 45 s per photo is about
  6.3 h for 500.
- 500 distinct photos cannot be tested in one session. A scaled test needs many
  distinct images of the same size.

## Open questions

- Why does nrvna take about 4x the CPU per photo with the same llama.cpp commit?
  Test `NRVNA_BATCH`/`NRVNA_UBATCH` smaller, and compare vision thread count.
- Does the gap hold with distinct photos and a larger batch of, say, 20 images?
- Should the README claim mention time at all, or only the workspace state and
  recovery behavior?

## Next step

Decide the launch wording from these numbers. Do not claim a speed or memory win
for nrvna on CPU. The honest difference is built-in job state and recovery with
three commands, against a script and a long-running server you write and restart
yourself. If a larger run is wanted, generate 20 distinct 512x512 photos and
repeat both crash tests.
