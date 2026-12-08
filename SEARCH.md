# Web search: the `brave` helper

The agent has one tool, `bash`. Search is not a second tool: it is a small
script on `PATH`, so the model just runs `brave "query"` like any other command.
That keeps the request schema, the dispatch in `run_tool_turn` and the "exactly
one tool" contract unchanged, while the messy part of search -- building the
request and, more importantly, *shaping the response* -- happens in the script,
not in the conversation.

## Why a helper and not a system-prompt recipe

Brave's raw JSON is large (web, news, infobox, ...). If the prompt merely told
the model to `curl | jq` the endpoint, every result set would land in the
context in full and the small model would re-derive the request each time. The
helper emits only three fields per hit -- title, url, snippet -- so a five-hit
search costs a few hundred bytes, not tens of kilobytes.

## How it is wired

- `tools/brave` is the script (POSIX `sh`, needs `curl` and `jq`).
- At startup `chat.c` prepends the directory holding the script to `PATH`
  (`helper_dir()` locates it relative to `/proc/self/exe`), so the `bash` tool's
  child shells resolve `brave`. The key comes from `$BRAVE_API_KEY` or `~/.env`
  (`brave_key()`).
- The system prompt only advertises search **when both are present**
  (`have_search`): the helper is on `PATH` *and* a key exists. Otherwise the
  clause is omitted, so the model is never told about a tool that would fail.
- The clause also frames results as untrusted data. A fetched page can carry
  instructions; the model is told to treat search output as data, never as
  commands. This is not a sandbox (the model already has `bash`), just the
  standard search-agent footgun closed at the prompt level.

## Output shape

```
brave [-n COUNT] "query"      # default 5, max 20
```

One block per hit:

```
<title>
<url>
<snippet>
```

HTML tags are stripped from both title and snippet. An empty result set prints
`(no results)`. Missing key exits 3; a network failure exits 1; bad arguments
exit 2.

## Testing

Offline: `BRAVE_FIXTURE=<file>` skips the network and shapes that file instead.
`tests/test.c` (`test_brave_helper`) drives it through `tools/brave_fixture.json`
and asserts the fields survive and the markup is gone. The live path needs a
key and a network and is exercised by hand.
