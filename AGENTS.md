# Project rules

Universal rules live in `~/.pi/agent/AGENTS.md`. This file is only what is true of this repo.

- **The agent produces the patch; the human does the rest.** The exercise is a
  clean handoff: the agent's job ends when the diff is written and the checks it
  can run have run. It does **not** `git add`, `git commit`, `git push`, merge,
  tag, or otherwise land the change on any branch. The human applies the patch,
  tests it, merges it, and pushes. An agent that commits or pushes is doing the
  human's half of the exercise and takes the human out of the loop this repo
  exists to demonstrate.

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

A requirement is a message, not a file in this tree. File one with the `req`
helper, which stamps a UUID `Message-ID`, the repo domain and the subject
prefix for you:

```
req new "up and down arrows walk the prompt history"   # files it
req reply <id>                                         # answers it
```

It talks to the shared Mailpit store (SMTP `127.0.0.1:1025`, web UI
`http://127.0.0.1:8025`) and derives this repo's name from the git toplevel.
The addresses it uses are:

- **`george@phlaude.local`** — the maintainer. Files requirements, replies,
  applies patches, merges.
- **`agent@phlaude.local`** — the contributor. Receives the requirement, sends
  the patch back.

The domain is the repo name (`@phlaude.local`) and the subject carries it too
(`phlaude: requirement: ...`), so this repo's threads stay tellable apart from
supertest's and every other repo's in one flat store. Mailpit is a catch-all:
it accepts any domain, does not check that it resolves, and never rejects
mail to `agent@phlaude.local`. The domain is a label, not routing — but the
label is the whole point. See the mail convention in `~/.pi/agent/AGENTS.md`.

### The shape of a requirement

```
phlaude: requirement: <what it makes true>

Goal:
  One paragraph: what changes for the user, in the user's terms.

Context:           # optional
  What exists today and why it is not enough.

Acceptance:
  A command or a session that proves it, runnable from this text.
```

`Acceptance` is the point; a requirement without it is a wish. The root
message's `Message-ID` is the requirement's ID: a UUIDv4 in the local part
(`<uuid>@phlaude.local`, from `uuidgen`), never a date or a slug. It is opaque,
so the `Subject:` line names the requirement and the UUID is what is quoted —
replies use it in `In-Reply-To`/`References`, and a merged commit closes the
requirement with `Implements: <uuid>`. A requirement is **done** when such a
commit exists — read it from `git log --grep='^Implements'`, never asserted
anywhere. The agent never edits a merged requirement; it sends the patch that
closes it.

### The loop

1. Maintainer mails the requirement from `george@phlaude.local` to
   `agent@phlaude.local`.
2. Contributor produces the patch (the working tree — see the handoff rules
   above) and mails it back, subject `phlaude: [PATCH] ...`.
3. Maintainer applies, tests, merges with `Implements:`, and pushes.
