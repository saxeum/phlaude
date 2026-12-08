# Context, cost, and code-change: brainstorm and plans

Status: **Plan A implemented** (see `TRACE.md`); Plan B still a plan. Builds on `CONTEXT.md` (the
`evict_to_budget()` plan) and `PANES.md` (the pane view).

Three related questions for this experiment:

1. **Context** — when do we compact, when do we start a new session, and how
   does each choice move cost, cache hit, and model performance?
2. **Visualization** — how do we *see* the context, the cost, and the diff?
3. **Code change** — how do we manage edits, visualize diffs, and track git
   state without spending tokens on raw tool output?

---

## The lens: the cache prefix is money

Everything below hangs on one fact the codebase already knows (`CONTEXT.md`,
`api.c:353`): the provider caches a **byte-identical prefix** of the message
array and bills it at roughly a tenth of a fresh token.

> **A byte you keep is cheap. A byte you edit is re-billed in full.**

Today's `trim_history()` violates this. It rewrites old `tool` messages in
place with `"[earlier output elided to keep the context small]"`, which
invalidates every cached byte *after* the first edit — the prefix collapses
from ~70% to 2-6% (measured in `CONTEXT.md`). The plan in `CONTEXT.md` already
proposes replacing it with `evict_to_budget()`. That is the spine; this doc
builds the rest on it.

---

## 1. Context: when to compact, when to start fresh

### 1.1 The compaction gradient

Ordered best to worst for cache behavior:

| Policy | Cache effect | Reclaims | Today |
|---|---|---|---|
| Send everything | perfect (append-only) | nothing | default |
| **Turn-drop** (oldest whole turns) | prefix intact | coarse | *planned* |
| **Summarize** dropped turns into 1 message | breaks cache once, at insertion point | large | not built |
| Elision (rewrite a message in place) | **breaks everything after it** | some | current — remove |

Preference order: **append > drop > summarize > never edit.** Summarize is
worth it only when `reclaimed_tokens * remaining_turns > the one-time
re-bill`. That is a computable trade, not a guess.

### 1.2 Invariants

- History is **append-only** for anything already sent. A message, once in a
  request, is never rewritten in a later request.
- Trimming drops **whole turns** from the oldest end: a turn = the user and
  assistant messages plus the assistant `tool_calls` and the matching `tool`
  results, dropped or kept together so the array stays valid (no orphan
  `tool_call_id`, no dangling `tool_calls`).
- `g_msgs[0]` (the system prompt) is **pinned** — never dropped, never edited.
  The stable prefix is what makes the cache hit at all.
- Always keep the **most recent N turns** (say 2) intact regardless of budget.

### 1.3 Triggers: token truth, not bytes

Use the numbers the API already reports (`st->ptok`, the footer `ctx`).

- **Soft, per-result:** lower `MAX_RESULT` from 64 KB to ~16 KB. One `find /`
  must not eat a quarter of the budget. `HEAD_LINES`/`TAIL_LINES` stay 400;
  the log-file escape hatch stays in the result text.
- **Hard, per-conversation:** `CTX_BUDGET` in **tokens** (default ~128k = the
  window minus output room), env-overridable with `CHAT_CTX_TOKENS`.
- **Hysteresis:** do not compact at the threshold and flap. Compact **down to a
  watermark** (~70% of budget) so the cost is amortized across many future
  turns. Biggest single lever; a few lines of code.

### 1.4 New session vs. compact — the decision rule

Today this is unanswerable: the session is pure in-memory and `/reset` is a
hard wipe. Proposed rule:

```
while over budget:
    if droppable_turns > MIN_KEEP:
        drop the oldest whole turn          # cache-friendly
    else:
        start a new session + handoff summary
```

When you can no longer drop without losing the recent working set, thrashing a
stale context is *worse* (confusing to the model, and re-billed) than a cold
small one. So **"new session" is the fallback when turn-drop runs out of
room**, not a separate manual command. `/reset` stays as the manual override.

### 1.5 Visualization

The footer already computes everything (`FooterStats`: `in/out/reason/cached/
ctx/cost/ttft/tok_s`); it is just not laid out and not historical. Add a
`/context` command:

```
context  412k / 1.0M  (39%)
[system 601] [t1 8k cached] [t2 41k cached] [t3 3k cached] [t4 12k NEW] ...
                        ^ green = append-only (kept)   red = would invalidate
next request: 350k cached (85%) + 62k new  ~= $0.008   (vs $0.045 cold)
```

