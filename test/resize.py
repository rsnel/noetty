#!/usr/bin/env python3
"""Changes the size of a tmux window at random, while text arrives and while a
prompt is typed, and checks that nothing is lost.
usage: resize.py NOETTY NOETA [SEED...]"""
import os, random, re, socket, subprocess, sys, tempfile, time

LINES = ["L%03d" % i + "".join(" w%d.%d" % (i, j) for j in range((i*7) % 23)) for i in range(150)]
PROMPT = "a long prompt that needs more than one line in a narrow window, because it goes on and on and on"

def run(seed, stream, noetty, noeta, port):
    rnd, size = random.Random(seed), [100, 30]
    tmp = tempfile.mkdtemp(prefix="noetty-resize-")
    open(tmp + "/tmux.conf", "w").write("set -g history-limit 50000\n")
    env = dict(os.environ, HOME=tmp, LANG="C.UTF-8", NOETA_BASE_URL=f"http://127.0.0.1:{port}",
               NOETA_API_KEY="k", NOETA_MODEL="claude-sonnet-5-5", NOETA_PROVIDER="anthropic")
    def tmux(*a):
        return subprocess.run(["tmux", "-S", tmp + "/s", "-f", tmp + "/tmux.conf", *a], env=env,
                              capture_output=True, text=True).stdout
    def drag(n):
        for _ in range(n):
            size[0] = max(45, min(140, size[0] + rnd.choice([-6, -3, 0, 3, 6])))
            size[1] = max(10, min(50, size[1] + rnd.choice([-3, -1, 0, 1, 3])))
            tmux("resize-window", "-x", str(size[0]), "-y", str(size[1]))
            time.sleep(rnd.choice([.005, .016, .03, .1]))
    tmux("new-session", "-d", "-x", "100", "-y", "30", "-c", tmp, "sh"); time.sleep(.5)
    tmux("send-keys", "echo shelltext", "Enter"); time.sleep(.3)
    tmux("send-keys", f"{noetty} -n {noeta}", "Enter"); time.sleep(5)
    if stream:
        tmux("send-keys", "NUMS", "Enter"); time.sleep(.6); drag(90); time.sleep(5)
    else:
        tmux("send-keys", "hello", "Enter"); time.sleep(1.5); tmux("send-keys", PROMPT); time.sleep(.3)
        for _ in range(5): drag(12); time.sleep(.6)
    tmux("resize-window", "-x", "200", "-y", "30"); time.sleep(1.5)
    screen = [l.rstrip() for l in tmux("capture-pane", "-pJ", "-S", "-").split("\n")]
    if os.environ.get("RESIZE_DUMP"): open(os.environ["RESIZE_DUMP"] + str(seed), "w").write("\n".join(screen))
    tmux("kill-server")
    status = sum("| context" in l for l in screen)
    if stream:
        missing = [l for l in LINES if l not in screen]
        double = sum(bool(re.match(r"L\d\d\d", l)) for l in screen) - len(LINES)
        ok = not missing and status == 1
        print("ok  " if ok else "FAIL", f"seed {seed}, streaming: {len(missing)} lines missing, "
              f"{double} double, {status} status lines", flush=True)
    else:
        n = [sum(bool(re.match(r"(# |\$ )?shelltext$", l)) for l in screen), screen.count("> hello"), screen.count("> " + PROMPT), status]
        ok = n == [1, 1, 1, 1]
        print("ok  " if ok else "FAIL", f"seed {seed}, typing: {n}", flush=True)
    return ok

if __name__ == "__main__":
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0)); port = s.getsockname()[1]
    mock = subprocess.Popen([sys.executable, os.path.dirname(os.path.abspath(__file__)) + "/mock.py",
                             str(port), "/dev/null"])
    try:
        time.sleep(1)
        seeds = [int(a) for a in sys.argv[3:]] or range(1, 5)
        res = [run(s, stream, sys.argv[1], sys.argv[2], port) for s in seeds for stream in (1, 0)]
    finally:
        mock.kill()
    sys.exit(not all(res))
