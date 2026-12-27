"""Searches made up logs, with noetty as an MCP server and without noeta.
usage: mcp_test.py NOETTY"""
import json, os, subprocess, sys, tempfile, time

noetty = sys.argv[1]
tmp = tempfile.mkdtemp(prefix="noetty-mcp-")
work, other, logs = tmp + "/work", tmp + "/other", tmp + "/logs"
for d in (work, other, logs): os.mkdir(d)
failed = clock = 0

class Log:
    """a conversation, logged as noetty does; raw: replies as they arrive"""
    def __init__(self, name, cwd=work, raw=False, messages=(), session=True):
        self.path = f"{logs}/{name}.jsonl"
        self.raw, self.messages, self.n = raw, list(messages), 0
        if session: self.line(type="session", session_id=name, cwd=cwd)
        else: self.messages.insert(0, dict(role="user", content=f"Primary working directory: {cwd}\nhello"))
    def line(self, **fields):
        global clock
        clock += 1
        with open(self.path, "a") as f:
            f.write(json.dumps({"time": "2026-01-01T%02d:%02d" % divmod(clock, 60), **fields}, ensure_ascii=False, separators=(",", ":")) + "\n")
    def request(self):
        self.n += 1
        self.line(type="request", n=self.n, body=dict(model="m", messages=self.messages))
    def reply(self, content):
        if self.raw:
            events = [dict(type="message_start", message=dict(role="assistant", content=[]))]
            for i, b in enumerate(content):
                events += [dict(type="content_block_start", index=i, content_block={**b, "input": {}}),
                           dict(type="content_block_delta", index=i, delta=dict(type="input_json_delta", partial_json=json.dumps(b["input"])))]
            body = "".join(f"event: {e['type']}\ndata: {json.dumps(e)}\n\n" for e in events)
        else: body = dict(role="assistant", content=content)
        self.line(type="response", n=self.n, status=200, body=body)
        self.messages.append(dict(role="assistant", content=content))
    def calls(self, *calls, after=""):
        """calls are (id, tool, input, result) and maybe is_error"""
        self.request()
        self.reply([dict(type="tool_use", id=c[0], name=c[1], input=c[2]) for c in calls])
        self.messages.append(dict(role="user", content=[dict(type="tool_result", tool_use_id=c[0], content=c[3], is_error=len(c) > 4) for c in calls]
            + ([dict(type="text", text=after)] if after else [])))
        self.request()
        self.reply([])

