#!/usr/bin/env python3
"""Runs noetty with the real noeta in a pseudo terminal, against mock.py.
usage: test.py NOETTY NOETA   (NOETTY may be 'valgrind ... ./noetty')"""
import glob, json, os, pty, re, select, shlex, signal, struct, subprocess, sys, tempfile, termios, time, fcntl, socket

here = os.path.dirname(os.path.abspath(__file__))
noetty, noeta = shlex.split(sys.argv[1]), sys.argv[2]
slow = 5 if len(noetty) > 1 else 1
tmp = tempfile.mkdtemp(prefix="noetty-test-")
os.makedirs(tmp + "/home"); os.makedirs(tmp + "/work")
with socket.socket() as s:
    s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]
mock = subprocess.Popen([sys.executable, here + "/mock.py", str(port), tmp + "/mock.log"])
KEY = "sk-very-secret-key"
env = {k: v for k, v in os.environ.items() if not k.startswith(("NOETA", "XDG"))}
env.update(HOME=tmp + "/home", TERM="xterm-256color", NOETA_API_KEY=KEY,
           NOETA_MODEL="claude-sonnet-5-5", NOETA_BASE_URL=f"http://127.0.0.1:{port}")
failed = 0

class Session:
    def __init__(self, *args, cwd="/work", **extra):
        self.out = self.txt = self.rest = b""   # txt: without escape sequences
        self.pid, self.fd = pty.fork()
        if not self.pid:
            os.chdir(tmp + cwd)
            os.execvpe(noetty[0], [*noetty, "-n", noeta, *args], {**env, **extra})
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 100, 0, 0))
        self.mark = 0
    def read(self, t):
        if select.select([self.fd], [], [], t)[0]:
            try: new = os.read(self.fd, 65536)
            except OSError: return False
            self.out += new
            new = re.sub(rb"\x1b(\[[?>0-9;]*[a-zA-Z]|[78D])", b"", self.rest + new)
            i = new.rfind(b"\x1b")
            self.rest = new[i:] if i >= 0 else b""
            self.txt += new[:i] if i >= 0 else new
        return True
    def wait(self, what, t=20):
        end = time.time() + t*slow
        while time.time() < end:
            i = self.txt.find(what.encode(), self.mark)
            if i >= 0: self.mark = i + len(what.encode()); return True
            if not self.read(0.2): break
        print("   not seen:", what, "\n", self.txt[-1500:].decode(errors="replace")); return False
    def output(self):
        """what scrolls: the panel is drawn between saving and restoring the cursor"""
        o = re.sub(rb"\x1b7.*?\x1b8", b"", self.out, flags=re.S)
        return re.sub(rb"\x1b(\[[?>0-9;]*[a-zA-Z]|[78D])|\r", b"", o).decode(errors="replace")
    def idle(self, t=0.5):
        end = time.time() + t*slow
        while time.time() < end: self.read(0.1)
    def send(self, s): os.write(self.fd, s.encode())
    def rss(self): return int(re.search(r"VmRSS:\s+(\d+)", open(f"/proc/{self.pid}/status").read())[1])
    def close(self):
        self.send("\x04"); end = time.time() + 20*slow
        while time.time() < end:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid: self.read(0.1); return status
            self.read(0.1)
        os.kill(self.pid, 9); return -1

def check(name, ok):
    global failed
    failed += not ok
    print("ok  " if ok else "FAIL", name, flush=True)

def log(): return [json.loads(l) for l in open(max(glob.glob(tmp + "/home/.local/state/noetty/*.jsonl"), key=os.path.getmtime))]

