"""A scripted Anthropic-like endpoint: the reply depends on the last user text."""
import json,sys,time
from http.server import BaseHTTPRequestHandler,ThreadingHTTPServer
n=0
dropped=[]; dropped2=[]
class H(BaseHTTPRequestHandler):
    protocol_version="HTTP/1.1"
    def log_message(s,*a): pass
    def do_GET(s):
        b=b'{"data":[]}'; s.send_response(200); s.send_header("Content-Length",str(len(b))); s.end_headers(); s.wfile.write(b)
    def other(s,req):
        """the two APIs of OpenAI: only CALL, or a fixed answer"""
        chat="messages" in req; items=req["messages"] if chat else req["input"]
        last=items[-1]; done=last.get("role")=="tool" or last.get("type")=="function_call_output"
        texts=[t for m in items if m.get("role")=="user" for t in ([m["content"]] if isinstance(m["content"],str) else [b.get("text","") for b in m["content"]]) if t.startswith("CALL ")]
        done=done or any(m.get("role")=="tool" or m.get("type")=="function_call_output" for m in items[max([i for i,m in enumerate(items) if "CALL " in json.dumps(m) and m.get("role")=="user"],default=0):])
        calls=json.loads(texts[-1][5:]) if texts and not done else []
        s.send_response(200); s.send_header("Content-Type","text/event-stream"); s.send_header("Connection","close"); s.end_headers(); s.close_connection=True
        def ev(d): s.wfile.write(("data: %s\n\n"%json.dumps(d)).encode()); s.wfile.flush()
        def part(d,fin=None): ev({"id":"c%d"%n,"object":"chat.completion.chunk","model":"m","choices":[{"index":0,"delta":d,"finish_reason":fin}]})
        out=[]
        for i,(name,inp) in enumerate(calls):
            j=json.dumps(inp); cid="call_%d"%i   # not unique, as some providers do
            if chat: part({"tool_calls":[{"index":i,"id":cid,"type":"function","function":{"name":name,"arguments":""}}]})
            else: ev({"type":"response.output_item.added","output_index":i,"item":{"type":"function_call","id":"f%d"%i,"call_id":cid,"name":name,"arguments":""}})
            for k in range(0,len(j),6):
                if chat: part({"tool_calls":[{"index":i,"function":{"arguments":j[k:k+6]}}]})
                else: ev({"type":"response.function_call_arguments.delta","item_id":"f%d"%i,"output_index":i,"delta":j[k:k+6]})
                time.sleep(0.02)
            out.append({"type":"function_call","id":"f%d"%i,"call_id":cid,"name":name,"arguments":j,"status":"completed"})
        if not calls:
            if chat: part({"role":"assistant","content":"The tool said: done"})
            else: ev({"type":"response.output_text.delta","output_index":0,"content_index":0,"delta":"The tool said: done"})
            out.append({"type":"message","role":"assistant","id":"m1","status":"completed","content":[{"type":"output_text","text":"The tool said: done","annotations":[]}]})
        if chat: part({},"tool_calls" if calls else "stop"); s.wfile.write(b"data: [DONE]\n\n")
        else: ev({"type":"response.completed","response":{"id":"r%d"%n,"status":"completed","model":"m","output":out,"usage":{"input_tokens":5,"output_tokens":5}}})
    def do_POST(s):
        global n; n+=1
        req=json.loads(s.rfile.read(int(s.headers["Content-Length"])))
        open(sys.argv[2],"a").write(json.dumps({"path":s.path,"key":s.headers.get("x-api-key"),"len":int(s.headers["Content-Length"])})+"\n")
        msgs=req.get("messages",[]); last=msgs[-1] if msgs else {}
        new=msgs[max([i for i,m in enumerate(msgs) if m['role']=='assistant'],default=-1)+1:]
        tr=any(isinstance(m.get('content'),list) and any(b.get('type')=='tool_result' for b in m['content']) for m in new)
        txt=json.dumps(msgs[max([i for i,m in enumerate(msgs) if m["role"]=="assistant"],default=-1)+1:])
        if s.path.endswith(("/chat/completions","/responses")): return s.other(req)
        if "LATE" in txt: time.sleep(3)
        s.send_response(200); s.send_header("Content-Type","text/event-stream"); s.send_header("Transfer-Encoding","chunked"); s.end_headers()
        blocks=[-1]
        def ev(d):
            # every block has its own index
            if d["type"]=="content_block_start": blocks[0]+=1
            if "index" in d: d["index"]=blocks[0]
            b=("event: %s\ndata: %s\n\n"%(d["type"],json.dumps(d))).encode(); s.wfile.write(b"%x\r\n%s\r\n"%(len(b),b)); s.wfile.flush()
        ev({"type":"message_start","message":{"id":"m%d"%n,"type":"message","role":"assistant","model":req.get("model"),"content":[],"stop_reason":None,"stop_sequence":None,"usage":{"input_tokens":10,"output_tokens":1}}})
        def text(t,d=0.0):
            ev({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})
            for w in t: ev({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":w}}); time.sleep(d)
            ev({"type":"content_block_stop","index":0})
        # CALL [[tool, input], ...]: these calls, the input arrives in pieces
        calls=[t[5:] for m in new for b in (m["content"] if isinstance(m.get("content"),list) else [{"text":m.get("content")}]) for t in [b.get("text") or ""] if t.startswith("CALL ")]
        def call_tools(calls):
            for i,(name,inp) in enumerate(calls):
                ev({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tu_%d_%d"%(n,i),"name":name,"input":{}}})
                j=json.dumps(inp)
                for k in range(0,len(j),6): ev({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":j[k:k+6]}}); time.sleep(0.02)
                if "CUTCALL" in j and not dropped2: dropped2.append(1); return 1
                ev({"type":"content_block_stop","index":0})
        def tool(name,inp):
            ev({"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"tu_%d"%n,"name":name,"input":{}}})
            ev({"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":json.dumps(inp)}})
            ev({"type":"content_block_stop","index":0})
        stop="end_turn"
        try:
            def think(t):
                ev({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})
                for w in t: ev({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":w}})
                ev({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"c2ln"}})
                ev({"type":"content_block_stop","index":0})
            if "SECTIONS" in json.dumps(msgs[-6:]) and (tr or "SECTIONS" in txt):
                think(["\n\nfirst I ","think\n\n"] if not tr else ["think again"])
                if tr: text(["\n","\n","the answer","\n\nin two parts\n"])
                else: text(["\n\n"]); tool("Bash",{"command":"echo section","description":"x"}); stop="tool_use"
            elif "STEERED" in txt: text(["I read your message in between."])
            elif "STEPS" in json.dumps(msgs) and "STEERED" not in json.dumps(msgs) and n<400:
                tool("Bash",{"command":"sleep 1; echo step","description":"wait"}); stop="tool_use"
            elif calls and not tr:
                stop="tool_use"
                if call_tools(json.loads(calls[0])): s.close_connection=True; s.connection.close(); return
            elif tr: text(["The tool said: ","done é€😀\n"])
            elif "DOTOOL" in txt: tool("Bash",{"command":"touch made_by_tool && echo \x1b[31mred","description":"make a file"}); stop="tool_use"
            elif "DOASK" in txt: tool("AskUserQuestion",{"questions":[{"question":"Which colour?","header":"Colour","multiSelect":False,"options":[{"label":"Red","description":"warm"},{"label":"Blue","description":"cool"}]}]}); stop="tool_use"
            elif "SLOW" in txt: text(["tick%d "%i for i in range(200)],0.1)
            elif "DROP" in txt and not dropped: dropped.append(1); text(["partial"]); s.close_connection=True; s.connection.close(); return
            elif "NUMS" in txt:   # for resize.py
                from resize import LINES
                all="\n".join(LINES)+"\n"; text([all[i:i+9] for i in range(0,len(all),9)],0.004)
            elif "MARKDOWN" in txt:
                md=open(__file__.replace("mock.py","md.txt")).read(); text([md[i:i+3] for i in range(0,len(md),3)],0.001)
            elif "STALL" in txt:
                ev({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})
                for w in ["before ","after"]:
                    ev({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":w}}); time.sleep(7 if w=="before " else 0)
                ev({"type":"content_block_stop","index":0})
            elif "BIG" in txt: text(["line %d of a long answer\n"%i for i in range(3000)])
            else: text(["Hello ","from \x1b]52;c;ZXZpbA==\x07","the mock."])
            ev({"type":"message_delta","delta":{"stop_reason":stop,"stop_sequence":None},"usage":{"output_tokens":5}}); ev({"type":"message_stop"}); s.wfile.write(b"0\r\n\r\n")
        except OSError: pass
ThreadingHTTPServer(("127.0.0.1",int(sys.argv[1])),H).serve_forever()
