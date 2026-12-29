/* app.js - part of noeweb (GPLv3 or later) */
"use strict";

const $ = id => document.getElementById(id);

function el(tag, cls, ...children) {
	const e = document.createElement(tag);
	if (cls) e.className = cls;
	e.append(...children);
	return e;
}

/* what is remembered in this browser, if it allows that */
const store = {
	get(key, otherwise) { try { return localStorage.getItem("noeweb-" + key) ?? otherwise; } catch { return otherwise; } },
	set(key, value) { try { localStorage.setItem("noeweb-" + key, value); } catch {} },
};

async function post(path, body) {
	let r, j = {};
	try {
		r = await fetch("api/" + path, { method: "POST", headers: { "Content-Type": "application/json", "X-Noeweb": "1" },
			body: JSON.stringify(body) });
		j = await r.json();
	} catch {}
	if (!r) throw new Error("No connection with noeweb.");
	if (!r.ok) throw new Error(j.error ?? `The server answered ${r.status} ${r.statusText}`);
	return j;
}

let home = "", running = [], earlier = [], current = null, events = null;

function short(path) {
	return home && (path === home || path.startsWith(home + "/"))?"~" + path.slice(home.length):path;
}

function when(seconds) {
	const d = new Date(1000*seconds), today = new Date();
	const time = d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
	return d.toDateString() === today.toDateString()?time:d.toLocaleDateString();
}

/* ---- the list of conversations ---- */

function sessionButton(s, state) {
	const name = el("span", "name", s.title || "New conversation");
	const dir = el("span", "", "\u200e" + short(s.cwd) + "\u200e");
	const button = el("button", "session", name, el("span", "meta", dir, state));
	button.type = "button";
	button.title = s.cwd;
	return el("li", "", button);
}

function showLists() {
	const filter = $("filter").value.trim().toLowerCase();
	const fits = s => !filter || (s.title + "\n" + s.cwd).toLowerCase().includes(filter);
	const active = new Set(running.filter(s => !s.ended).map(s => s.id));
	const now = running.filter(fits), old = earlier.filter(s => !active.has(s.id) && fits(s)).slice(0, 300);

	$("running").replaceChildren(...now.map(s => {
		const state = s.ended?el("span", "", "stopped"):s.asks?el("span", "question", "question"):
			s.busy?el("span", "busy", "busy"):el("span", "", "ready");
		const li = sessionButton(s, state), button = li.firstChild;
		button.addEventListener("click", () => open(s.key));
		if (current?.key === s.key) button.setAttribute("aria-current", "true");
		return li;
	}));
	$("earlier").replaceChildren(...old.map(s => {
		const li = sessionButton(s, el("span", "", when(s.used)));
		li.firstChild.addEventListener("click", () => resume(s.id, s.cwd));
		return li;
	}));
	$("running-head").hidden = !now.length;
	$("earlier-head").hidden = !old.length;
	$("no-sessions").hidden = now.length + old.length > 0;
	if (filter && !$("no-sessions").hidden) $("no-sessions").textContent = "Nothing fits the filter.";
	else $("no-sessions").textContent = "No conversations yet.";

	const asks = running.filter(s => s.asks).length;
	document.title = (asks?`(${asks}?) `:"") + ((current && $("title").textContent) || "noeweb");
}

async function loadEarlier() {
	try {
		const r = await fetch("api/sessions");
		if (r.ok) earlier = await r.json();
	} catch {}
	showLists();
}

function setRunning(list) {
	const ended = running.some(s => !s.ended && !list.some(t => t.key === s.key && !t.ended));
	running = list;
	const s = list.find(s => current && (s.key === current.key || (s.id === current.key && !s.ended)));
	if (s) {
		current.key = s.key;	// a page that is loaded again only knows the id
		$("title").textContent = s.title || "New conversation";
		$("cwd").textContent = short(s.cwd);
		$("cwd").title = s.cwd;
		// so that a reload, or another browser, finds it
		if (s.id && !s.ended) history.replaceState(null, "", "#" + s.id);
	}
	showLists();
	if (ended) loadEarlier();
}

function showSide(show) {
	document.body.classList.toggle("show-side", show);
	$("shade").hidden = !show;
	$("menu").setAttribute("aria-expanded", show);
}

/* ---- connection ---- */

function connect(key) {
	events?.close();
	const es = events = new EventSource("api/events?s=" + encodeURIComponent(key ?? ""));
	es.onopen = () => { $("offline").hidden = true; };
	es.onerror = () => {
		if (es !== events) return;
		$("offline").hidden = false;
		// the browser tries again by itself, except after an answer that is an error
		if (es.readyState === EventSource.CLOSED) setTimeout(() => {
			if (es !== events) return;
			current?.reset();
			connect(key);
		}, 3000);
	};
	es.onmessage = e => { if (es === events) current?.handle(JSON.parse(e.data)); };
	es.addEventListener("ready", () => { if (es === events) current?.ready(); });
	es.addEventListener("running", e => { if (es === events) setRunning(JSON.parse(e.data)); });
	es.addEventListener("gone", () => { if (es === events) current?.gone(); });
}

