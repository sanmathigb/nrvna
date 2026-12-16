# Benchmark: caption a folder of photos

Goal: measure one real batch job two ways before any announcement: nrvna, and a
script around `llama-server`. Kill both halfway. Compare finished jobs, time,
memory, and glue code.

State: both arms measured on the same machine with the same model, photos, prompt,
and kill test. The first comparison used different CPU build flags for the two
arms; a native nrvna build matched the server's speed. No 500-image run has been
done. Nothing is pushed.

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
- The first comparison showed the server arm about 4x faster than nrvna for a
  fresh photo (10-11 s against 44-45 s). The cause was the build flags, not
  nrvna's pipeline. The local `build/` directory was configured with
  `-DGGML_NATIVE=OFF`, as CI does for portable release binaries, while
  `~/ws/llama.cpp/build` used the default `GGML_NATIVE=ON` (`-march=native`,
  AVX2/FMA). With a native nrvna build (`build-native`, same flags otherwise),
  image encoding fell from 42.7 s to 9.1-10.4 s, job duration fell from 44.0 s
  to 10.5-11.8 s, and user CPU fell from 310 s to 74-79 s. The server request
  was 10.2-10.7 s with 52-53 s user CPU at 4 threads, and 10.4-12.4 s with
  84-94 s user CPU at 8 threads. Batch size made no difference: the server with
  `-b 276 -ub 276` took 10.6-12.3 s. With equal build flags, nrvna and
  llama-server have the same CPU speed within measurement noise. nrvna used 8
  threads where the server default used 4, which raises CPU time but not wall
  time.
- Memory is close: nrvna 2.01 GB, server 2.16 GB peak RSS. Memory does not
  separate the arms in any practical way.
- The server's prompt cache makes repeated identical photos look much cheaper
  than they are. A real folder of different photos costs about 11 s per photo
  on this CPU, about 1.5 h for 500 photos. nrvna at 45 s per photo is about
  6.3 h for 500.
- 500 distinct photos cannot be tested in one session. A scaled test needs many
  distinct images of the same size.

## Objective checks

Run with the native `build-native` nrvna binaries, the same model and image,
and fresh `/tmp` workspaces.

| Check | nrvna | llama-server script |
| --- | --- | --- |
| Submit 5 jobs with no model or server | 5/5 accepted, 5 in `input/ready/`, 0 model files in workspace | 0/5, health returned HTTP 000 (connection refused) |
| Failure isolation: 4 valid images and 1 invalid image | 4 in `output/` with results, 1 in `failed/` with `error.txt` ("Failed to load image(s)"), `--drain` exit 1, 0 stray temp files | 4 in `out/` with results, 1 empty `bad.txt.tmp` (0 bytes), no failure record, script exit 0, Python traceback on stderr |
| Stray files after `kill -9` mid-job | state: 1 output, 1 processing, 3 ready; 0 stray temp files; restart recovered 1 orphan (`recovery_attempts: 1`) and finished 5/5 | state: 0 output, 1 `out/0001.txt.tmp`; rerun finished 5/5 and removed the `.tmp`; the bad-image case also left `bad.txt.tmp` |
| Listening network sockets while running | 0 TCP listeners, 0 inet sockets (`lsof`) | 1 TCP listener on 127.0.0.1:8081 |
| Glue code lines | 0 (three commands) | 13 code lines (15 total) for `caption.sh`; 158 code lines (189 total) for `caption-parity.py` |

`caption-parity.py` reaches parity on the measured points: submit without a
server (3/3), kill mid-job, orphan recovery with `recovery_attempts: 1`, retry
ceiling, `error.txt`, tags, and atomic output. In its test run it finished 2
valid jobs, failed 1 invalid job with `HTTP Error 400`, exited 1, and left 0
`.tmp` files. The line count is one implementation in Python; treat it as an
effort proxy, not a bound. `wrk` rejected a missing image path at submission
(exit 1); a corrupt image file was accepted and failed at processing.

## Verdict against the original test

The test came from a review prompt: run one local batch two ways, kill both
halfway, and compare how many jobs finish without intervention, total time and
peak memory, and glue code. If nrvna wins on any of them, that number becomes the
first line of the README.

- **Jobs finished after a kill:** equal. Both arms finished 5 of 5 after one
  operator restart. nrvna recovered the orphaned job (the job reports
  `recovery_attempts: 1`). The server script skipped the three finished files,
  redid the in-flight photo, and left one empty `.tmp` file from the killed curl.
  No numeric win.
- **Total time and peak memory:** equal within noise with matched native builds:
  10.5-11.8 s against 10.2-12.4 s per fresh photo, 2.01 GB against 2.16 GB peak
  RSS. The earlier 4x gap came from mismatched build flags. No numeric win.
