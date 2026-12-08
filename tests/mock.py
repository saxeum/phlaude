#!/usr/bin/env python3
"""A stand-in for the OpenRouter chat endpoint, so the client can be driven
offline. Behaviour is chosen by the text in /tmp/mock_mode, and the tool
arguments by /tmp/mock_args.json (absent = the default echo command).

    normal   one tool call, then an answer
    multi    two tool calls in a single delta (the REVIEW.md #1 defect)
    empty    a response with no content and no tool call (#2)
    flaky    an empty first response, then a real one (retry path)
    trunc    an answer cut off by finish_reason=length, then continued
    parts    the answer carried as an array of content parts
    err200   HTTP 200 carrying an error object
    always   a fresh tool call until six have been made (context growth)
    slow     every chunk delayed, so ESC has something to interrupt
"""
import json
import os
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = "/tmp/mock_requests.log"
MODE_FILE = "/tmp/mock_mode"
ARGS_FILE = "/tmp/mock_args.json"
PORT = 8787


def mode():
    try:
        return open(MODE_FILE).read().strip()
    except FileNotFoundError:
        return "normal"


def bump(tag):
    """Increment and return a per-mode request counter (across threads)."""
    path = "/tmp/mock_%s" % tag
    n = 0
    if os.path.exists(path):
        n = int(open(path).read() or 0)
    n += 1
    open(path, "w").write(str(n))
    return n


def chunk(delta, finish=None, usage=None):
    out = {"id": "mock", "object": "chat.completion.chunk", "model": "deepseek/deepseek-v4.1-flash",
           "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
    if usage:
        out["usage"] = usage
    return "data: " + json.dumps(out) + "\n\n"


USAGE = {"prompt_tokens": 300, "completion_tokens": 60, "total_tokens": 360,
         "cost": 0.0001234,
         "prompt_tokens_details": {"cached_tokens": 192},
         "completion_tokens_details": {"reasoning_tokens": 17}}


def tool_args():
    if os.path.exists(ARGS_FILE):
        return open(ARGS_FILE).read().strip()
    return '{"command": "echo hello; echo oops >&2; exit 3", "description": "mock call"}'


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def do_POST(self):
        try:
            self._post()
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    def _post(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
        with open(LOG, "a") as f:
            f.write(body + "\n----\n")
        req = json.loads(body)
        ntool = sum(1 for m in req["messages"] if m.get("role") == "tool")
        m = mode()

        if m == "err200":
            payload = json.dumps({"error": {"message": "mock failure"}}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            return

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def send(s):
            if m == "slow":
                time.sleep(0.12)
            data = s.encode()
            self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
            self.wfile.flush()

        def tool_call(idx, call_id, args):
            send(chunk({"tool_calls": [{"index": idx, "id": call_id, "type": "function",
                                        "function": {"name": "bash", "arguments": args}}]}))

        if m == "always" and ntool < 6:
            send(chunk({"role": "assistant", "content": None}))
            tool_call(0, "call_%d" % ntool, tool_args())
            send(chunk({"content": "", "reasoning": None}, finish="tool_calls", usage=USAGE))
        elif m == "empty":
            send(chunk({"role": "assistant", "content": "", "reasoning": None},
                       finish="stop", usage=USAGE))
        elif m == "multi" and ntool == 0:
            send(chunk({"role": "assistant", "content": None}))
            send(chunk({"tool_calls": [
                {"index": 0, "id": "call_a", "type": "function",
                 "function": {"name": "bash",
                              "arguments": json.dumps({"command": "echo ONE",
                                                       "description": "first"})}},
                {"index": 1, "id": "call_b", "type": "function",
                 "function": {"name": "bash",
                              "arguments": json.dumps({"command": "echo TWO",
                                                       "description": "second"})}}]}))
            send(chunk({"content": "", "reasoning": None}, finish="tool_calls", usage=USAGE))
        elif m == "flaky" and bump("flaky") == 1:
            # first attempt: an empty stop, which the client should retry
            send(chunk({"role": "assistant", "content": ""}, finish="stop", usage=USAGE))
        elif m == "flaky":
            send(chunk({"role": "assistant", "content": "recovered after retry."}))
            send(chunk({"content": ""}, finish="stop", usage=USAGE))
        elif m == "trunc" and bump("trunc") == 1:
            # an answer cut off at max_tokens: finish_reason=length
            send(chunk({"role": "assistant", "content": "The answer is"}))
            send(chunk({"content": ""}, finish="length", usage=USAGE))
        elif m == "trunc":
            send(chunk({"role": "assistant", "content": " complete."}))
            send(chunk({"content": ""}, finish="stop", usage=USAGE))
        elif m == "parts":
            # content as an array of parts, not a plain string
            send(chunk({"role": "assistant", "content": [
                {"type": "text", "text": "Hello "},
                {"type": "text", "text": "from parts."}]}))
            send(chunk({"content": ""}, finish="stop", usage=USAGE))
        elif ntool == 0:
            send(chunk({"role": "assistant", "content": None, "reasoning": ""}))
            send(chunk({"content": None, "reasoning": "Think."}))
            args = tool_args()
            third = max(1, len(args) // 3)  # split, as a real stream does
            send(chunk({"tool_calls": [{"index": 0, "id": "call_mock_1", "type": "function",
                                        "function": {"name": "bash", "arguments": ""}}]}))
            for piece in (args[:third], args[third:2 * third], args[2 * third:]):
                send(chunk({"tool_calls": [{"index": 0,
                                            "function": {"arguments": piece}}]}))
            send(chunk({"content": "", "reasoning": None}, finish="tool_calls", usage=USAGE))
        else:
            got = " | ".join(t["content"].replace("\n", " ")
                             for t in req["messages"] if t.get("role") == "tool")
            send(chunk({"role": "assistant", "content": None, "reasoning": ""}))
            send(chunk({"content": None, "reasoning": "Round trip ok."}))
            text = "Tool said: " + got
            for i in range(0, len(text), 24):
                send(chunk({"content": text[i:i + 24], "reasoning": None}))
            send(chunk({"content": "", "reasoning": None}, finish="stop", usage=USAGE))

        send("data: [DONE]\n\n")
        self.wfile.write(b"0\r\n\r\n")
        self.close_connection = True


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