function open(key) {
	showSide(false);
	if (current?.key === key) return;
	const old = drafts.get(key);
	if (current) drafts.set(current.key, { text: $("prompt").value, images });
	drafts.delete(key);
	current = new Talk(key);
	images = old?.images ?? [];
	$("prompt").value = old?.text ?? "";
	showImages();
	growPrompt();
	$("empty").hidden = true;
	document.querySelector("footer").hidden = $("close").hidden = false;
	setRunning(running);
	connect(key);
	if (matchMedia("(pointer: fine)").matches) $("prompt").focus();
}

async function resume(id, cwd) {
	try {
		open((await post("open", { resume: id, cwd })).key);
	} catch (e) {
		if (!cwd) throw e;
		alert(`This conversation cannot be continued: ${e.message}`);
	}
}

const drafts = new Map();

/* ---- a conversation ---- */

/* the arguments of a tool arrive in pieces, close what is still open */
function partialJson(s) {
	const stack = [];
	let string = false, i = 0;
	for (; i < s.length; i++) {
		const c = s[i];
		if (string) {
			if (c === "\\") {
				const n = s[i+1] === "u"?6:2;
				if (i + n > s.length) break;
				i += n - 1;
			} else if (c === '"') string = false;
		} else if (c === '"') string = true;
		else if (c === "{") stack.push("}");
		else if (c === "[") stack.push("]");
		else if (c === "}" || c === "]") stack.pop();
	}
	s = s.slice(0, i) + (string?'"':"");
	const end = stack.reverse().join("");
	// it can stop after a key, or in a word like true
	for (const t of [s, s + ":null", s + "null", s.replace(/,\s*$/, ""), s.replace(/,?\s*"[^"]*"\s*:?\s*$/, ""), s.replace(/[^,:[{]*$/, "null")]) {
		try { return JSON.parse(t + end); } catch {}
	}
	return null;
}

const toolTitle = input => {
	for (const k of ["command", "file_path", "path", "pattern", "query", "url", "description", "text", "call"])
		if (typeof input?.[k] === "string") return input[k].split("\n")[0].slice(0, 300);
	return "";
};

function showInput(box, input) {
	box.replaceChildren();
	const add = (name, value) => {
		const text = typeof value === "string"?value:JSON.stringify(value, null, 2);
		box.append(el("div", "arg-name", name),
			el("pre", name === "old_string"?"old":name === "new_string"?"new":"", text ?? ""));
	};
	for (const [name, value] of Object.entries(input ?? {})) {
		// MultiEdit
		if (name === "edits" && Array.isArray(value)) for (const e of value) for (const [n, v] of Object.entries(e ?? {})) add(n, v);
		else add(name, value);
	}
}

class Tool {
	constructor(name, input) {
		this.title = el("span", "tool-title");
		this.state = el("span", "tool-state");
		this.args = el("div");
		this.result = el("div", "result");
		this.result.hidden = true;
		this.root = el("details", "item tool", el("summary", "", el("span", "tool-name", name.replace(/^mcp__(.*?)__/, "$1: ")),
			this.title, this.state), el("div", "tool-body", this.args, this.result));
		this.root.open = $("show-tools").value === "full";
		this.setInput(input);
	}
	setInput(input) {
		const title = toolTitle(input);
		this.title.textContent = short(title);
		this.title.title = title;
		showInput(this.args, input);
	}
	setState(cls, text) {
		this.root.classList.remove("running", "failed");
		if (cls) this.root.classList.add(cls);
		this.state.textContent = text;
	}
	addOutput(text, missing) {
		this.result.hidden = false;
		if (!this.output) this.result.append(this.output = el("pre"));
		if (missing) this.output.append("\n(some output is not shown)\n");
		this.output.append(text);
	}
	setResult(block) {
		this.setState(block.is_error?"failed":"", block.is_error?"failed":"");
		this.output = null;
		this.result.replaceChildren();
		for (const b of typeof block.content === "string"?[{ type: "text", text: block.content }]:block.content ?? []) {
			if (b.type === "image" && b.source?.type === "base64") this.result.append(picture(b));
			else this.result.append(el("pre", "", b.type === "text"?b.text:`(${b.type})`));
		}
		this.result.hidden = !this.result.textContent && !this.result.querySelector("img");
	}
}

function picture(block) {
	const img = el("img");
	if (/^image\/(png|jpeg|gif|webp)$/.test(block.source.media_type)) img.src = `data:${block.source.media_type};base64,${block.source.data}`;
	img.alt = "image";
	return img;
}

const tokens = n => n < 1000?`${n}`:n < 1e6?`${(n/1000).toFixed(n < 1e5?1:0)}k`:`${(n/1e6).toFixed(1)}M`;

class Talk {
	constructor(key) {
		this.key = key;
		this.reset();
	}

	reset() {
		this.calls = new Map();		// id -> Tool
		this.live = new Map();		// what the model is writing now
		this.waiting = new Map();	// uuid -> content
		this.asks = new Map();		// request_id -> element
		this.info = {};
		this.commands = [];
		this.models = [];
		this.net = null;
		this.busy = this.replaying = this.ended = false;
		this.steer = true;
		this.loading = true;
		this.stick = true;
		$("talk").replaceChildren();
		$("asks").replaceChildren();
		$("waiting").replaceChildren();
		$("send").disabled = false;
		this.showStatus();
	}

	/* everything from before is in */
	ready() {
		this.loading = false;
		this.stick = true;
		this.scroll();
		this.showStatus();
		find.update();
	}

	gone() {
		// noeweb was started again, or somebody removed it
		const id = location.hash.slice(1);
		this.loading = false;
		this.ended = true;
		this.notice("This conversation is not running anymore.", true);
		if (id) this.offerResume(id);
		this.showStatus();
	}

	offerResume(id) {
		const button = el("button", "", "Continue"), cwd = running.find(s => s.key === this.key)?.cwd ?? earlier.find(s => s.id === id)?.cwd;
		button.type = "button";
		button.addEventListener("click", () => resume(id, cwd ?? "~"));
		this.add(el("div", "item", button));
	}

	add(e) {
		$("talk").append(e);
		this.changed();
		return e;
	}

	changed() {
		if (this.pending || this.loading) return;
		this.pending = requestAnimationFrame(() => {
			this.pending = 0;
			this.scroll();
			find.later();
		});
	}

	scroll() {
		if (this.stick) $("scroll").scrollTop = $("scroll").scrollHeight;
		$("down").hidden = this.stick;
	}

	notice(text, error) {
		return this.add(el("div", "item notice" + (error?" error":""), text));
	}

	addPrompt(content) {
		const e = el("div", "item prompt");
		if (typeof content === "string") e.append(content);
		else for (const b of content ?? []) e.append(b.type === "image"?picture(b):b.text ?? "");
		this.add(e);
	}

	addText(text) {
		const e = el("div", "item answer");
		Markdown(text, e);
		return this.add(e);
	}

	addThinking(text) {
		const body = el("div", "text", text.trim()), e = el("details", "item thinking", el("summary", "", "Thinking"), body);
		e.open = true;
		e.body = body;
		return this.add(e);
	}

	/* -- while the model writes -- */

	liveClear() {
		for (const l of this.live.values()) {
			clearTimeout(l.timer);
			l.element.remove();
		}
		this.live.clear();
	}

	/* a part of block number index; drawing it is not needed for every letter */
	livePart(index, kind, text, name) {
		let l = this.live.get(index);
		if (l && l.kind !== kind) l = null;
		if (!l) {
			l = { kind, text: "" };
			if (kind === "tool") {
				l.tool = new Tool(name || "tool", {});
				l.tool.setState("running", "writing");
				l.element = this.add(l.tool.root);
			} else l.element = kind === "thinking"?this.addThinking(""):this.addText("");
			this.live.set(index, l);
		}
		l.text += text;
		l.timer ??= setTimeout(() => {
			l.timer = undefined;
			if (kind === "thinking") l.element.body.textContent = l.text.trim();
			else if (kind === "text") Markdown(l.text, l.element);
			else {
				const input = partialJson(l.text);
				if (input) l.tool.setInput(input);
			}
			this.changed();
		}, Math.min(80 + l.text.length/200, 1000));
	}

	/* -- messages -- */

	handle(msg) {
		const f = this["on_" + msg.type];
		if (f) f.call(this, msg);
		this.showStatus();
	}

	on_noeweb(msg) {
		switch (msg.subtype) {
		case "prompt":
			if (!this.steer) this.addPrompt(msg.content);
			else {
				this.waiting.set(msg.uuid, msg.content);
				this.showWaiting();
			}
			if (!this.loading) this.stick = true;
			break;
		case "answered": {
			this.asks.get(msg.request_id)?.remove();
			this.asks.delete(msg.request_id);
			if (msg.behavior === "deny") this.notice("Not allowed.");
			break;
		}
		case "stderr":
			this.notice(msg.text);
			break;
		case "ended":
			this.ended = true;
			this.busy = false;
			this.net = null;
			this.liveClear();
			this.notice(msg.asked?"This conversation is stopped.":`noeta stopped (status ${msg.status}).`, !msg.asked);
			if (this.info.session) this.offerResume(this.info.session);
		}
	}

	on_noeweb_start(msg) {
		this.info.log = msg.log;
		this.info.origin = msg.origin;
	}

	on_noeweb_net(msg) { this.net = msg; }

	on_noeweb_trouble(msg) { this.notice(msg.text, true); }

	on_system(msg) {
		switch (msg.subtype) {
		case "init":
			this.info.session = msg.session_id;
			this.info.model = msg.model;
			this.info.mode = msg.permissionMode;
			this.commands = (msg.slash_commands ?? []).map(c => "/" + c);
			this.steer = !!msg.noetty_steer;
			this.replaying = !!msg.noetty_replay;
			this.notice(`noeta ${msg.claude_code_version} with ${msg.model} at ${this.info.origin}\nLog: ${this.info.log}`);
			if (msg.noetty_old_model && msg.noetty_old_model !== msg.model) this.notice(`This session used ${msg.noetty_old_model} before.`, true);
			if (!this.steer) this.taken();
			break;
		case "status":
			if (msg.permissionMode && !this.replaying) this.info.mode = msg.permissionMode;
			break;
		case "local_command_output": case "informational":
			this.notice(msg.content);
			break;
		case "noetty_prompt":
			this.addPrompt(msg.content);
			this.lastAt = msg.at;
			break;
		case "noetty_replayed":
			this.replaying = false;
			if (this.lastAt) this.notice(`Continued, the last prompt was at ${new Date(1000*this.lastAt).toLocaleString()}.`);
			break;
		case "noetty_taken":
			this.taken(msg.prompt);
			this.busy = true;
			break;
		case "noetty_refused":
			this.taken(msg.prompt);
			this.busy = msg.busy;
			this.notice(`Not sent: according to noeta ${msg.model} cannot see images. Choose another model and send it again.`, true);
			break;
		case "noetty_cancelled":
			this.waiting.delete(msg.prompt);
			this.showWaiting();
			if (this.cancelled?.uuid === msg.prompt) this.giveBack(this.cancelled.content);
			break;
		case "noetty_args":
			this.busy = true;
			this.livePart("tool" + msg.index, "tool", msg.text, msg.name);
			break;
		case "noetty_cut":
			if (this.live.size) this.notice("The reply was cut short, trying again.");
			this.liveClear();
			break;
		case "noetty_output":
			this.calls.get(msg.call)?.addOutput(msg.text, msg.missing);
			this.changed();
			break;
		case "noetty_model":
			this.info.model = msg.model;
			break;
		case "compact_boundary":
			this.notice("The conversation was compacted.");
			break;
		case "task_started":
			this.notice(`Sub-agent ${msg.task_id} started.`);
			break;
		case "task_notification":
			this.notice(`Sub-agent ${msg.task_id}: ${msg.status}.`);
		}
	}

	/* the model gets to see this prompt, or the first one */
	taken(uuid) {
		uuid ??= this.waiting.keys().next().value;
		if (!this.waiting.has(uuid)) return;
		this.liveClear();
		this.addPrompt(this.waiting.get(uuid));
		this.waiting.delete(uuid);
		this.showWaiting();
	}

	on_stream_event(msg) {
		const ev = msg.event, d = ev?.delta;
		this.busy = true;
		if (ev?.type === "message_start") {
			// calls that arrived first belong to this message too
			for (const [k, l] of this.live) if (l.kind !== "tool") { l.element.remove(); this.live.delete(k); }
		} else if (d?.type === "text_delta") this.livePart(ev.index, "text", d.text);
		else if (d?.type === "thinking_delta") this.livePart(ev.index, "thinking", d.thinking);
	}

	on_assistant(msg) {
		const opened = new Set([...this.live.values()].filter(l => l.tool?.root.open).map(l => l.tool.title.title));
		this.liveClear();
		for (const b of msg.message?.content ?? []) {
			if (b.type === "text" && b.text.trim()) this.addText(b.text);
			else if (b.type === "thinking" && b.thinking.trim()) this.addThinking(b.thinking);
			else if (b.type === "tool_use") {
				const tool = new Tool(b.name, b.input);
				if (opened.has(toolTitle(b.input))) tool.root.open = true;
				if (!this.replaying) tool.setState("running", "running");
				this.calls.set(b.id, tool);
				this.add(tool.root);
			}
		}
	}

	on_user(msg) {
		const content = msg.message?.content;
		for (const b of Array.isArray(content)?content:[]) if (b.type === "tool_result") this.calls.get(b.tool_use_id)?.setResult(b);
		this.changed();
	}

	on_result(msg) {
		this.liveClear();
		if (this.replaying) return;
		this.busy = false;
		for (const e of msg.errors ?? []) this.notice(e, true);
		for (const t of this.calls.values()) if (t.root.classList.contains("running")) t.setState("", "no result");
		if (msg.num_turns) this.add(el("div", "item end", `${msg.num_turns} call${msg.num_turns === 1?"":"s"}, ` +
			`${tokens(msg.usage?.output_tokens ?? 0)} tokens written, ${(msg.duration_ms/1000).toFixed(1)} s`));
	}

	on_control_response(msg) {
		const r = msg.response ?? {}, body = r.response ?? {}, asked = r.request_id?.startsWith("u");
		if (r.subtype === "error") {
			this.notice(r.error, true);
			return;
		}
		const cost = /\$([\d.]+)/.exec(body.text ?? "");
		if (cost) this.info.cost = cost[1];
		if (body.totalTokens !== undefined) {
			this.info.context = body.totalTokens;
			this.info.window = body.maxTokens;
		}
		if (Array.isArray(body.models)) {
			this.models = body.models;
			$("models").replaceChildren(...body.models.map(m => { const o = el("option"); o.value = m.value; o.label = m.description ?? ""; return o; }));
		} else if (!asked) return;
		else if (body.text) this.notice(body.text);
		else if (body.categories) this.notice(body.categories.map(c => `${tokens(c.tokens).padStart(7)}  ${c.name}`).join("\n") +
			`\n${tokens(body.totalTokens).padStart(7)}  of ${tokens(body.maxTokens)} tokens`);
	}

	/* -- questions -- */

	on_control_request(msg) {
		if (msg.request?.subtype !== "can_use_tool") return;
		const card = msg.request.tool_name === "AskUserQuestion"?this.questions(msg):this.permission(msg);
		this.asks.set(msg.request_id, card);
		$("asks").append(card);
		this.changed();
	}

	async answer(card, body) {
		for (const b of card.querySelectorAll("button")) b.disabled = true;
		try {
			await post("answer", { s: this.key, ...body });
		} catch (e) {
			card.append(el("p", "error", e.message));
			for (const b of card.querySelectorAll("button")) b.disabled = false;
		}
	}

	permission(msg) {
		const r = msg.request, body = el("div", "body"), reason = el("input"), card = el("div", "ask", el("h2", "", r.title || `Allow ${r.tool_name}?`));
		const id = msg.request_id, buttons = el("div", "buttons");
		// everything, nobody should approve what he can not see
		showInput(body, r.input);
		if (r.decision_reason) body.append(el("p", "dim", r.decision_reason));
		const button = (text, cls, behavior) => {
			const b = el("button", cls, text);
			b.type = "button";
			b.addEventListener("click", () => this.answer(card, { request_id: id, behavior, message: reason.value }));
			buttons.append(b);
		};
		button("Allow", "primary", "allow");
		button("Always allow", "", "always");
		button("Deny", "", "deny");
		reason.type = "text";
		reason.placeholder = "Why not, or what to do instead";
		reason.setAttribute("aria-label", "Reason to deny");
		reason.addEventListener("keydown", e => {
			if (e.key === "Enter" && !e.isComposing) this.answer(card, { request_id: id, behavior: "deny", message: reason.value });
		});
		buttons.append(reason);
		card.append(body, buttons);
		return card;
	}

	questions(msg) {
		const list = msg.request.input?.questions ?? [], body = el("div", "body"), send = el("button", "primary", "Answer"), no = el("button", "", "Do not answer");
		const card = el("div", "ask", body, el("div", "buttons", send, no));
		const fields = list.map((q, i) => {
			const other = el("input"), set = el("fieldset", "", el("legend", "", q.question));
			const boxes = (q.options ?? []).map(o => {
				const box = el("input");
				box.type = q.multiSelect?"checkbox":"radio";
				box.name = `${msg.request_id}-${i}`;
				box.value = o.label;
				set.append(el("label", "option", box, el("span", "", o.label, o.description?el("span", "dim", " - " + o.description):"")));
				return box;
			});
			other.type = "text";
			other.placeholder = boxes.length?"Something else":"Your answer";
			other.setAttribute("aria-label", other.placeholder);
			set.append(other);
			body.append(set);
			return () => [...boxes.filter(b => b.checked).map(b => b.value), other.value.trim()].filter(s => s).join(", ");
		});
		send.type = no.type = "button";
		send.addEventListener("click", () => {
			const answers = {};
			for (const [i, q] of list.entries()) {
				if (!(answers[q.question] = fields[i]())) {
					body.children[i].querySelector("input")?.focus();
					return;
				}
			}
			this.answer(card, { request_id: msg.request_id, answers });
		});
		no.addEventListener("click", () => this.answer(card, { request_id: msg.request_id, behavior: "deny", message: "" }));
		return card;
	}

	/* -- below the conversation -- */

	showWaiting() {
		$("waiting").replaceChildren(...[...this.waiting].map(([uuid, c]) => {
			const text = typeof c === "string"?c:c.map(b => b.text ?? "(image)").join(" "), button = el("button", "", "Cancel");
			button.type = "button";
			button.setAttribute("aria-label", "Cancel this prompt: " + text.slice(0, 80));
			button.addEventListener("click", () => this.cancel(uuid, c, button));
			return el("div", "", el("span", "", "Waiting: " + text), button);
		}));
	}

	async cancel(uuid, content, button) {
		button.disabled = true;
		this.cancelled = { uuid, content };
		try {
			await post("control", { s: this.key, request: { subtype: "noetty_cancel", prompt: uuid } });
		} catch (e) {
			this.notice(e.message, true);
			button.disabled = false;
		}
	}

	/* back to where it was typed, to change it, if there is nothing else */
	giveBack(content) {
		if (current !== this || $("prompt").value.trim() || images.length) return;
		const list = typeof content === "string"?[{ type: "text", text: content }]:content;
		$("prompt").value = list.filter(b => b.type === "text").map(b => b.text).join("\n");
		images = list.filter(b => b.type === "image");
		showImages();
		growPrompt();
		$("prompt").focus();
	}

	showStatus() {
		if (this.loading) return;
		const i = this.info, n = this.net, net = $("net");
		$("state").textContent = this.ended?"stopped":!i.session?"starting":this.replaying?"reading the history":
			this.asks.size?"question":this.busy?"busy":"ready";
		$("state").className = this.busy?"busy":"";
		net.className = "";
		if (n?.active) {
			const stalled = n.state === "receiving" && n.silence >= 5;
			net.textContent = `${stalled?"stalled":n.state}${n.silence >= 2?` ${Math.round(n.silence)} s`:""}, in ${n.in.toFixed(1)} out ${n.out.toFixed(1)} kB/s`;
			if (stalled) net.className = "stalled";
		} else net.textContent = n?.failed?"last request failed":"";
		$("model").textContent = i.model ?? "";
		if (i.mode && document.activeElement !== $("mode")) {
			if (![...$("mode").options].some(o => o.value === i.mode)) $("mode").append(el("option", "", i.mode));
			$("mode").value = i.mode;
		}
		$("context").textContent = i.window?`context ${tokens(i.context)}/${tokens(i.window)} (${Math.round(100*i.context/i.window)}%)`:"";
		$("cost").textContent = i.cost?`$${i.cost}`:"";
		$("stop").hidden = !this.busy && !this.asks.size;
		$("send").disabled = this.ended;
		$("mode").disabled = $("model").disabled = $("context").disabled = $("cost").disabled = this.ended;
	}
}

/* ---- searching in the conversation ---- */

const find = {
	ranges: [], at: -1, timer: 0,

	/* the text goes on over the borders of elements (bold), but not of blocks */
	collect(text) {
		const out = [], walk = document.createTreeWalker($("talk"), NodeFilter.SHOW_TEXT);
		const block = n => n.parentElement.closest("p, li, pre, td, th, h1, h2, h3, h4, summary, .text, .item, .arg-name");
		let nodes = [], owner = null, node;
		const search = () => {
			const all = nodes.map(n => n.data).join(""), low = all.toLowerCase();
			// a few letters get longer in lower case, then the places would be wrong
			const hay = low.length === all.length?low:all, need = low.length === all.length?text.toLowerCase():text;
			const place = pos => {
				for (const n of nodes) {
					if (pos <= n.data.length) return [n, pos];
					pos -= n.data.length;
				}
				return [nodes.at(-1), nodes.at(-1).data.length];
			};
			for (let i = hay.indexOf(need); i >= 0 && out.length < 5000; i = hay.indexOf(need, i + need.length)) {
				const r = new Range();
				r.setStart(...place(i));
				r.setEnd(...place(i + need.length));
				out.push(r);
			}
		};
		while ((node = walk.nextNode())) {
			const b = block(node), item = node.parentElement.closest(".item");
			if (item?.matches(".no-tools .tool, .no-thinking .thinking")) continue;
			if (b !== owner) {
				if (nodes.length) search();
				nodes = [];
				owner = b;
			}
			nodes.push(node);
		}
		if (nodes.length) search();
		return out;
	},

	update(jump) {
		const text = $("find").value;
		clearTimeout(this.timer);
		this.timer = 0;
		this.ranges = text?this.collect(text):[];
		$("find-up").hidden = $("find-down").hidden = !this.ranges.length;
		if (jump || this.at < 0) this.at = this.ranges.length - 1;
		else this.at = Math.min(this.at, this.ranges.length - 1);
		this.show(jump);
	},

	/* the conversation grows */
	later() { if ($("find").value) this.timer ||= setTimeout(() => this.update(), 500); },

	show(jump) {
		const r = this.ranges[this.at];
		$("found").textContent = !$("find").value?"":this.ranges.length?`${this.at + 1}/${this.ranges.length}`:"none";
		if (globalThis.Highlight) {
			CSS.highlights.set("found", new Highlight(...this.ranges));
			const now = new Highlight(...(r?[r]:[]));
			now.priority = 1;
			CSS.highlights.set("current", now);
		}
		if (!r || !jump) return;
		for (let d = r.startContainer.parentElement.closest("details"); d; d = d.parentElement.closest("details")) d.open = true;
		if (current) current.stick = false;
		r.startContainer.parentElement.scrollIntoView({ block: "center" });
		// a long text: that was only its start
		const place = r.getBoundingClientRect(), box = $("scroll").getBoundingClientRect();
		if (place.top < box.top || place.bottom > box.bottom) $("scroll").scrollTop += place.top - box.top - box.height/2;
		$("down").hidden = false;
	},

	step(d) {
		if (!this.ranges.length) return;
		this.at = (this.at + d + this.ranges.length)%this.ranges.length;
		this.show(true);
	},
};

/* ---- the prompt ---- */

let images = [];	// {type, source} blocks

function showImages() {
	$("images").replaceChildren(...images.map((b, i) => {
		const x = el("button", "", "×");
		x.type = "button";
		x.setAttribute("aria-label", "Remove this image");
		x.addEventListener("click", () => { images.splice(i, 1); showImages(); });
		return el("div", "", picture(b), x);
	}));
}

function addFiles(files) {
	const list = [...files].filter(f => /^image\/(png|jpeg|gif|webp)$/.test(f.type));
	for (const f of list) {
		if (f.size > 32*1024*1024) {
			current?.notice(`${f.name} is larger than 32 MB.`, true);
			continue;
		}
		const reader = new FileReader();
		reader.onload = () => {
			images.push({ type: "image", source: { type: "base64", media_type: f.type, data: reader.result.split(",")[1] } });
			showImages();
		};
		reader.readAsDataURL(f);
	}
	return list.length > 0;
}

function growPrompt() {
	const p = $("prompt");
	p.style.height = "auto";
	p.style.height = p.scrollHeight + 2 + "px";
}

async function send() {
	const text = $("prompt").value.trim(), talk = current;
	if (!talk || talk.ended || (!text && !images.length)) return;
	const command = /^\/(context|cost|model|mode)(?:\s+(\S+))?$/.exec(text), sent = images;
	try {
		if (command && !images.length) {
			const [, name, arg] = command;
			if (name === "model" && !arg) $("model").click();
			else if (name === "mode" && !arg) $("mode").focus();
			else await post("control", { s: talk.key, request: name === "context"?{ subtype: "get_context_usage" }:
				name === "cost"?{ subtype: "get_session_cost" }:name === "model"?{ subtype: "set_model", model: arg }:
				{ subtype: "set_permission_mode", mode: arg } });
		} else {
			$("send").disabled = true;
			await post("prompt", { s: talk.key, content: images.length?[...(text?[{ type: "text", text }]:[]), ...images]:text });
		}
		// something else can be typed meanwhile
		if (current === talk && $("prompt").value.trim() === text) $("prompt").value = "";
		if (images === sent) images = [];
		showImages();
		growPrompt();
		showCommands();
	} catch (e) {
		talk.notice(e.message, true);
	}
	$("send").disabled = talk.ended;
}

function showCommands() {
	const text = $("prompt").value, box = $("commands");
	const all = ["/context", "/cost", "/mode", "/model", ...(current?.commands ?? [])];
	const list = /^\/\S*$/.test(text)?[...new Set(all)].filter(c => c.startsWith(text) && c !== text).sort():[];
	box.hidden = !list.length;
	box.replaceChildren(...list.map((c, i) => {
		const b = el("button", "", c);
		b.type = "button";
		b.setAttribute("role", "option");
		b.setAttribute("aria-selected", i === 0);
		b.addEventListener("click", () => takeCommand(c));
		return b;
	}));
}

function takeCommand(c) {
	$("prompt").value = c + " ";
	$("prompt").focus();
	showCommands();
}

$("form").addEventListener("submit", e => { e.preventDefault(); send(); });
$("prompt").addEventListener("input", () => { growPrompt(); showCommands(); });
$("prompt").addEventListener("keydown", e => {
	const list = [...$("commands").children], at = list.findIndex(b => b.getAttribute("aria-selected") === "true");
	if (e.isComposing) return;
	if (!$("commands").hidden && (e.key === "ArrowDown" || e.key === "ArrowUp")) {
		e.preventDefault();
		const to = (at + (e.key === "ArrowDown"?1:-1) + list.length)%list.length;
		list.forEach((b, i) => b.setAttribute("aria-selected", i === to));
		list[to].scrollIntoView({ block: "nearest" });
	} else if (!$("commands").hidden && e.key === "Tab") {
		e.preventDefault();
		takeCommand(list[at].textContent);
	} else if (e.key === "Escape") $("commands").hidden = true;
	// on a phone enter is a new line, there is no other way to make one
	else if (e.key === "Enter" && !e.shiftKey && !e.altKey && matchMedia("(pointer: fine)").matches) {
		e.preventDefault();
		send();
	}
});
$("prompt").addEventListener("paste", e => { if (addFiles(e.clipboardData.files)) e.preventDefault(); });
$("attach").addEventListener("click", () => $("files").click());
$("files").addEventListener("change", () => { addFiles($("files").files); $("files").value = ""; });
addEventListener("dragover", e => { if (current) e.preventDefault(); });
addEventListener("drop", e => {
	// a file that the browser opens instead would replace this page
	if (e.dataTransfer.files.length) e.preventDefault();
	if (current) addFiles(e.dataTransfer.files);
});
$("stop").addEventListener("click", () => post("interrupt", { s: current.key }).catch(e => current.notice(e.message, true)));

/* ---- the other buttons ---- */

const control = request => post("control", { s: current.key, request }).catch(e => current.notice(e.message, true));

$("context").addEventListener("click", () => control({ subtype: "get_context_usage" }));
$("cost").addEventListener("click", () => control({ subtype: "get_session_cost" }));
$("mode").addEventListener("change", () => {
	control({ subtype: "set_permission_mode", mode: $("mode").value });
	$("mode").blur();
	$("prompt").focus();
});
$("model").addEventListener("click", () => {
	if (!current.models.length) control({ subtype: "list_models" });
	$("model-name").value = "";
	$("model-name").placeholder = current.info.model ?? "";
	$("model-dialog").showModal();
});
$("model-form").addEventListener("submit", () => control({ subtype: "set_model", model: $("model-name").value.trim() }));
$("model-cancel").addEventListener("click", () => $("model-dialog").close());

$("close").addEventListener("click", async () => {
	const ended = current.ended;
	if (current.busy && !confirm("The model is busy. Stop it?")) return;
	try {
		await post("stop", { s: current.key });
		if (!ended) return;
	} catch {}
	leave();
});

/* no conversation */
function leave() {
	current = null;
	history.replaceState(null, "", location.pathname);
	$("talk").replaceChildren();
	$("asks").replaceChildren();
	$("empty").hidden = false;
	$("title").textContent = "noeweb";
	$("cwd").textContent = "";
	document.querySelector("footer").hidden = $("close").hidden = $("down").hidden = true;
	connect("");
}

function showNew() {
	const dirs = [...new Set([...running, ...earlier].map(s => s.cwd).filter(d => d))].slice(0, 12);
	$("recent").replaceChildren(...dirs.map(d => {
		const b = el("button", "", short(d));
		b.type = "button";
		b.title = d;
		b.addEventListener("click", () => { $("new-cwd").value = d; });
		return b;
	}));
	$("new-cwd").value = running.find(s => s.key === current?.key)?.cwd ?? dirs[0] ?? home;
	$("new-error").textContent = "";
	showSide(false);
	$("new-dialog").showModal();
	$("new-cwd").select();
}
$("new").addEventListener("click", showNew);
$("new2").addEventListener("click", showNew);
$("new-cancel").addEventListener("click", () => $("new-dialog").close());
$("new-cwd").addEventListener("input", async () => {
	const path = $("new-cwd").value;
	try {
		const list = await (await fetch("api/dirs?path=" + encodeURIComponent(path))).json();
		if ($("new-cwd").value !== path) return;
		$("dirs").replaceChildren(...list.map(d => { const o = el("option"); o.value = path[0] === "~"?short(d):d; return o; }));
	} catch {}
});
$("new-form").addEventListener("submit", async e => {
	e.preventDefault();
	try {
		const { key } = await post("open", { cwd: $("new-cwd").value.trim(), model: $("new-model").value.trim(), mode: $("new-mode").value });
		$("new-dialog").close();
		open(key);
	} catch (err) { $("new-error").textContent = err.message; }
});

$("menu").addEventListener("click", () => showSide(true));
$("shade").addEventListener("click", () => showSide(false));
addEventListener("keydown", e => { if (e.key === "Escape") showSide(false); });
$("filter").addEventListener("input", showLists);

$("find").addEventListener("input", () => find.update(true));
$("find").addEventListener("keydown", e => {
	if (e.key === "Enter") find.step(e.shiftKey?1:-1);
	else if (e.key === "Escape") { $("find").value = ""; find.update(); }
});
// the newest is at the bottom, there the search starts
$("find-up").addEventListener("click", () => find.step(-1));
$("find-down").addEventListener("click", () => find.step(1));

function showChoices() {
	const tools = $("show-tools").value;
	document.body.classList.toggle("no-tools", tools === "off");
	document.body.classList.toggle("no-thinking", !$("show-thinking").checked);
	current?.scroll();
	find.update();
}
$("show-tools").value = store.get("tools", "short");
$("show-thinking").checked = store.get("thinking", "1") === "1";
$("show-tools").addEventListener("change", () => {
	store.set("tools", $("show-tools").value);
	for (const d of document.querySelectorAll("#talk .tool")) d.open = $("show-tools").value === "full";
	showChoices();
});
$("show-thinking").addEventListener("change", () => {
	store.set("thinking", $("show-thinking").checked?"1":"0");
	showChoices();
});

let lastTop = 0;
$("scroll").addEventListener("scroll", () => {
	const s = $("scroll"), up = s.scrollTop < lastTop;
	lastTop = s.scrollTop;
	if (!current || current.loading) return;
	// if the text grows we are not at the bottom for a moment, that is not you
	if (s.scrollHeight - s.scrollTop - s.clientHeight < 40) current.stick = true;
	else if (up) current.stick = false;
	$("down").hidden = current.stick;
});
$("down").addEventListener("click", () => { current.stick = true; current.scroll(); });
new ResizeObserver(() => current?.scroll()).observe($("scroll"));

/* ---- logging out ----
 * Browsers keep a Basic login until they are closed. To log out, store a dummy
 * login ("logout") for this site in its place: the next page sends that, the web
 * server refuses it and the browser asks again. */
let user = "";

function basicLogout() {
	return new Promise(resolve => {
		const xhr = new XMLHttpRequest();
		xhr.open("GET", "api/logout?t=" + Date.now(), true, "logout", "logout-" + Math.random().toString(36).slice(2));
		xhr.onloadend = () => resolve(xhr.status === 200);
		xhr.send();
	});
}

$("logout").addEventListener("click", async () => {
	events?.close();
	events = null;
	if (!user || await basicLogout()) location.replace("api/logout?page=1");
	else {
		alert("The server did not accept the logout, see README.md. Close the browser to log out completely.");
		connect(current?.key);
	}
});

(async () => {
	showChoices();
	try {
		const me = await (await fetch("api/me")).json();
		user = me.user;
		home = me.home;
		$("user").textContent = user;
	} catch {}
	const id = location.hash.slice(1);
	await loadEarlier();
	if (/^[\w-]+$/.test(id)) {
		current = new Talk(id);
		$("empty").hidden = true;
		document.querySelector("footer").hidden = $("close").hidden = false;
		connect(id);
	} else connect("");
})();