- **Glue code:** nrvna wins on this point. The server arm needed a 13-line shell
  loop plus server start and restart. The nrvna arm used three commands and a
  workspace directory. This is a qualitative difference, not a benchmark number.

The prompt's condition for a numeric README headline is not met. No measured
number separates nrvna from a script around a server. The README stays without
benchmark numbers. The claim is built-in durable job state, orphan recovery, and
failure folders with three commands, against a script and a server the operator
writes and restarts.

## Footprint checks

Run on the same machine with the native `build-native` nrvna binaries,
`~/ws/llama.cpp/build/bin/llama-server`, and the installed Ollama app. First job
prompt: "Reply with one word only: yes". nrvna and llama-server used
`models/smollm2-1.7b.gguf`; Ollama used the installed `llama3.2:latest` model
(blob 1,925.8 MiB).

| Check | nrvna | llama-server | Ollama |
| --- | --- | --- | --- |
| Install payload, no model | 31.6 MiB for 3 binaries (`wrk` 12.9 MiB, `nrvnad` 18.4 MiB, `flw` 0.3 MiB) | 27.4 MiB for `llama-server` and 9 shared libraries | 117 MiB app bundle; `ollama` binary 58.6 MiB |
| Worker processes during one job | 1 (`nrvnad`), 0 child processes | 1 (`llama-server`), 0 child processes | 2 (`ollama serve` plus an `ollama runner` child) |
| Processes idle after the job | 1 while the daemon runs; 0 after `nrvnad stop` | 1 while the server runs; 0 after stop | 2 while the model stays loaded; 1 after `ollama stop` (the model stays loaded for 5 minutes by default) |
| Listening TCP sockets during one job | 0; `nrvnad` opened no TCP socket in the sample window | 1 (`127.0.0.1:8084`, set with `--port`; default 8080) plus 1 accepted client connection | 2: `ollama serve` listens on `127.0.0.1:11434` and the runner listens on an ephemeral loopback port (`127.0.0.1:65208` in this run, `127.0.0.1:65050` in the earlier run); serve also opens an internal loopback connection to the runner |
| Config files to author before the first job | 0; a workspace path and the prompt are enough | 0; the server start used 7 flags | 0; the model is pulled by name into `~/.ollama/models` |
| Files created outside the workspace | 0 | 0 | `~/.ollama`: 42 files total, including `id_ed25519` key pair, `history`, 12 log files, and 27 model files (8.8 GB) |
| Disk writes during the job | 3 files inside the workspace job directory (`meta.json`, `prompt.txt`, `result.txt`) | 0 | appends to `~/.ollama/logs/server.log` (16,785 to 31,442 bytes); the file count stayed at 42 |
| Workspace files after the first job and stop | 4: `output/<id>/` holds `meta.json`, `prompt.txt`, and `result.txt`; `.nrvnad.lock` remains. While the daemon runs, `.nrvnad.info` (135 B), `.nrvnad.lock`, `.nrvnad.pid`, and `.nrvnad.ready` also exist. | none | none |

The client process (`flw -w` or `curl`) adds one process while it waits and is
not counted above.

Sockets were sampled at 50 ms intervals with `lsof -nP -a -p <pid> -i`
during the same prompt. The Ollama tray app (`Ollama --fast-startup`) also
held `127.0.0.1:64970` before and during the job; it is a pre-existing UI
process, separate from `ollama serve` and the runner. The nrvna sample forced
CPU with `NRVNA_GPU_LAYERS=0` because auto-fit selected Metal and aborted in
`ggml_metal_buffer_set_tensor` on this host. The Ollama model was unloaded
with `ollama stop` after the measurement.

- nrvna's payload is close to llama-server's because `nrvnad` contains the
  llama.cpp runtime. The size claim is the architecture, not the archive:
  three binaries with no config file, no key pair, no model registry, and no
  background service that stays after the work ends.
- Ollama's bundle is 3.7 times the nrvna triple, and its serving path uses two
  processes with a separate runner child. The runner started with
  `--port 65050`.
- `~/ws/llama.cpp/build/bin` also holds old library versions and other tools;
  only the files named by `otool -L` for `llama-server` were counted.

## Open questions

- CI release binaries use `GGML_NATIVE=OFF` and are about 4x slower on CPU than
  a native source build on this machine. Runtime CPU dispatch through
  `GGML_CPU_ALL_VARIANTS` requires `GGML_BACKEND_DL` and `BUILD_SHARED_LIBS`,
  which changes the static single-file packaging. Decide whether that trade is
  worth it or keep source builds as the fast path.
- Do the timings hold with distinct photos and a larger batch, say 20 images?

## Next step

No speed, memory, or recovery count claim is earned by this benchmark. If a
performance statement is ever made, it must name the build flags, because a
portable `GGML_NATIVE=OFF` binary is about 4x slower than a native build. If a
larger run is wanted, generate 20 distinct 512x512 photos and repeat both crash
tests.