class Server:
    def __init__(self, log):
        self.p = subprocess.Popen([noetty, "--mcp", log.path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.n = 0
        self.ask("initialize", protocolVersion="2025-11-25")
    def ask(self, method, **params):
        self.n += 1
        print(json.dumps(dict(jsonrpc="2.0", id=self.n, method=method, params=params)), file=self.p.stdin, flush=True)
        answer = json.loads(self.p.stdout.readline())
        assert answer["id"] == self.n
        return answer.get("result") or answer
    def __call__(self, tool, **args):
        r = self.ask("tools/call", name=tool, arguments=args)
        return ("ERROR " if r["isError"] else "") + r["content"][0]["text"]
    def recover(self, path, **args):
        r = self("recover_file", path=path, **args)
        return (r if r.startswith("ERROR") else open(r.split("\n")[0]).read()), r

def check(name, ok):
    global failed
    failed += not ok
    print("ok  " if ok else "FAIL", name, flush=True)

OK, NEW = "The file x has been updated successfully.", "File created successfully at: x"
f = lambda name: work + "/" + name
a = Log("20260101-000000-aaaaaa")
a.calls(("t1", "Write", dict(file_path=f("a.c"), content='int é;\n\tputs("x\\n"); 😀\nend\n'), NEW))
a.calls(("t2", "Edit", dict(file_path=f("a.c"), old_string="end", new_string="old end"), OK),
        ("t3", "Edit", dict(file_path=f("a.c"), old_string="nothing", new_string="REFUSED"), "not found", 1))
a.calls(("t4", "Bash", dict(command="rm a.c"), "gone {\"tool_use_id\":\"t9\"} \"t9\""))
a.calls(("t5", "Read", dict(file_path=f("part.txt"), offset=3, limit=2), "3\tthree\n4\tfour"))
a.calls(("t6", "Read", dict(file_path=f("long.txt")), "1\tone\n2\ttwo"), after="[Partial view, cut to fit the read limit: long.txt shows lines 1-2]")
a.calls(("t7", "Read", dict(file_path=f("read.txt")), "1\tone\n2\t\n3\t  3\tthree\n4\t\n\nsome remark"))
a.calls(("t8", "Edit", dict(file_path=f("read.txt"), old_string="e", new_string="E", replace_all=True), OK))
b = Log("20260102-000000-bbbbbb", messages=a.messages)     # continues a
b.calls(("u1", "Edit", dict(file_path=f("a.c"), old_string="int", new_string="long"), OK))
b.calls(("u2", "Write", dict(file_path=f("sub/a.c"), content="another\n"), NEW))
b.calls(("u3", "Write", dict(file_path=f("sub/there.txt"), content="x"), NEW))
os.mkdir(f("sub")); open(f("sub/there.txt"), "w").close()
c = Log("20260103-000000-cccccc", cwd=other)
c.calls(("v1", "Write", dict(file_path=f("a.c"), content="SECRET of another project\n"), NEW))
d = Log("20260104-000000-dddddd", raw=True, session=False)  # from before we logged the directory
d.calls(("w1", "Write", dict(file_path=f("raw.txt"), content="raw\n"), NEW))
d.calls(("w1", "Edit", dict(file_path=f("raw.txt"), old_string="raw", new_string="cooked"), OK))
d.calls(("w1", "Edit", dict(file_path=f("raw.txt"), old_string="cooked", new_string="raw"), OK))
d.calls(("w1", "Edit", dict(file_path=f("raw.txt"), old_string="raw", new_string="cooked"), OK))
e = Log("20260105-000000-eeeeee")
e.calls(("x1", "Edit", dict(file_path=f("a.c"), old_string="was never there", new_string="y"), OK))
e.calls(("x2", "Bash", dict(command="cat > made.sh"), "\n".join(f"line {i} é" for i in range(5000))))
e.request(); e.reply([dict(type="tool_use", id="x3", name="Write", input=dict(file_path=f("last.txt"), content="last"))])
e.request(); e.line(type="response", n=e.n, status=200, body=dict(role="assistant", content=[dict(type="tool_use", id="x4", name="Write", input='{"file_path":"cut.txt","content":"half a fi')]))
with open(e.path, "a") as g: g.write('{"time":"2026","type":"request","body":{"mess')   # noetty is writing

s = Server(e)
check("tools", [t["name"] for t in s.ask("tools/list")["tools"]] == ["list_files", "search_calls", "show_call", "recover_file"])
check("unknown method", s.ask("nonsense")["error"]["code"] == -32601)
l = s("list_files")
check("files, the last change first", l.index("last.txt") < l.index("/work/a.c") < l.index("raw.txt") < l.index("there.txt") < l.index("read.txt") < l.index("part.txt"))
check("  with what happened", f("a.c") + "  NOT THERE NOW\n  1 writes, 3 edits, 0 reads, last Edit at 2026" in l and f("sub/there.txt") + "\n" in l)
check("  only missing ones", "there.txt" not in s("list_files", only_missing=True) and s("list_files", path="sub/").count("reads") == 2)
r = s("search_calls", text="LONG")
check("search", r.startswith("20260102-000000-bbbbbb/") and "new_string: long" in r and r.count("Edit") == 1)
check("  in a call that is not repeated for every log", s("search_calls", text="rm a.c").count("Bash") == 1)
check("  in results", "result: gone" in s("search_calls", text="gone") and "(failed or refused)" in s("search_calls", text="REFUSED"))
check("  with a limit", "older calls match too" in s("search_calls", text="e", limit="2", path="work"))
check("  not in another directory", "not found" in s("search_calls", text="SECRET"))
check("  in what was cut short", "cut short" in s("search_calls", text="half a fi"))
ref = s("search_calls", text="made.sh").split()[0]
whole = show = s("show_call", call=ref)
while "go on with offset" in show:
    whole = whole[:whole.rindex("\n[")]
    show = s("show_call", call=ref, offset=int(show.split()[-1][:-1]))
    whole += show
check("show a long call in parts", all(f"line {i} é\n" in whole for i in range(5000)) and whole.count("line 2500 ") == 1)
text, r = s.recover("work/a.c")
check("recover", text == 'long é;\n\tputs("x\\n"); 😀\nold end\n')
check("  tells what does not fit", "NOT CERTAIN" in r and "eeeeee/1 could not be applied" in r)
check("  private", os.stat(r.split("\n")[0]).st_mode & 0o777 == 0o600)
check("  an older version", s.recover(f("a.c"), after_call="20260101-000000-aaaaaa/1")[0].endswith("\nend\n"))
check("  which file?", "more than one" in s.recover("a.c")[0] and f("sub/a.c") + "\n" in s.recover("a.c")[0])
check("  after a Read", s.recover("read.txt")[0] == "onE\n\n  3\tthrEE\n")
check("  not from a part", all("never enough" in s.recover(x)[0] for x in ("part.txt", "long.txt")))
check("  from an old log, with the same id every time", s.recover("raw.txt")[0] == "cooked\n" and "NOT CERTAIN" not in s.recover("raw.txt")[1])
check("  without a result", s.recover("last.txt")[0] == "last" and "does not tell if" in s.recover("last.txt")[1])
check("  unknown file", "never written" in s.recover("no.txt")[0] and "never written" in s.recover("cut.txt")[0])
check("wrong arguments", all(x.startswith("ERROR") for x in (s("recover_file"), s("show_call", call="x"), s("search_calls"), s("nonsense"))))
s.p.stdin.close(); check("stops", s.p.wait(5) == 0)
print("FAILED: %d" % failed if failed else "all ok", tmp)
sys.exit(bool(failed))
