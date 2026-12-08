#!/usr/bin/env python3
"""End-to-end checks: run the real binary against tests/mock.py and assert on
what the mock was asked to do. `make e2e` builds, then runs this.

Covers the defects REVIEW.md found: two tool calls in one delta, an empty
response poisoning history, an error object behind HTTP 200, the 400-line
head/tail result, and ESC cancelling a running command.
"""
import json
import os
import signal
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "chat")
MOCK = os.path.join(HERE, "mock.py")
LOG = "/tmp/mock_requests.log"
MODE = "/tmp/mock_mode"
ARGS = "/tmp/mock_args.json"

fails = 0


def check(cond, what):
    global fails
    if not cond:
        print("FAIL:", what)
        fails += 1


def wait_port(port, timeout=5.0):
    end = time.time() + timeout
    while time.time() < end:
        try:
            with socket.create_connection(("127.0.0.1", port), 0.2):
                return True
        except OSError:
            time.sleep(0.05)
    return False


def run(prompt="go", mode="normal", args=None, timeout=60):
    open(MODE, "w").write(mode)
    if os.path.exists(LOG):
        os.remove(LOG)
    for tag in ("flaky", "trunc"):
        c = "/tmp/mock_%s" % tag
        if os.path.exists(c):
            os.remove(c)
    if args is None:
        if os.path.exists(ARGS):
            os.remove(ARGS)
    else:
        open(ARGS, "w").write(json.dumps(args))
    env = dict(os.environ, OPENROUTER_API_KEY="dummy",
               OPENROUTER_API_BASE="http://127.0.0.1:8787")
    p = subprocess.run([BIN, prompt], capture_output=True, text=True,
                       env=env, timeout=timeout)
    return p


def requests():
    if not os.path.exists(LOG):
        return []
    return [json.loads(b) for b in open(LOG).read().split("\n----\n") if b.strip()]


def tool_contents(body):
    return [m["content"] for m in body["messages"] if m["role"] == "tool"]


