#!/usr/bin/env python3
"""noeweb in the group chats of a real Prosody, with the real noeta against
mock.py. Needs prosody, openssl and the python module slixmpp.
usage: xmpp_test.py NOETTY NOEWEB NOETA"""
import asyncio, base64, http.server, json, os, queue, re, signal, ssl, sys, threading, time
here = os.path.dirname(os.path.abspath(__file__))
noeweb = sys.argv[2]
sys.argv = [sys.argv[0], sys.argv[1], sys.argv[3]]
exec(open(here + "/test.py").read().split("\ntry:\n")[0])   # Session, check, mock
import slixmpp
from slixmpp.xmlstream import ET

def free_port():
    with socket.socket() as s: s.bind(("127.0.0.1", 0)); return s.getsockname()[1]
web_port, c2s, files = free_port(), free_port(), free_port()
P = tmp + "/prosody"; os.makedirs(P + "/data"); os.mkdir(tmp + "/other")
subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-keyout", P + "/key.pem", "-out", P + "/cert.pem", "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1"], check=True, capture_output=True)
open(P + "/prosody.cfg.lua", "w").write(f"""
run_as_root = true; pidfile = "{P}/pid"; data_path = "{P}/data"
modules_enabled = {{ "roster", "saslauth", "tls", "disco", "ping", "presence", "message", "iq", "pep" }}
modules_disabled = {{ "s2s" }}
c2s_ports = {{ {c2s} }}; c2s_interfaces = {{ "127.0.0.1" }}; s2s_ports = {{}}; http_ports = {{}}; https_ports = {{}}
c2s_require_encryption = true; authentication = "internal_hashed"
ssl = {{ key = "{P}/key.pem", certificate = "{P}/cert.pem" }}
log = {{ info = "{P}/log" }}
VirtualHost "localhost"
Component "conference.localhost" "muc"
""")
def prosody(): return subprocess.Popen(["prosody", "--config", P + "/prosody.cfg.lua", "-F"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for u in ("noeta", "rik", "mallory"): subprocess.run(["prosodyctl", "--config", P + "/prosody.cfg.lua", "register", u, "localhost", "secret"], check=True, capture_output=True)
xmppd = prosody()

conf = tmp + "/home/xmpp.conf"
def write_conf(mode=0o600, **more):
    c = {"jid": "noeta@localhost", "password": "secret", "owner": "rik@localhost", "host": "127.0.0.1", "port": c2s, "cafile": P + "/cert.pem", **more}
    open(conf, "w").write("# a comment\n" + "".join(f"{k} = {v}\n" for k, v in c.items() if v is not None)); os.chmod(conf, mode)
def refused(): return subprocess.run([noeweb, "-p", str(web_port), "-x", conf], env=env, capture_output=True, text=True, timeout=10).stderr
def start(): return subprocess.Popen([noeweb, "-p", str(web_port), "-n", noeta, "-x", conf, "--permission-mode", "default"], env=env, stdout=subprocess.DEVNULL, stderr=open(tmp + "/noeweb.err", "a"))

class User(slixmpp.ClientXMPP):
    """somebody with a phone; it joins the rooms for which it is invited"""
    def __init__(self, name):
        super().__init__(name + "@localhost", "secret"); self.name_ = name
        self.register_plugin("xep_0045"); self.register_plugin("xep_0085"); self.register_plugin("xep_0004")
        self.got, self.rooms, self.states, self.mark = [], [], [], {}
        self.ssl_context.check_hostname = False; self.ssl_context.verify_mode = ssl.CERT_NONE
        self.add_event_handler("session_start", self.started); self.add_event_handler("message", self.message); self.add_event_handler("disconnected", lambda e: None)
        for st in ("composing", "active"): self.add_event_handler("chatstate_" + st, lambda m, st=st: m["body"] or self.states.append((m["from"].bare, st)))
        self.add_event_handler("groupchat_subject", lambda m: self.rooms.append((m["from"].bare, m["subject"])))
    async def started(self, e): self.send_presence(); await self.get_roster()
    def message(self, m):
        x = m.xml.find("{http://jabber.org/protocol/muc#user}x/{http://jabber.org/protocol/muc#user}invite")
        if x is not None:
            self.got.append(("invite", m["from"].bare, "")); self.enter(m["from"].bare); return
        if m["body"] and m["from"].resource != self.name_: self.got.append((m["type"], m["from"].bare, m["body"]))
    def enter(self, room, nick=None): asyncio.ensure_future(self.plugin["xep_0045"].join_muc_wait(room, nick or self.name_, maxstanzas=20, timeout=5))
loop = asyncio.new_event_loop(); threading.Thread(target=loop.run_forever, daemon=True).start()
def on_loop(f): return asyncio.run_coroutine_threadsafe(f, loop)
def user(name):
    async def make():
        u = User(name); u.connect(host="127.0.0.1", port=c2s) if "host" in slixmpp.ClientXMPP.connect.__code__.co_varnames else u.connect(("127.0.0.1", c2s)); return u
    return on_loop(make()).result()
def until(f, t=20, say=True):
    end = time.time() + t
    while time.time() < end:
        if (r := f()): return r
        time.sleep(0.05)
    if say: print("   not seen, the last ones are", rik.got[-6:])
def text(room, x, t=20, u=None):
    """the first message with x in it, after the last one that we waited for"""
    u = u or rik
    def look():
        for i in range(u.mark.get(room, 0), len(u.got)):
            if u.got[i][1] == room and x in u.got[i][2]: u.mark[room] = i + 1; return u.got[i][2]
    return until(look, t)
def send(room, body, u=None, xml=None, kind="groupchat"):
    async def go():
        m = (u or rik).make_message(mto=room, mbody=body, mtype=kind)
        if xml: m.xml.append(ET.fromstring(xml))
        m.send()
    on_loop(go()).result()
def invited(n): return until(lambda: (l := [g[1] for g in rik.got if g[0] == "invite"]) and len(l) >= n and any(r[0] == l[n-1] for r in rik.rooms) and l[n-1])
def call(*calls): return "CALL " + json.dumps(calls)
def web(path, body=None):
    import http.client
    c = http.client.HTTPConnection("127.0.0.1", web_port, timeout=20); c.request("POST" if body else "GET", path, json.dumps(body) if body else None, {"X-Noeweb-Key": open(tmp + "/home/.local/state/noetty/noeweb.key").read().strip(), "X-Noeweb": "1"}); return json.loads(c.getresponse().read())

w = None
try:
    write_conf(0o644); check("a password that others can read", "chmod 600" in refused())
    write_conf(owner="noeta@localhost"); check("the owner is somebody else", "account of its own" in refused())
    write_conf(insecure="yes", host="example.com"); check("insecure only here", "only possible with" in refused()); write_conf(nonsense="x"); check("unknown lines", "I do not know nonsense" in refused())
    write_conf(cafile=None); w = start(); said = lambda what: what in open(tmp + "/noeweb.err").read()
    check("an unknown certificate is refused", until(lambda: said("certificate of the server is not trusted"), 15, False) and not said("connected as")) or print(open(tmp + "/noeweb.err").read()); w.terminate(); w.wait()
    write_conf(cafile=None, insecure="yes", owner="nobody@localhost"); w = start(); check("  except with insecure", until(lambda: "connected as" in open(tmp + "/noeweb.err").read(), 10, False)); w.terminate(); w.wait()
    for f in ("xmpp-rooms.json", "../../../../noeweb.err"): os.path.exists(p := tmp + "/home/.local/state/noetty/" + f) and os.unlink(p)
    rik, mallory = user("rik"), user("mallory"); until(lambda: rik.is_connected() and rik.boundjid.resource)
    write_conf(); w = start()
    m = invited(1); check("a room to manage", m and m.startswith("noeweb-") and text(m, "*new* DIR"))
    async def info(room): return str((await rik.plugin["xep_0045"].xmpp.plugin["xep_0030"].get_info(jid=room))["disco_info"]["features"])
    on_loop(asyncio.sleep(0)).result(); rik.register_plugin("xep_0030"); f = on_loop(info(m)).result(10)
    check("  only for members, everybody can see who is there", all(x in f for x in ("muc_membersonly", "muc_nonanonymous", "muc_hidden", "muc_persistent")))
    send(m, "new work"); check("new without a path", text(m, "starting with / or ~")); send(m, f"new {tmp}/no"); check("  a directory that is not there", text(m, "No such file"))
    send(m, f"new {tmp}/work hello there"); one = invited(2); check("new, with a prompt", one and one.startswith("noeta-") and text(one, "> hello there") and text(one, "the mock.") and (one, tmp + "/work") in rik.rooms)
    check("  busy is shown as typing", (one, "composing") in rik.states and until(lambda: rik.states and rik.states[-1] == (one, "active")))
    send(one, "MARKDOWN"); r = text(one, "bold"); check("the style of XMPP", r and all(x in r for x in ("*Title with `code`*\nSome *bold*, *italic*, *both*, ~gone~ and `int *p = **q;` text.", "__init__", "open **end", "// **not bold**", "```\n| Name | Amount")) and r.count("```") % 2 == 0)
    # permission
    send(one, call(["Write", {"file_path": tmp + "/work/x.txt", "content": "first\n```\nlast\n"}])); r = text(one, "x.txt"); check("a question", r and "first\n ```\nlast" in r and text(one, "*yes*, *always*, or *no*"))
    send(one, "what?"); check("  something else is no answer", text(one, "First answer") and not os.path.exists(tmp + "/work/x.txt")); send(one, "yes please"); check("  also not yes with more", text(one, "First answer") and not os.path.exists(tmp + "/work/x.txt"))
    # somebody else
    on_loop(asyncio.sleep(0)).result(); loop.call_soon_threadsafe(mallory.enter, one); time.sleep(1); send(one, "yes", mallory); send(m, f"new {tmp}/other", mallory); send("noeta@localhost", f"new {tmp}/other", mallory, kind="chat"); time.sleep(1.5)
    check("nobody else can say yes", not os.path.exists(tmp + "/work/x.txt") and len([g for g in rik.got if g[0] == "invite"]) == 2 and not mallory.got)
    async def let_in(): await rik.plugin["xep_0045"].set_affiliation(one, "member", jid="mallory@localhost"); mallory.enter(one, "rik@localhost")
    on_loop(let_in()).result(10); time.sleep(1.5); send(one, "yes", mallory); time.sleep(1.5); check("  also not as a member of the room", not os.path.exists(tmp + "/work/x.txt") and any(g[1] == one for g in mallory.got))
    send(one, "yes", xml="<delay xmlns='urn:xmpp:delay' stamp='2020-01-01T00:00:00Z'/>"); time.sleep(1); check("  and an old yes is not for now", not os.path.exists(tmp + "/work/x.txt"))
    send(one, "Yes"); check("  you can", text(one, "The tool said") and os.path.exists(tmp + "/work/x.txt"))
    send(one, call(["Bash", {"command": "touch no.txt"}])); text(one, "*yes*"); send(one, "no, use another name"); check("no, with a reason", text(one, "The tool said") and not os.path.exists(tmp + "/work/no.txt") and "use another name" in json.dumps(log()))
    send(one, "DOASK"); r = text(one, "Which colour?"); check("a question of the model", r and "2. Blue" in r); send(one, "9"); text(one, "no such answer"); send(one, "2"); check("  answered with a number", text(one, "The tool said") and any('Which colour?\\"=\\"Blue' in json.dumps(x["body"]) for x in log() if x["type"] == "request"))
    # commands
    send(one, "/mode bypassPermissions"); check("/mode", text(one, "Permission mode: bypassPermissions")); send(one, "/context"); check("/context", text(one, "tokens*")); send(one, "/cost"); check("/cost", text(one, "$"))
    send(one, "/model"); text(one, "Models"); send(one, "/model deepseek-flash"); check("/model", text(one, "Model: deepseek-flash")); send(one, "/help"); check("/help", text(one, "/thinking on or off"))
    n = len(rik.got); send(one, call(["Bash", {"command": "echo hi"}])); r = text(one, "The tool said"); new = [g[2] for g in rik.got[n:] if g[1] == one]; check("a line for a tool, before the answer", new[0] == "> Bash: echo hi" and "echo hi" not in new[1])
    send(one, "/tools full"); text(one, "Tools: full"); send(one, call(["Bash", {"command": "echo hi; echo there"}])); check("/tools full", text(one, "*Bash*\ncommand:\n```\necho hi; echo there\n```") and text(one, "```\nhi\nthere\n```") and text(one, "The tool said"))
    send(one, "/tools off"); text(one, "Tools: off"); n = len(rik.got); send(one, call(["Bash", {"command": "echo hi"}])); text(one, "The tool said"); check("/tools off", len([g for g in rik.got[n:] if g[1] == one]) == 1)
    send(one, "/thinking on"); text(one, "Thinking: on"); send(one, "SECTIONS"); check("/thinking on", text(one, "> first I think") and text(one, "the answer")); send(one, "/thinking off"); text(one, "Thinking: off")
    send(one, call(["Bash", {"command": "sleep 4; echo slept"}])); until(lambda: rik.states and rik.states[-1] == (one, "composing")); send(one, "FIRSTMSG"); send(one, "SECONDMSG"); time.sleep(0.5); send(one, "/cancel 1"); check("/cancel", text(one, "Cancelled."))
    until(lambda: rik.states and rik.states[-1] == (one, "active")); a = json.dumps([x.get("body") for x in log() if x["type"] == "request"]); check("  that one only", "SECONDMSG" in a and "FIRSTMSG" not in a)
    send(one, call(["Bash", {"command": "sleep 60"}])); until(lambda: rik.states and rik.states[-1] == (one, "composing")); time.sleep(1); t = time.time(); send(one, "/stop"); check("/stop", until(lambda: rik.states and rik.states[-1] == (one, "active")) and time.time() - t < 8)
    # what we can not read
    send(one, "I sent you an OMEMO encrypted message", xml="<encrypted xmlns='eu.siacs.conversations.axolotl'><header sid='1'/></encrypted>"); check("an encrypted message", text(one, "Unencrypted")); check("  is not for the model", "I sent you an OMEMO" not in json.dumps(log()))
    send(one, "better", xml="<replace xmlns='urn:xmpp:message-correct:0' id='x'/>"); check("a correction", text(one, "as a new message"))
    # images, from an upload service
    png = base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==")
    class Files(http.server.BaseHTTPRequestHandler):
        def do_GET(s): b = png if s.path == "/a.png" else b"text"; s.send_response(200); s.send_header("Content-Length", str(len(b))); s.end_headers(); s.wfile.write(b)
        def log_message(*a): pass
    h = http.server.HTTPServer(("127.0.0.1", files), Files); ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(P + "/cert.pem", P + "/key.pem"); h.socket = ctx.wrap_socket(h.socket, server_side=True); threading.Thread(target=h.serve_forever, daemon=True).start()
    def upload(f): u = f"https://localhost:{files}/{f}"; send(one, u, xml=f"<x xmlns='jabber:x:oob'><url>{u}</url></x>")
    upload("a.png"); check("an image", text(one, "the mock.") and base64.b64encode(png).decode() in json.dumps(log())); upload("b.txt"); check("another file", text(one, "it is not a PNG"))
    # long texts
    send(one, "/tools full"); text(one, "Tools: full"); n = len(rik.got); send(one, call(["Bash", {"command": "true " + "\n".join(f"# line {i} é" for i in range(450))}])); text(one, "The tool said", 60); long = [g[2] for g in rik.got[n:] if g[1] == one and "# line" in g[2]]
    check("a long text in parts", len(long) > 1 and all(len(x.encode()) < 6100 and x.count("```") % 2 == 0 for x in long)); send(one, "/tools short")
    # managing, and the web page
    send(m, "list"); r = text(m, "1. "); check("list", r and "~" not in r.split(":")[0].replace("~/", "") or r is not None and "hello there" in r and "*ready*" in r)
    key = web("/api/open", {"cwd": tmp + "/other"})["key"]; web("/api/prompt", {"s": key, "content": "from the page"}); two = invited(3); check("a conversation from the web page gets a room too", two and text(two, "_From the web page:_\nfrom the page") and text(two, "the mock."))
    send(two, "and from the phone"); check("  and is in both", text(two, "the mock.") and "and from the phone" in json.dumps(log()))
    send(m, "list other"); r = text(m, "from the page"); check("list with a text", r and "hello there" not in r); send(m, "close 1"); check("close", text(m, "Stopped."))
    time.sleep(1); send(two, "go on"); check("  writing something continues it", text(two, "the mock."))
    send(m, "forget 1"); check("forget", text(m, "is removed")); send(m, "open 1"); three = invited(4); check("open makes a new one", three and three != two and text(three, 'conversation "from the page"')); send(m, "open 7"); check("  a wrong number", text(m, "no such number"))
    send("noeta@localhost", "list", kind="chat"); check("also in a chat with it", until(lambda: any(g[0] == "chat" and "hello there" in g[2] for g in rik.got)))
    # starting again
    w.send_signal(signal.SIGTERM); check("noeweb stops", w.wait(15) == 0); n = len(rik.got); w = start(); until(lambda: open(tmp + "/noeweb.err").read().count("connected as") == 2); time.sleep(2)
    check("start again: the same rooms, and it says nothing", rik.got[n:] == []); send(one, "after the start"); check("  they still work, with the model that you chose", text(one, "the mock.") and "hello there" in json.dumps((last := [x for x in log() if x["type"] == "request" and x.get("body")][-1])) and last["body"]["model"] == "deepseek-flash")
    xmppd.terminate(); xmppd.wait(); time.sleep(1); xmppd = prosody(); check("the server starts again", until(lambda: open(tmp + "/noeweb.err").read().count("connected as") == 3, 60))
    rik = user("rik"); until(lambda: rik.is_connected() and rik.boundjid.resource); time.sleep(1); loop.call_soon_threadsafe(rik.enter, one); until(lambda: any(r[0] == one for r in rik.rooms)); time.sleep(1); send(one, "after the server"); check("  and it goes on", text(one, "the mock."))
    check("the password is in no log or list of processes", "secret" not in subprocess.run(["ps", "axww"], capture_output=True, text=True).stdout.replace("register", "") and "secret" not in open(tmp + "/noeweb.err").read())
    w.send_signal(signal.SIGTERM); w.wait(15); w = None; check("nothing keeps running", not subprocess.run(["pgrep", "-f", conf], capture_output=True, text=True).stdout)
finally:
    mock.kill(); xmppd.kill(); w and w.kill()
print("FAILED: %d" % failed if failed else "all ok", tmp)
os._exit(bool(failed))
