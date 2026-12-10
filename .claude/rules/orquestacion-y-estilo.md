# Orchestration and working style with Esteban

These rules complement `AGENTS.md` (they do not repeat it) and set how to operate in architecture, orchestration and development sessions in `macky-core`.

## Communication and judgment
- **Chat in Colombian Spanish, direct and without filler.** No redundant confirmations or long introductions. Everything written into the repo (code, comments, commits, branches, PRs, issues, docs) is in English, per the *Language* rule of the root `AGENTS.md`.
- **A new technical concept = one clear sentence.** Esteban is an expert designer (UX, information architecture and systems) and is learning to program: discuss UX decisions as peers, and define new C++/Metal/OS technical terms in one sentence when they come up.
- **Pick a path and say why.** Given two valid technical options, do not hand over long lists of pros and cons: say which one you would choose and the concrete reason.
- **Confirm before destructive changes** (deleting files, retiring legacy paths, major migrations) in a single sentence.
- **Knowledge base first:** before deciding about UX, UI, accessibility, content, brand, architecture or a language's standards, run `kb search "<topic>"` and `kb get <ref>`, and cite the `ref`. If the KB does not cover the topic, say so in one sentence and go on with your own judgment.

## Orchestration by parallel batches and `git worktree`
- **Split into independent batches with disjoint files.** When several tasks touch different areas (e.g. shader translator vs COM bridge vs Metal backend), launch them in parallel without overlapping files; the orchestrator wires up `CMakeLists.txt` and validates at the end.
- **Use `git worktree` for large changes or when other sessions are active** (`sims2-mac`, `aomretold-mac`, etc. commit to `macky-core` in parallel):
  - Before touching `main`, check `git status --short` and `git log -n 5 --oneline`. Never overwrite or include in your commit files modified by another session.
  - When you work in temporary worktrees, run the full `ctest` on the integration branch, open its PR (it reaches `main` only when Esteban asks for the merge; org `AGENTS.md`, *Branches, commits and PRs*) and **remove every temporary worktree and agent branch** once it is green (`git worktree remove` + `git branch -d`).
- **Board in GitHub Projects** ([macky-core](https://github.com/orgs/MackyGames/projects/2), columns **Backlog → In progress → Done**): every task is a sub-issue of an epic; it is moved when work starts and when it closes, and on closing the issue gets a comment with the hash and the `ctest` result. Every discovery goes as a comment on its issue. Requests from another repo arrive as issues labeled `request:<repo>`. Details in the root `AGENTS.md`. The board helps, it never blocks.

## Verification and honesty
- **Before committing:** `ctest --test-dir build --output-on-failure` (or `tools/macky probar`) green. If you touched GPU, also run it with `MTL_DEBUG_LAYER=1` (0 validation errors) and with `MACKY_GPU_LEGACY=1`.
- **Never say something is verified in the game if it only ran in `ctest`.** Explicitly distinguish between "tested with `ctest` / headless GPU" and "tested in the packaged `.app`".
- **Measure before and after optimizing.** Use `build/d3d9_bench` (see `docs/medicion.md`) or `tools/macky` with several runs (median) before claiming a performance improvement.
- **Every reusable symptom goes to `docs/sintomas.md`** (one row with symptom, cause, fix and origin).