Then a **what-if**: simulate a compaction and show the predicted CH% and the $
delta *before* committing. That turns "when to compact" from a vibe into a
number. A per-turn CH% sparkline (the footer value over time) shows exactly
which turn broke the cache.

### 1.6 Foundational enabler: session traces

Write a session trace, e.g. `~/.chat/sessions/<id>.jsonl`, one record per
message with the per-turn usage: `ptok`, `ctok`, `cached`, `cost`, `ttft`,
`tok_s`. **You cannot study a compaction policy without recorded traces to
replay offline.** Every item in section 1 depends on this. Record first.

---

## 2. Code change, diffs, git state

Today there is zero git awareness. The model shells out to `git`/`diff` and
you see raw head/tail tool output in the conversation — a lot of unshaped
bytes. None of the following exists yet.

### 2.1 Diff pane (reuse `panes.c`)

Diff is a natural citizen of the bottom pane, exactly like live tool output.
A `/diff` command renders the working-tree diff there, colored and shaped —
**out of the conversation, so it costs no tokens.** Cheap win on existing
machinery.

### 2.2 Turn checkpoints (safety + visualization in one)

Before each turn: `git stash create` (or a shadow commit to `refs/chat/<turn>`).
After: you have a **per-turn diff** and an **undo**. This:

- makes each turn attributable — what did the model actually change?
- gives rollback when a turn wrecks the tree;
- doubles as the review gate — show the diff, accept/reject.

This is the permission-gate idea reframed as *review*, and for a coding agent
it is more valuable than a hard sandbox.

### 2.3 Git state in the status line

Cheap, high-signal: `git status --porcelain=v2 --branch` gives branch, dirty
count, ahead/behind. Render next to the cwd in the footer, like a shell
prompt. Tells both you and the model where you are without spending tokens.

### 2.4 Diff-as-context (the token play)

Instead of the model re-reading whole files after an edit, feed it **the diff**.
It appends (cache-friendly), costs far fewer tokens, and is sharper signal.
Pairs with the checkpoint so the model sees exactly what changed.

---

## 3. Plans

### Plan A — Context (do first; enables the rest) — DONE

1. **Session trace to jsonl** — `src/trace.c`, one record per request to
   `$CHAT_TRACE_DIR` or `~/.chat/sessions`; `turn/iter/ptok/cached/ctok/rtok/
   cost/ttft/tok_s/nmsgs/dropped/tools`. See `TRACE.md`.
2. `evict_to_budget()`: turn-aware drop, pinned system, `MIN_KEEP` — per
   `CONTEXT.md`. *(done, `292fcaf`)*
3. Token budget + `CHAT_CTX_TOKENS`, hysteresis to a watermark. *(done)*
4. Lower `MAX_RESULT` to 16 KB. *(done, `c603288`)*
5. **`/context` bar + next-request cost prediction + what-if** — `context_report()`
   + `ctx_preview_evict()`; predicts from the last request's own rate, shows the
   turns/bytes/dollars a compaction would reclaim *before* paying the miss.

### Plan B — Code/git

1. `/diff` into the bottom pane.
2. Pre-turn checkpoint (`refs/chat/<turn>`), `/undo`.
3. **Git status in the footer** — `src/git.c` parses `git status --porcelain=v2
   --branch`; `git_render()` appends ` on <branch> <short-sha>* ↑a↓b +s ~m
   ?u !c` to footer line 1 next to the cwd, where `*` marks anything
   uncommitted. Rescanned once per prompt (and at startup), never per redraw,
   so it is one `git` fork per idle boundary, not per repaint.
4. Diff-as-context for the edit loop.
5. *(later)* accept/reject diff gate.

---

## 4. Open decisions

- **Trace location** — resolved: `$CHAT_TRACE_DIR` (empty disables), default
  `~/.chat/sessions`; the repo stays clean.
- **Summarizer model** — the same flash model, or a cheaper one? An
  output-token spend either way.
- **Watermark value** — 70%? Tunable via env like the rest.
- **Checkpoint mechanism** — `stash create` (no ref clutter, harder to
  enumerate) vs shadow commits (clean refs, pollutes reflog).
- **Status-line cost** — a `git status` call per turn is a process spawn;
  cache it or refresh only on idle.
- **CTX_BUDGET default and MIN_KEEP** — 2 turns? 1 round? (also open in
  `CONTEXT.md`).

---

## 5. Through-line

**Record first.** Traces and checkpoints are the data; without them "when to
compact" and "what changed" are both guesswork. Everything else is analysis on
top of what you recorded.
