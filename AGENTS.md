# Project rules

Universal rules live in `~/.pi/agent/AGENTS.md`. This file is only what is true of this repo.

- **The agent produces the patch; the human does the rest.** The exercise is a
  clean handoff: the agent's job ends when the diff is written and the checks it
  can run have run. It does **not** `git add`, `git commit`, `git push`, merge,
  tag, or otherwise land the change on any branch — and it opens no PR and pushes
  no branch. The human applies the patch, tests it, and lands it. Landing is a
  direct merge to `master` while the remote is the local bare repo; when phlaude
  moves to GitHub and `master` is protected, landing becomes the human pushing the
  reviewed branch and merging a PR, exactly as in supertest — the mail stays the
  record either way. An agent that commits or pushes is doing the human's half of
  the exercise and takes the human out of the loop this repo exists to
  demonstrate.

- **The deliverable is the working tree, not a commit.** Leave the change
  unstaged; hand over `git diff` (or `git format-patch` output the human asked
  for) together with the command output that shows it builds and passes
  (`make`, `make test`, `make test-asan`). A patch is a claim; the pasted build
  and test output is the evidence beside it. Nothing is committed for the human
  to find — the review happens before the commit, on bytes that have no SHA yet.

- **The worktree is a sibling directory, `../phlaude-<change>`.** The worktree
  rule itself is universal (see "Work in a worktree, not the checkout" in
  `~/.pi/agent/AGENTS.md`); what is true only here is the layout: cut it with
  `git worktree add -b <change> ../phlaude-<change> master`, so every branch
  sits beside the checkout as `phlaude-<change>`, named for the change. The
  handoff is still the unstaged working tree in that worktree (see above) — the
  branch is the base the human cuts from, and the agent still never commits,
  merges or pushes.

## Requirements ride mail

The convention — subject prefix, `<role>@<repo>.local` addresses, the UUID id,
the `req` helper, the shape of a requirement, the `[REVIEW]`/`[BLOCKED]`
emails, and what "done" means — is in `~/.pi/agent/AGENTS.md` under
"Convention: mail". It is the same for every repo; do not restate it here.

What is true only of this repo:

- The addresses are `george@phlaude.local` (maintainer: files, replies,
  applies, merges) and `agent@phlaude.local` (contributor: receives, sends the
  patch). The mail lands in `~/Mail/boxes/phlaude`.
- The subject prefix is `phlaude:` and the domain is `@phlaude.local`, from
  the git toplevel — so this repo's threads stay tellable apart from
  supertest's in the one shared store.
