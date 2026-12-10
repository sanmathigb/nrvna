# Contributing

Small, focused changes are easiest to review. Open an issue before large
changes to the job contract or public command interface.

## Read the contract first

Two headers define behavior. Treat them as authoritative:

- `include/nrvna/contract.hpp`: workspace and file names, and their limits.
- `include/nrvna/lifecycle.hpp`: job states and the moves allowed between them.

```text
input/ready/ → processing/ → output/
                         └→ failed/
```

Read [ARCHITECTURE.md](ARCHITECTURE.md) for ownership of each stage, and
[AGENTS.md](AGENTS.md) for the rules that apply to a change. The scripts and
sources under `tests/` check the contract, file safety, recovery, and the guides.

## Build and check

Build the source tree and run the contract tests:

```sh
cmake -S . -B build
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

Keep command output machine-readable. Send diagnostics to stderr. Update the
README or reference docs when a change affects user behavior, and write those
docs in Simplified Technical English.

Do not include model files, workspaces, local indexes, or generated media in a
pull request. Do not edit `third_party/llama.cpp` without reviewing the upstream
change and updating the submodule pointer deliberately.