try:
    s = Session("--permission-mode", "default")
    check("starts", s.wait("/help for help") and s.wait("ready |"))
    check("work directory", re.search(rb"\| default \| (/|\.\.\./)[^ |]*work ", s.txt))
    s.send("visible"); check("typing is echoed", s.wait("visible"))
    s.send("\x15"); s.idle()
    s.send("hello\r")
    check("reply", s.wait("Hello ") and s.wait("from ^[") and s.wait("the mock.") and s.wait("1 call") and s.wait("ready |"))
    check("empty lines around a prompt", re.search(rb"/help for help\r?\n[^\n]*\r?\n[^\n]*> hello\r?\n[^\n]*\r?\n", s.txt))
    check("escape sequences are defused", b"\x1b]52" not in s.out and b"^[]52;c;" in s.out)
    s.send("\x1b[200~first line\nsecond line\x1b[201~"); s.idle(); s.send("\r")
    check("paste of two lines is one prompt", s.wait("the mock.") and s.wait("ready |"))
    check("  and reaches the model", any("first line\\nsecond line" in json.dumps(r["body"]) for r in log() if r["type"] == "request"))

    s.send("DOTOOL\r")
    check("asks permission", s.wait("allow?"))
    check("shows control characters in the command", b"echo ^[[31mred" in s.out)
    s.idle(); s.send("n\r")
    check("denied", s.wait("The tool said") and s.wait("ready |") and not os.path.exists(tmp + "/work/made_by_tool"))
    s.send("DOTOOL\rwh")             # still typing when the question comes
    check("a question does not take the prompt while you type", s.wait("first send or clear"))
    s.idle(1.5); s.send("y\r"); s.idle(1)
    check("  so it is not an answer", not os.path.exists(tmp + "/work/made_by_tool"))
    check("asks again", s.wait("allow?")); s.idle()
    s.send("y\r")
    check("allowed", s.wait("ready |") and os.path.exists(tmp + "/work/made_by_tool"))
    s.send("SECTIONS\r"); s.wait("in two parts"); s.wait("ready |"); live = s.output()
    s.send("DOASK\r")
    check("question", s.wait("2. Blue") and s.wait("answer")); s.idle(); s.send("2\r")
    check("  answered", s.wait("The tool said") and s.wait("ready |"))
    check("  the model gets the label", any('Which colour?\\"=\\"Blue' in json.dumps(r["body"]) for r in log() if r["type"] == "request"))

    s.send("STEPS\r"); s.wait("| step"); s.send("STEERED\r")
    check("a prompt can be sent while the model works", s.wait("waiting: STEERED"))
    check("  and is read before the work is done", s.wait("> STEERED") and s.wait("I read your message"))
    last = [r for r in log() if r["type"] == "request"][-1]
    check("  in the same turn", any("STEPS" in json.dumps(m) for m in last["body"]["messages"]) and s.wait("ready |"))
    check("status line", re.search(rb"ready \| claude-sonnet-5-5 \| context [0-9.]+k?/[0-9.]+[kM] \d+% \| \$0\.\d+ \| default", s.txt))

    check("running tool in the status line", b"| running Bash 0 s |" in s.txt)
    s.send("LATE\r")
    check("waiting for the model", s.wait("waiting 2 s in") and s.wait("the mock.") and s.wait("ready |"))
    s.send("STALL\r")
    check("stall", s.wait("before") and s.wait("STALLED 6 s in 0.0 out 0.0 kB/s") and s.wait("after") and s.wait("ready |"))
    s.send("SLOW\r"); s.wait("tick15")
    check("speed", re.search(rb"receiving in (0\.[1-9]|[1-9][0-9]*\.\d) out \d+\.\d kB/s", s.txt[s.mark-900:]))
    s.wait("tick20"); s.send("\x03")
    check("ctrl-c interrupts", s.wait("interrupted") and s.wait("ready |")); s.idle()
    check("  the partial reply is logged", any(r.get("error") == "aborted" and "tick5" in r["body"]["content"][0]["text"] for r in log()))
    s.send("res"); s.idle(); mark = len(s.out)
    fcntl.ioctl(s.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 70, 0, 0)); s.idle(0.6)
    asked = b"\x1b[6n" in s.out[mark:]
    s.send("i\x1b[28;6R\x1b[28;6R\x1b[30;70Rze"); s.idle()
    check("resize, with a late answer of the terminal", asked and s.wait("> resize") and b";" not in s.txt[-9:])
    s.send("\x15")
    s.send("half a line"); s.idle(); s.send("\x03"); s.idle(); s.send("hello again\r")
    check("ctrl-c at the prompt clears it", s.wait("the mock.") and s.wait("ready |") and "half a line" not in json.dumps(log()))
    s.send("DROP\r")
    check("cut connection is retried", s.wait("Transferred a partial file") and s.wait("the mock.", 40) and s.wait("ready |", 60)) ; s.idle(1)
    s.send("/mode plan\r"); check("/mode", s.wait("| plan "))
    s.send("/context\r"); check("/context", s.wait(" tokens"))
    s.send("/nonsense\r"); s.idle(2)
    s.wait("ready |")
    s.send("MARKDOWN\r")
    check("markdown", s.wait("nested two") and s.wait("not closed") and s.wait("ready |") and
        b"\x1b[36mint *p = **q;" in s.out and b"\x1b[32m+new" in s.out)
    s.send("/raw\r"); s.send("MARKDOWN\r")
    check("/raw", s.wait("nested **two**") and s.wait("ready |")); s.send("/raw\r")
    before = s.rss()
    for i in range(6): s.send(f"BIG {i}\r"); s.wait("line 2999", 60); s.wait("ready |")
    s.idle()
    print("     memory: %d kB, after 6 long answers %d kB" % (before, s.rss()))
    check("no mouse mode, no alternate screen", not re.search(rb"\x1b\[\?(9|100\d|1015|1016|47|1047|1049)h", s.out))
    check("no complaints of noeta about the plugin", b"plugin" not in s.txt)
    status = s.close()
    check("ends", status == 0)
    sid = re.search(rb"-r (\w+)", s.out)[1].decode()

    lines = log(); req = [r for r in lines if r["type"] == "request"]; resp = [r for r in lines if r["type"] == "response"]
    seen = [json.loads(l) for l in open(tmp + "/mock.log")]
    check("every request the model saw is logged", len([r for r in req if r["method"] == "POST"]) == len(seen))
    check("every request has a response", sorted(r["n"] for r in req) == sorted(r["n"] for r in resp))
    raw = open(max(glob.glob(tmp + "/home/.local/state/noetty/*.jsonl"), key=os.path.getmtime)).read()
    bodies = [len(l[l.index(',"body":') + 8:-1].encode()) for l in raw.splitlines() if '"type":"request"' in l and '"method":"POST"' in l]
    check("the bodies are logged byte for byte (length)", bodies == [x["len"] for x in seen])
    replies = [r["body"] for r in resp if r["n"] in [q["n"] for q in req if q["method"] == "POST"]]
    check("replies are logged in one piece", all(isinstance(b, dict) for b in replies) and "content_block_delta" not in raw)
    check("  with the input of tools", any(c.get("input") == {"command": "echo section", "description": "x"} for b in replies for c in b["content"]))
    check("  and the thinking", any(c.get("thinking") == "\n\nfirst I think\n\n" for b in replies for c in b["content"]))
    check("the key reaches the model, but not the log", all(x["key"] == KEY for x in seen) and KEY not in raw)
    f = max(glob.glob(tmp + "/home/.local/state/noetty/*.jsonl"), key=os.path.getmtime)
    check("the log is private", os.stat(f).st_mode & 0o777 == 0o600)

    s = Session("-r", sid); s.send("early bird\r"); ok = s.wait("-- continued, the last prompt was at"); new = s.txt
    check("history is shown", ok and all(x in new for x in (b"> hello",
        b"second line", b"* Bash", b"  | step", b"I read your message", b"nested two", b"line 2999")))
    want = "> SECTIONS\n\nfirst I think\n\n* Bash\n  command: echo section\n  description: x\n  | section\n\n" \
        "think again\n\nthe answer\n\nin two parts\n"
    check("  empty lines between thinking, tools and answer", want in s.output() and want in live)
    check("  in the right order", 0 < new.find(b"> hello") < new.find(b"> DOTOOL") < new.find(b"* Bash") <
        new.find(b"> DOASK") < new.find(b"> STEPS") < new.find(b"> STEERED") < new.find(b"I read your") < new.find(b"> MARKDOWN"))
    check("  a prompt that is typed too early comes after it", s.wait("> early bird") and s.wait("the mock.") and
        b"> early bird" not in new.split(b"-- continued")[0])
    s.wait("ready |"); s.send("hello\r")
    check("continue a session", s.wait("the mock.") and any("first line" in json.dumps(r["body"]) for r in log() if r["type"] == "request"))
    s.wait("ready |"); s.close()
    os.makedirs(tmp + "/other")
    listed = subprocess.run([*noetty, "-l"], env=env, capture_output=True, text=True).stdout.splitlines()
    check("list of sessions", len(listed) == 1 and re.fullmatch(r"\d{4}-\d\d-\d\d \d\d:\d\d  " + sid + "  " + re.escape(tmp) + "/work +hello", listed[0]))
    s = Session("-r", sid, cwd="/other"); s.wait("ready |")
    check("a session stays in its directory", b"in " + tmp.encode() + b"/work" in s.txt); s.close()
    s = Session("-r", sid, NOETA_MODEL="other-model"); s.wait("ready |")
    check("model of a continued session", b"model other-model at http://127.0.0.1:%d" % port in s.txt and b"this session used claude-sonnet-5-5 before" in s.txt)
    s.send("hello\r"); s.wait("the mock."); s.idle(1)
    check("  the status line has the model that is asked", b"ready | other-model |" in s.txt and b"ready | claude" not in s.txt and
        {r["body"]["model"] for r in log() if r["type"] == "request" and r["method"] == "POST"} == {"other-model"}); s.close()
    ask = "1 to continue, or enter for a new conversation: "
    s = Session(); check("offers the earlier conversation", s.wait("earlier conversations in this directory:") and s.wait(" hello") and s.wait(ask))
    s.send("7\r"); check("  asks again after a wrong answer", s.wait(ask))
    s.send("1\r"); check("  continues it", s.wait("-- continued") and s.wait("ready |")); s.close()
    s = Session(); s.wait(ask); s.send("\r")
    check("  or starts a new one", s.wait("/help for help") and s.wait("ready |") and b"-- continued" not in s.txt)
    s.send("second\r"); s.wait("the mock."); s.wait("ready |"); s.close()
    s = Session(); check("  the last one is first", s.wait("  1  ") and s.wait(" second") and s.wait("  2  ") and s.wait(" hello") and s.wait("continue 1-2, or"))
    s.send("\x04"); s.idle(1); check("  ctrl-d stops", b"starting noeta" not in s.txt)
    s = Session(cwd="/other"); check("does not ask in another directory", s.wait("ready |") and b"earlier" not in s.txt); s.close()
    s = Session("-N", NOETA_BASE_URL="http://127.0.0.1:1"); s.wait("ready |"); s.send("hello\r"); 
    check("unreachable model is reported", s.wait("onnect", 30) and s.wait("request failed, trying again")); s.idle(1); s.send("\x03"); s.idle(1)
    s.close()
    check("  and logged", any(r.get("error") and r["type"] == "response" for r in log()))

    # images
    import base64, struct, zlib
    def png(path, seed, w=80, h=80):
        def part(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
        import random; rnd = random.Random(seed)
        open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + part(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + part(b"IDAT", zlib.compress(b"".join(b"\0" + rnd.randbytes(3*w) for _ in range(h)))) + part(b"IEND", b""))
        return base64.b64encode(open(path, "rb").read()).decode()
    one, two, clip = (png(f"{tmp}/{x}.png", x) for x in ("one", "two é", "clip"))
    os.mkdir(tmp + "/bin"); tool = tmp + "/bin/xclip"
    open(tool, "w").write(f'#!/bin/sh\n[ "$*" = "-selection clipboard -t image/png -o" ] && cat {tmp}/clip.png\n'); os.chmod(tool, 0o755)
    open(tmp + "/bad.png", "w").write("no image")
    def sent(k=-1):
        """the images in the last request, in base64 or what the log has instead"""
        return re.findall(r'(?:"data": "|;base64,)([^"]*)"', json.dumps([r for r in log() if r["type"] == "request" and r.get("body")][k]["body"], ensure_ascii=False))
    for provider, path in ("anthropic", ""), ("openai_compat", "/v1"), ("openai_responses", "/v1/responses"):
        print("     images with", provider)
        s = Session("-N", "--provider", provider, "--base-url", env["NOETA_BASE_URL"] + path, PATH=tmp + "/bin:" + env["PATH"]); s.wait("ready |")
        def ask(text): s.send(text + "\r"); s.wait("waiting"); return s.wait("ready |")
        s.send(f"\x1b[200~'{tmp}/one.png' file://{tmp}/two%20%C3%A9.png\x1b[201~"); check("dropped files", s.wait("[Image #1] [Image #2]")); ask("what is this?"); check("  are sent", sent() == [one, two])
        s.send("\x16"); check("ctrl-v", s.wait("[Image #3]")); ask("and this"); got = sent(); check("  is sent, old ones are not logged again", got[-1] == clip and len(got) == 3 and all(re.fullmatch(r"\(\d+ bytes, as in request \d+\)", x) for x in got[:2]))
        s.send(f"/image {tmp}/bad.png\r"); check("not an image", s.wait("is not a PNG"))
        s.send(f"\x1b[200~{tmp}/bad.png and text\x1b[201~"); s.wait("bad.png and text"); s.send("\x15")
        s.send(f"/image {tmp}/two é.png\r"); s.wait("[Image #4]"); s.send("\x15"); ask("without"); check("removed from the prompt", len(sent()) == 3)
        s.close()
    s = Session("-N"); s.wait("ready |"); s.send("/model deepseek-v4-pro\r"); s.wait("deepseek-v4-pro |"); s.send(f"/image {tmp}/one.png\r"); s.wait("[Image #1]"); s.send("look\r")
    check("a model that cannot see", s.wait("not sent: according to noeta deepseek-v4-pro cannot see") and s.wait("ready |")); s.idle()
    s.send("/model deepseek-flash\r"); s.wait("deepseek-flash |"); s.idle(); s.send("\x1b[A\x1b[A"); s.idle(); s.send("\r"); check("  and then one that can", s.wait("the mock.") and s.wait("ready |") and sent() == [one]); s.close()

    # cancelling prompts that wait
    s = Session("-N", "--permission-mode", "bypassPermissions"); s.wait("ready |")
    def say(x): s.send(x + "\r")
    def asked(x): return any(x in json.dumps(m) for r in log() if r["type"] == "request" and r.get("body") for m in r["body"]["messages"][-3:])
    say("/cancel"); check("nothing to cancel", s.wait("there is no such prompt")); say("/cancel x"); s.wait("/cancel 2 for number 2")
    say('CALL [["Bash", {"command": "sleep 5; echo slept"}]]'); s.wait("running Bash")
    for x in ("ONE", "TWO", "THREE"): say(x); time.sleep(0.2)
    check("waiting prompts have a number", s.wait("waiting 3: THREE")); say("/cancel"); check("cancel the last one", s.wait("cancelled: THREE")); say("/cancel 1"); check("  or another", s.wait("cancelled: ONE"))
    check("  the other one is read", s.wait("| slept") and s.wait("> TWO") and s.wait("ready |") and asked("TWO")); check("  those not", not asked("ONE") and not asked("THREE"))
    say("STEPS"); s.wait("| step"); say("CANCELME"); s.wait("waiting: CANCELME"); say("/cancel"); gone = s.wait("cancelled: CANCELME"); say("STEERED"); check("  also between steps", gone and s.wait("I read your message") and s.wait("ready |") and not asked("CANCELME"))
    say('CALL [["Bash", {"command": "sleep 3"}]]'); s.wait("running Bash"); say("/nothing"); s.wait("waiting: /nothing"); say("/cancel"); check("  a command too", s.wait("cancelled: /nothing") and s.wait("ready |"))
    # the model is done, its sub-agent is not
    say("CALL " + json.dumps([["Agent", {"description": "d", "prompt": 'CALL [["Bash", {"command": "sleep 7; echo agent"}]]'}]])); s.wait("The tool said"); s.idle(1); t = time.time(); say("WAKEUP")
    check("a prompt while only a sub-agent works", s.wait("> WAKEUP") and s.wait("the mock.") and time.time() - t < 4 and s.wait("completed") and s.wait("ready |"))
    # quit does not start what waits
    say('CALL [["Bash", {"command": "sleep 60"}]]'); s.wait("running Bash"); say("NEVER"); s.wait("waiting: NEVER"); t = time.time(); s.close(); check("quit with a prompt that waits", time.time() - t < 5 and not asked("NEVER"))

    # -F: tools live and complete, and the search in the logs
    def call(*calls): s.send("CALL " + json.dumps(calls) + "\r"); s.mark = len(s.txt); s.wait("]]\r\n")
    def done(): return s.wait("The tool said") and s.wait("ready |")
    for provider, path in ("anthropic", ""), ("openai_compat", "/v1"), ("openai_responses", "/v1/responses"):
        print("     -F with", provider); lost = f"{tmp}/work/lost_{provider}"; text = "".join(f"line {i}\n" for i in range(40)); cmd = "for i in 1 2 3; do echo out$i; sleep 1; done; echo last"
        s = Session("-N", "-F", "--permission-mode", "default", "--provider", provider, "--base-url", env["NOETA_BASE_URL"] + path); s.wait("ready |")
        call(["Write", {"file_path": lost, "content": "é😀\n" + text}])
        check("arguments are shown while they arrive", s.wait("line 20") and b"    line 39" not in s.txt)
        ok = s.wait("(as shown above)") and s.wait("allow?"); s.idle(); s.send("y\r")
        check("  not again when it asks, or when they are complete", ok and done() and s.output().count("    line 39\n") == 1 and "    é😀\n    line 0\n" in s.output())
        s.send("/mode bypassPermissions\r"); s.wait("| bypass")
        call(["Bash", {"command": cmd}])
        check("output is shown while the command runs", s.wait("| out1") and b"out3" not in s.txt.split(b"echo out$i")[-1])
        check("  and only once", done() and all(s.output().count(f"  | {x}\n") == 1 for x in ("out1", "out2", "out3", "last")))
        call(["Bash", {"command": "echo a1; sleep 2; echo a2"}], ["Bash", {"command": "echo b1; sleep 3; echo b2"}]); done()
        check("two commands at the same time", "* Bash echo b1; sleep 3; echo b2\n  | b1\n" in s.output())
        call(["Edit", {"file_path": lost, "old_string": "line 7\n", "new_string": "SEVEN\n"}]); done()
        call(["Bash", {"command": "rm " + lost}]); done()
        call(["ToolSearch", {"query": "select:mcp__noetty__recover_file,mcp__noetty__search_calls", "max_results": 5}]); done()
        call(["mcp__noetty__search_calls", {"text": "seven"}]); check("search in the log", s.wait("new_string: SEVEN") and done())
        s.send("/mode default\r"); s.wait("| default")
        call(["mcp__noetty__recover_file", {"path": lost}]); ok = done()
        found = re.findall(r"  \| (/\S+/recovered/\S+)", s.output())
        check("recover a file, without a question", ok and found and open(found[0]).read() == "é😀\n" + text.replace("line 7\n", "SEVEN\n") and not os.path.exists(lost))
        s.send("/full\r"); s.wait("when they are ready"); call(["mcp__noetty__search_calls", {"text": "line 1"}]); done(); call(["Bash", {"command": "seq 100 130"}])
        check("/full", s.wait("... 21 more lines") and done())
        s.close(); sid = re.search(r"-r (\w+)", s.output())[1]
    s = Session("-F", "-r", sid); s.wait("-- continued"); check("history is short with -F", "more lines" in s.output()); s.close()
    s = Session("-N", "-M"); s.wait("ready |"); s.send("hello\r"); s.wait("the mock."); s.wait("ready |"); s.close()
    check("-M", "mcp__noetty__" not in json.dumps(log()) and "All earlier work" not in json.dumps(log()))
    s = Session("-N", "-F"); s.wait("ready |"); call(["Bash", {"command": "echo CUTCALL"}])
    check("a call that was cut short", s.wait("trying again)") and done() and s.output().count("  command: echo CUTCALL\n") == 2 and s.output().count("  | CUTCALL\n") == 1); s.close()
    # nothing of ours is needed to go on with the session
    p = subprocess.run([noeta, "-p", "hello", "-r", sid], env={**env, "NOETA_PROVIDER": "anthropic"}, cwd=tmp + "/work", capture_output=True, text=True)
    check("noeta can go on without noetty", p.returncode == 0 and "the mock." in p.stdout)

    script = tmp + "/noeta-script"
    open(script, "w").write("#!/bin/sh\nprintf '\\033[?1049h\\033[1;1Hstart screen\\n' >&2\nsleep 30\n"); os.chmod(script, 0o755)
    s = Session("-N", "-n", script)
    check("a script that drops the arguments is explained", s.wait("must pass on its arguments") and b"start screen" not in s.txt)
    s = Session("-L", "/dev/full/x"); s.idle(); check("bad log directory is fatal", b"fatal" in s.out)
finally:
    mock.kill()
print("FAILED: %d" % failed if failed else "all ok", tmp)
sys.exit(bool(failed))
