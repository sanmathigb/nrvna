# Landing page refresh

Goal: keep https://sanmathigb.github.io/nrvna/ true to the v0.2.4 primitives.
Resume from this file and `git log`, not from a fresh analysis.

State: rebuilt and committed on `gh-pages` as `1fca093`, and the progress-file
convention is documented on `main` as `c78e731`. Neither branch is pushed:
`main` is ahead 2, `gh-pages` ahead 1, and the live page is still `9e6d992`.

## Done

- Read the page source on `gh-pages` (tip `9e6d992`) and checked the three
  assets over HTTP: `index.html` 200, `real-demo.mp4` 200, `submissions.png` 200.
- Rewrote `index.html` (481 changed lines, 24.6 KB). Sections: hero, definition,
  how it works, install, limits, demo, closing, footer.
- Added install command and links to `INSTALL.md`, `AGENTS.md`,
  `CONFIGURATION.md`, `ADVANCED.md`, `docs/README.md`, source, changelog.
- Added `failed/` with `error.txt` and `response.txt` to the job diagram, and
  `meta.json` beside `prompt.txt`.
- Added the limits section: no server, at-least-once execution, no scheduler,
  one daemon per workspace with the `status` exit codes.
- Removed about 150 lines of CSS for classes that no longer existed. Every class
  in the stylesheet is used and every class in the markup is styled.
- Raised contrast: faint text from about 3.1:1 to 4.4:1 or better; dimmed steps
  from `opacity:.34` to `.55`.
- Added `<main>`, skip link, `<h1>`/`<h2>` outline, SVG favicon, canonical link,
  Open Graph and Twitter tags, escaped `&` in the font URL, and a static
  finished state so the diagram survives without JavaScript.
- Verified: HTML parses, no class drift, ten outbound links return 200.
- Removed the worktree; `main` shows only the pre-existing untracked files.
- Added the `## Keep progress on disk` section to `AGENTS.md` (`c78e731`) so
  the next session reads this file instead of rebuilding the analysis.

## In progress

Nothing. The push is the only open step.

## Learned

- `gh-pages` holds three files and no build step. Edit the branch directly.
- Edit it through `git worktree add .freebuff/pages gh-pages`, then
  `git worktree remove`. Do not `git checkout` in the main tree: earlier data
  loss came from `checkout` plus `reset --hard` on a dirty tree.
- `.freebuff/` is not in `.gitignore`, so the worktree appears as untracked
  while it exists. Remove it before you report.
- The old page had exactly one outbound link, llama.cpp. Nothing in the repo
  links to the site, so the page cannot be found from the project.
- `xmllint --html` reports `<nav>`, `<main>`, `<header>`, `<section>` as invalid.
  It parses HTML4. These four messages are false positives.
- The page copy repeats exit codes and artifact names from `AGENTS.md` and
  `contract.hpp`. Change those first, then the page.
- There is no runnable GGUF model on this machine, only `ggml-vocab-*.gguf`
  fixtures, so the commands on the page were not run end to end.

## Open questions

- Push `gh-pages`? Publishing the site was not authorized, so the commit waits.
- Add a link to the site from `README.md` on `main`? It is still orphaned.
- Self-host the three Google Fonts families? The page says "runs offline" while
  requesting fonts from a third party.
- The demo caption claims a 2017 Intel MacBook Pro and labelled cuts. Only the
  page author can confirm the footage.

## Next step

Push the branch and confirm the live page:

```bash
git push origin gh-pages
curl -sS -o /dev/null -w '%{http_code}\n' https://sanmathigb.github.io/nrvna/
```

Then check the live HTML for the install line and the `failed/` directory.
