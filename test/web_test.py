#!/usr/bin/env python3
"""The API of noeweb, with the real noeta against mock.py, and sessions that go
from noetty to noeweb and back.   usage: web_test.py NOETTY NOEWEB NOETA"""
import http.client, json, os, queue, re, sys, threading, time, signal
here = os.path.dirname(os.path.abspath(__file__))
noeweb = sys.argv[2]
sys.argv = [sys.argv[0], sys.argv[1], sys.argv[3]]
exec(open(here + "/test.py").read().split("\ntry:\n")[0])   # Session, check, mock

with socket.socket() as s:
    s.bind(("127.0.0.1", 0)); web_port = s.getsockname()[1]
os.mkdir(tmp + "/other")
def start(*args):
    p = subprocess.Popen([noeweb, "-p", str(web_port), "-n", noeta, *args], env=env, stdout=subprocess.DEVNULL)
    for _ in range(100):
        try: socket.create_connection(("127.0.0.1", web_port)).close(); return p
        except OSError: time.sleep(0.1)
web = start()
def option(o): return subprocess.run([noeweb, "-p", str(web_port), o], env=env, capture_output=True, text=True).stdout.strip()
key = option("-k")

def ask(path, body=None, method=None, raw=None, **headers):
    c = http.client.HTTPConnection("127.0.0.1", web_port, timeout=20)
    h = {"X-Noeweb-Key": key, "X-Noeweb": "1", **{k.replace("_", "-"): v for k, v in headers.items()}}
    c.request(method or ("GET" if body is None and raw is None else "POST"), path, raw if raw is not None else json.dumps(body) if body is not None else None, {k: v for k, v in h.items() if v})
    r = c.getresponse(); data = r.read()
    return r, json.loads(data) if r.getheader("Content-Type") == "application/json" else data

class Watch(threading.Thread):
    """a browser that looks at a conversation"""
    def __init__(self, s, last=None):
        super().__init__(daemon=True); self.events, self.q, self.id, self.mark = [], queue.Queue(), 0, 0
        self.c = http.client.HTTPConnection("127.0.0.1", web_port)
        self.c.request("GET", "/api/events?s=" + s, headers={"X-Noeweb-Key": key, **({"Last-Event-ID": str(last)} if last else {})})
        self.r = self.c.getresponse(); self.start()
    def run(self):
        name = None
        try:
            while line := self.r.readline():
                k, _, v = line.decode().rstrip("\n").partition(": ")
                if k == "event": name = v
                elif k == "id": self.id = int(v)
                elif k == "data": self.q.put((name, json.loads(v))); name = None
        except (OSError, ValueError, AttributeError): pass
    def wait(self, f, t=20):
        """the first event after the last one that we waited for"""
        end = time.time() + t
        while True:
            while self.mark < len(self.events):
                self.mark += 1
                if f(*self.events[self.mark-1]): return self.events[self.mark-1][1]
            try: self.events.append(self.q.get(timeout=max(end - time.time(), 0.01)))
            except queue.Empty: print("   not seen, the last ones are", json.dumps(self.events[-4:])[-900:]); return None
    def close(self): self.r.fp.raw._sock.shutdown(socket.SHUT_RDWR)
def sub(x): return lambda n, d: isinstance(d, dict) and d.get("subtype") == x
def typ(x): return lambda n, d: isinstance(d, dict) and d.get("type") == x
def answer(text): return lambda n, d: isinstance(d, dict) and d.get("type") == "assistant" and text in json.dumps(d, ensure_ascii=False)
def prompt(s, content): return ask("/api/prompt", {"s": s, "content": content})

