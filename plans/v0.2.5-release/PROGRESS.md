# v0.2.5 release

Goal: publish v0.2.5 from `main`. The changes since v0.2.4 are documentation
only, and the archives bundle the guides, so the shipped files differ.

State: version bump, changelog entry, and tag are local. Nothing is pushed, so no
release exists yet.

## Done

- Read the release path: `.github/workflows/build.yml` builds and tests on three
  platforms, packages `README.md`, `INSTALL.md`, `AGENTS.md`, `CONTEXT.md`,
  `ADVANCED.md`, `CONFIGURATION.md`, `ARCHITECTURE.md`, `llms.txt`,
  `CHANGELOG.md`, `SECURITY.md`, `CONTRIBUTING.md`, `LICENSE`, `install.sh`,
  `docs/`, and `skills/nrvna` into each archive, then smoke-tests the result.
  The `release` job runs only on a `v*` tag and uploads the archives and their
  checksums.
- Confirmed the reason for a patch release: `git diff --stat v0.2.4..main` shows
  documentation and `plans/` only, and the archives copy those files. This is the
  same case as the 0.2.3 documentation-only release.
- Confirmed no work is stranded: `harden/unsafe-file-opens` is 0 commits ahead of
  `main` and 12 behind. The 0.2.4 hardening is merged.
- Bumped `CMakeLists.txt` to `0.2.5`. It is the only version string in the tree;
  `install.sh` reads the latest release, so it needs no change.
- Added the `0.2.5` changelog entry.
- Rebuilt and checked: `build/wrk`, `build/flw`, and `build/nrvnad` print `0.2.5`,
  and `tests/docs-contract.sh build` passes.
- Ran `ctest --test-dir build` on the tree before the bump: 12 of 12 passed.

## In progress

Nothing. Two pushes are the remaining steps, and both need authorization.

## Learned

- `v0.2.4` is published with six assets: three archives and three checksums.
  Tags are annotated, named `v<version>`, and carry the message `nrvna v<version>`.
- The release job does not build the site and the site does not read the release.
  `gh-pages` and the tag move independently.
- `Mintlify Deployment` is red on `main` and was red before this work. It does not
  gate the build or release jobs, which report `success` and `skipped`.
- The archives ship `skills/nrvna`, so the skill guide is user-visible. A docs
  change is a shipped change.

## Open questions

- Push `main` and the tag, or hold the release for a code change as well?
- Push `gh-pages` in the same pass? That publishes the landing page, which is a
  separate decision from publishing a version.
- Bump to `0.3.0` if the next change alters the command interface?

## Next step

```bash
git push origin main
git push origin v0.2.5
```

Then read the workflow run for the tag, confirm the `release` job uploaded three
archives and three checksums, and check that both `--version` strings in the
archive report `0.2.5`.