def main():
    if not os.path.exists(BIN):
        sys.exit("build chat first (make)")
    server = subprocess.Popen([sys.executable, MOCK], stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, start_new_session=True)
    try:
        if not wait_port(8787):
            sys.exit("mock server did not start")
        os.environ.pop("OPENROUTER_API_KEY", None)

        # 1. a normal turn runs the tool and reports its exit status
        p = run(mode="normal")
        check(p.returncode == 0, "normal turn exits 0")
        check("[bash] mock call" in p.stderr, "tool banner on stderr")
        check("hello" in p.stdout, "tool stdout echoed")
        check("exit 3" in p.stderr, "exit status reported")
        reqs = requests()
        check(len(reqs) == 2, "two requests in a tool round trip")
        check(reqs[-1]["model"] == "deepseek/deepseek-v4.1-flash", "model id sent")
        check(any(m["role"] == "tool" for m in reqs[-1]["messages"]), "tool result returned")
        check(not any("reasoning" in json.dumps(m) for m in reqs[-1]["messages"]),
              "reasoning never echoed back")

        # 2. two tool calls in one delta: both run, with their own ids
        p = run(mode="multi")
        check(p.returncode == 0, "multi-call turn exits 0")
        check("ONE" in p.stdout and "TWO" in p.stdout, "both calls ran")
        body = requests()[-1]
        calls = [c for m in body["messages"] if m["role"] == "assistant"
                 for c in (m.get("tool_calls") or [])]
        check([c["id"] for c in calls] == ["call_a", "call_b"], "both call ids in history")
        check(len(tool_contents(body)) == 2, "both tool results returned")

        # 3. a persistently empty response is an error and does not enter history
        p = run(mode="empty")
        check(p.returncode == 1, "empty response exits 1")
        check("empty response" in p.stderr, "empty response reported")
        check(len(requests()) == 3, "empty: initial try plus two retries")
        check(not any(m["role"] == "assistant" for m in requests()[-1]["messages"]),
              "no contentless assistant message entered the history")

        # 3b. an empty first response is retried, then succeeds
        p = run(mode="flaky")
        check(p.returncode == 0, "flaky turn recovers (exits 0)")
        check("empty response" in p.stderr, "the empty attempt is reported")
        check("retrying" in p.stderr, "the retry is announced")
        check("recovered after retry." in p.stdout, "the retried answer is shown")
        check(len(requests()) == 2, "flaky: exactly two requests (one retry)")

        # 3c. a truncated answer (finish_reason=length) is continued
        p = run(mode="trunc")
        check(p.returncode == 0, "truncated turn exits 0")
        check("finish_reason length" in p.stderr, "truncation is reported")
        check("continuing truncated response" in p.stderr, "continuation announced")
        check("The answer is" in p.stdout and "complete." in p.stdout,
              "the first and continued halves are both shown")
        check(len(requests()) == 2, "trunc: exactly two requests")

        # 3d. content delivered as an array of parts is not lost
        p = run(mode="parts")
        check(p.returncode == 0, "parts turn exits 0")
        check("Hello from parts." in p.stdout, "array-form content is read")
        check("empty response" not in p.stderr, "array content not taken for empty")

        # 3e. /reset clears the conversation but keeps the system prompt
        open(MODE, "w").write("normal")
        if os.path.exists(ARGS):
            os.remove(ARGS)
        if os.path.exists(LOG):
            os.remove(LOG)
        env = dict(os.environ, OPENROUTER_API_KEY="dummy",
                   OPENROUTER_API_BASE="http://127.0.0.1:8787")
        p = subprocess.run([BIN], env=env, input="hello\n/reset\nsecond\n/exit\n",
                           capture_output=True, text=True, timeout=60)
        check(p.returncode == 0, "reset session exits 0")
        all_reqs = requests()
        check(all(r["messages"][0]["role"] == "system" for r in all_reqs),
              "system prompt survives /reset")
        check(all(len(r["messages"]) <= 6 for r in all_reqs),
              "reset drops the conversation")

        # 4. an error object behind HTTP 200 is surfaced, not ignored
        p = run(mode="err200")
        check(p.returncode == 1, "error body exits 1")
        check("mock failure" in p.stderr, "error message shown")

        # 5. big output: 400 head lines, a marker, 400 tail lines
        p = run(mode="normal", args={"command": "seq 1 5000", "description": "big"})
        text = tool_contents(requests()[-1])[0]
        lines = text.rstrip("\n").split("\n")
        check(lines[0] == "1" and lines[399] == "400", "head is the first 400 lines")
        check(lines[400].startswith("[... 4200 lines omitted"), "omission marker")
        check(lines[-2] == "5000", "tail reaches the last line")
        check(p.returncode == 0, "big output turn exits 0")

        # 6. ESC cancels a long command: no stray process, exit code 130
        env = dict(os.environ, OPENROUTER_API_KEY="dummy",
                   OPENROUTER_API_BASE="http://127.0.0.1:8787")
        open(MODE, "w").write("normal")
        open(ARGS, "w").write(json.dumps({"command": "sleep 30", "description": "long"}))
        p = subprocess.Popen([BIN, "go"], env=env, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             start_new_session=True, text=True)
        time.sleep(1.5)
        p.send_signal(signal.SIGINT)  # SIGINT follows the same cancel path as ESC
        out, err = p.communicate(timeout=20)
        check(p.returncode == 130, "cancel exits 130 (got %s)" % p.returncode)
        check("interrupted" in err, "cancel reported")
        time.sleep(0.3)
        alive = subprocess.run(["pgrep", "-f", "sleep 30"], capture_output=True)
        check(alive.returncode != 0, "no stray sleep after cancel")
    finally:
        server.terminate()
        for path in (MODE, ARGS):
            if os.path.exists(path):
                os.remove(path)

    print("all checks passed" if not fails else "%d check(s) failed" % fails)
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