try:
    # who may use it
    check("no key", ask("/", X_Noeweb_Key=None)[0].status == 403 and ask("/api/sessions", X_Noeweb_Key="0"*64)[0].status == 403)
    check("the address with the key gives a cookie", (r := ask("/?key=" + key, X_Noeweb_Key=None)[0]).status == 303 and "HttpOnly; SameSite=Strict" in r.getheader("Set-Cookie"))
    cookie = r.getheader("Set-Cookie").split(";")[0]
    check("  that is enough", ask("/", X_Noeweb_Key=None, Cookie="a=b; " + cookie)[0].status == 200 and ask("/", X_Noeweb_Key=None, Cookie=cookie[:-1] + "x")[0].status == 403)
    check("  a wrong one gives nothing", ask("/?key=" + "0"*64, X_Noeweb_Key=None)[0].status == 403)
    check("not from another site", ask("/api/open", {"cwd": tmp + "/work"}, X_Noeweb=None)[0].status == 403)
    check("the key is private", os.stat(tmp + "/home/.local/state/noetty/noeweb.key").st_mode & 0o777 == 0o600 and option("-u").endswith("/?key=" + key))
    r = ask("/")[0]; check("scripts only from us", "script-src 'self'" in r.getheader("Content-Security-Policy") and r.getheader("X-Frame-Options") == "DENY")
    import base64
    def basic(u): return "Basic " + base64.b64encode(u.encode()).decode()
    check("log out", ask("/api/logout", X_Noeweb_Key=None, Authorization=basic("rik:x"))[0].getheader("WWW-Authenticate") == 'Basic realm="noeweb"' and ask("/api/logout", X_Noeweb_Key=None, Authorization=basic("logout:x"))[1] == {"ok": True} and b"logged out" in ask("/api/logout?page=1", X_Noeweb_Key=None)[1])
    check("who am I", ask("/api/me", Authorization=basic("Rik é:a:b"))[1]["user"] == "Rik é")
    # nonsense
    check("nonsense", all(ask("/api/open", raw=x)[0].status == 400 for x in ("", "{", "[]", '"x"')))
    check("  other methods, unknown paths", ask("/", method="DELETE")[0].status == 405 and ask("/nothing")[0].status == 404 and ask("/../steer.py")[0].status == 404 and ask("/api/x", {"s": "x"})[0].status == 409)
    for junk in (b"\r\n\r\n", b"GET\r\n\r\n", b"GET / HTTP/1.1\r\nContent-Length: 99999999999999\r\n\r\n", b"x"*70000, b"POST /api/open HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", b"GET /%zz?key=%&key HTTP/1.1\r\n\r\n"):
        c = socket.create_connection(("127.0.0.1", web_port)); c.settimeout(5)
        try: c.sendall(junk); c.recv(1000)
        except OSError: pass
        c.close()
    check("  still there", web.poll() is None and ask("/api/me")[0].status == 200)
    check("directories", ask(f"/api/dirs?path={tmp}/")[1] == [tmp + "/" + d for d in ("home", "other", "work")] and ask(f"/api/dirs?path={tmp}/wo")[1] == [tmp + "/work"] and ask("/api/dirs?path=~/")[1] == [])
    check("a directory that is not there", "No such file" in ask("/api/open", {"cwd": tmp + "/no"})[1]["error"] and "complete path" in ask("/api/open", {"cwd": "work"})[1]["error"])
    # a conversation
    one = ask("/api/open", {"cwd": tmp + "/work", "mode": "default"})[1]["key"]; w = Watch(one); init = w.wait(sub("init"))
    check("start", init and init["cwd"] == tmp + "/work" and init["permissionMode"] == "default")
    prompt(one, "hello"); check("a prompt", w.wait(sub("prompt"))["content"] == "hello" and w.wait(sub("noetty_taken")) and w.wait(typ("stream_event")) and w.wait(answer("the mock.")) and w.wait(typ("result")))
    time.sleep(1.5)   # the context and the cost come after the result
    w2 = Watch(one); w2.wait(lambda n, d: n == "ready"); check("a second browser sees the same, without the pieces", any(answer("the mock.")(*e) for e in w2.events) and not any(typ("stream_event")(*e) for e in w2.events) and w2.id == w.id)
    w3 = Watch(one, w.id); w3.wait(lambda n, d: n == "ready"); check("  or only what is new", len([e for e in w3.events if e[0] is None]) == 0); w3.close()
    prompt(one, "CALL " + json.dumps([["Bash", {"command": "touch no"}]])); q = w.wait(typ("control_request")); a = {"s": one, "request_id": q["request_id"], "behavior": "deny", "message": "never"}
    check("a question", ask("/api/answer", a)[1] == {"ok": True} and w2.wait(sub("answered"))["behavior"] == "deny" and w.wait(typ("user")) and w.wait(typ("result")) and not os.path.exists(tmp + "/work/no"))
    check("  can be answered once", "already answered" in ask("/api/answer", a)[1]["error"])
    check("only requests that we know", "unknown" in ask("/api/control", {"s": one, "request": {"subtype": "rewind_files"}})[1]["error"])
    ask("/api/control", {"s": one, "request": {"subtype": "set_permission_mode", "mode": "bypassPermissions"}}); w.wait(lambda n, d: n is None and d.get("permissionMode") == "bypassPermissions")
    # two at the same time
    two = ask("/api/open", {"cwd": tmp + "/other", "mode": "bypassPermissions"})[1]["key"]; v = Watch(two); v.wait(sub("init"))
    prompt(one, "CALL " + json.dumps([["Bash", {"command": "sleep 4; echo $PWD"}]])); w.wait(typ("stream_event")) if False else time.sleep(1)
    prompt(two, "CALL " + json.dumps([["Bash", {"command": "echo $PWD"}]])); r = v.wait(typ("user")); v.wait(typ("result"))
    busy = {x["key"]: x["busy"] for x in v.wait(lambda n, d: n == "running" and not [x for x in d if x["key"] == two][0]["busy"])}
    u = w.wait(typ("user")); ok = tmp + "/other" in json.dumps(r) and busy == {one: True, two: False} and tmp + "/work" in json.dumps(u) and w.wait(typ("result")); check("two conversations, each in its directory" + ("" if ok else json.dumps([r, busy, u])), ok)
    prompt(one, "CALL " + json.dumps([["Bash", {"command": "sleep 60"}]])); w.wait(typ("assistant")); time.sleep(0.5); t = time.time(); ask("/api/interrupt", {"s": one}); check("interrupt", w.wait(typ("result")) and time.time() - t < 8)
    # cancel a prompt that waits
    prompt(one, 'CALL [["Bash", {"command": "sleep 4; echo slept"}]]'); w.wait(typ("assistant")); prompt(one, "NOTTHIS"); u = w.wait(sub("prompt"))["uuid"]; prompt(one, "BUTTHIS"); cancel = {"s": one, "request": {"subtype": "noetty_cancel", "prompt": u}}
    ask("/api/control", cancel); check("cancel a waiting prompt", w.wait(sub("noetty_cancelled"))["prompt"] == u and w.wait(sub("noetty_taken"))["prompt"] != u and w.wait(typ("result")))
    ask("/api/control", cancel); check("  only once", w.wait(lambda n, d: typ("control_response")(n, d) and "Too late" in json.dumps(d)))
    # from noeweb to noetty
    sid = init["session_id"]; check("open what is open", ask("/api/open", {"resume": sid})[1]["key"] == one)
    ask("/api/stop", {"s": one}); check("stop", w.wait(sub("ended"))["asked"] and not [x for x in w.wait(lambda n, d: n == "running") if x["key"] == one][0]["busy"])
    ask("/api/stop", {"s": one}); check("  and forget it", w2.wait(lambda n, d: n == "running" and all(x["key"] != one for x in d)) is not None)
    l = subprocess.run([*noetty, "-l"], env=env, capture_output=True, text=True).stdout; check("noetty -l has it", sid in l and "hello" in l)
    s = Session("-r", sid); check("noetty continues it", s.wait("-- continued") and "sleep 60" in s.output() and "the mock." in s.output()); s.send("typed in noetty\r"); s.wait("the mock."); s.wait("ready |"); s.close()
    # and back
    old = ask("/api/sessions")[1]; check("noeweb has the list too", {"id": sid, "cwd": tmp + "/work", "title": "hello"}.items() <= [x for x in old if x["id"] == sid][0].items())
    three = ask("/api/open", {"resume": sid, "cwd": tmp + "/work"})[1]["key"]; w = Watch(three); w.wait(sub("noetty_replayed")); check("noeweb continues it", any(sub("noetty_prompt")(*e) and e[1]["content"] == "typed in noetty" for e in w.events))
    check("something that is not a session", w is not None and (x := ask("/api/open", {"resume": "0"*32})[1]) and (y := Watch(x["key"])) and (e := y.wait(sub("ended"))) and e["status"] and any(sub("stderr")(*e) for e in y.events))
    # the end
    prompt(three, "CALL " + json.dumps([["Bash", {"command": "sleep 60"}]])); w.wait(typ("assistant")); time.sleep(0.5)
    kids = subprocess.run(["pgrep", "-f", tmp], capture_output=True, text=True).stdout.split(); web.send_signal(signal.SIGTERM); check("noeweb stops", web.wait(15) == 0)
    left = [k for k in kids if os.path.exists(f"/proc/{k}/exe") and "noeta" in open(f"/proc/{k}/cmdline").read()]; check("  nothing keeps running", not left)
    check("the key is in no log", not any(key in open(f).read() for f in glob.glob(tmp + "/home/.local/state/noetty/*.jsonl")))
finally:
    mock.kill(); web.poll() is None and web.kill()
print("FAILED: %d" % failed if failed else "all ok", tmp)
sys.exit(bool(failed))
