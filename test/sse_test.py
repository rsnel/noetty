#!/usr/bin/env python3
"""usage: sse_test.py ./sse_test"""
import json, os, random, subprocess, sys, tempfile

tmp = tempfile.mkdtemp(prefix="noetty-sse-") + "/stream"
def run(s):
    open(tmp, "wb").write(s if isinstance(s, bytes) else s.encode())
    r = subprocess.run([sys.argv[1], tmp], capture_output=True, text=True)
    if r.returncode: sys.exit(f"CRASH {r.returncode}\n{r.stderr}\n{s!r}")
    return None if r.stdout == "unknown\n" else json.loads(r.stdout)
def sse(evs, nl="\n"): return "".join(f"event: {e.get('type','x')}{nl}data: {json.dumps(e)}{nl}{nl}" for e in evs)
bad = 0
def check(name, got, want):
    global bad
    bad += got != want
    print("ok  " if got == want else f"FAIL {got}\n  != {want}", name)

start = {"type": "message_start", "message": {"id": "m", "role": "assistant", "content": [], "stop_reason": None, "usage": {"input_tokens": 9, "output_tokens": 1}}}
def d(i, **k): return {"type": "content_block_delta", "index": i, "delta": k}
def b(i, **k): return {"type": "content_block_start", "index": i, "content_block": k}
A = [start, b(0, type="thinking", thinking="", signature=""), {"type": "ping"}, d(0, type="thinking_delta", thinking="hé "), d(0, type="thinking_delta", thinking="😀\n"),
     d(0, type="signature_delta", signature="abc"), {"type": "content_block_stop", "index": 0}, b(1, type="text", text=""), d(1, type="text_delta", text="a"), d(1, type="text_delta", text="b\0c"),
     b(2, type="tool_use", id="t", name="Bash", input={}), d(2, type="input_json_delta", partial_json='{"comm'), d(2, type="input_json_delta", partial_json='and":"ls"}'),
     b(3, type="tool_use", id="u", name="None", input={}),
     {"type": "message_delta", "delta": {"stop_reason": "tool_use"}, "usage": {"output_tokens": 7}}, {"type": "message_stop"}]
want = {"id": "m", "role": "assistant", "stop_reason": "tool_use", "usage": {"input_tokens": 9, "output_tokens": 7}, "content": [
    {"type": "thinking", "thinking": "hé 😀\n", "signature": "abc"}, {"type": "text", "text": "ab\0c"},
    {"type": "tool_use", "id": "t", "name": "Bash", "input": {"command": "ls"}}, {"type": "tool_use", "id": "u", "name": "None", "input": {}}]}
check("anthropic", run(sse(A)), want)
check("anthropic, crlf", run(sse(A, "\r\n")), want)
part = run(sse(A[:12]) + 'event: x\ndata: {"type":"conte')
check("cut short, in the middle of an event", part["content"][2]["input"], '{"comm')
check("an error in the stream", run(sse([start, {"type": "error", "error": {"type": "overloaded_error"}}]))["error"], {"type": "overloaded_error"})
check("unknown event", run(sse(A[:5] + [{"type": "new_thing"}])), None)
check("unknown delta", run(sse(A[:5] + [d(0, type="new_delta", x="y")])), None)
check("known delta with something extra", run(sse(A[:5] + [d(0, type="thinking_delta", thinking="x", more=1)])), None)
check("no stream", run('{"data": []}'), None)
def c(delta, **k): return {"id": "c", "object": "chat.completion.chunk", "choices": [{"index": 0, "delta": delta, "finish_reason": None, **k}]}
O = [c({"role": "assistant", "content": ""}), c({"reasoning_content": "th"}), c({"reasoning_content": "ink"}), c({"content": "he"}), c({"content": "llo"}),
     c({"tool_calls": [{"index": 0, "id": "x", "type": "function", "function": {"name": "f", "arguments": ""}}]}), c({"tool_calls": [{"index": 0, "function": {"arguments": '{"a"'}}]}),
     c({"tool_calls": [{"index": 1, "id": "y", "function": {"name": "g", "arguments": "{}"}}]}), c({"tool_calls": [{"index": 0, "function": {"arguments": ":1}"}}]}),
     c({}, finish_reason="tool_calls"), {"id": "c", "object": "chat.completion.chunk", "choices": [], "usage": {"total_tokens": 5}}]
got = run(sse(O) + "data: [DONE]\n\n")
check("chat completions", (got["choices"][0], got["usage"]), ({"index": 0, "finish_reason": "tool_calls", "message": {"role": "assistant", "content": "hello", "reasoning_content": "think",
    "tool_calls": [{"index": 0, "id": "x", "type": "function", "function": {"name": "f", "arguments": '{"a":1}'}}, {"index": 1, "id": "y", "function": {"name": "g", "arguments": "{}"}}]}}, {"total_tokens": 5}))
check("responses", run(sse([{"type": "response.created", "response": {"id": "r"}}, {"type": "response.output_text.delta", "delta": "x"}, {"type": "response.completed", "response": {"id": "r", "output": [1]}}])), {"id": "r", "output": [1]})
R = random.Random(1)
for base in (sse(A).encode(), sse(O).encode()):
    for _ in range(400):
        s = bytearray(base)
        for _ in range(R.randint(1, 6)):
            i = R.randrange(len(s)); k = R.random()
            if k < .4: s[i] = R.randrange(256)
            elif k < .7: del s[i:i+R.randint(1, 60)]
            else: s[i:i] = s[R.randrange(len(s)):][:R.randint(1, 80)]
            if not s: s = bytearray(b"x")
        run(bytes(s))
print("ok   800 damaged streams")
sys.exit(bool(bad))
