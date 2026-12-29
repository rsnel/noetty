/* markdown.js - part of noeweb (GPLv3 or later)
 *
 * Markdown to elements. What a model writes is not to be trusted, therefore
 * this only makes elements and text nodes, never HTML from a string. Images are
 * links, because loading one can tell others what is in the conversation. */
"use strict";

const Markdown = (() => {
	function el(tag, parent, cls) {
		const e = document.createElement(tag);
		if (cls) e.className = cls;
		if (parent) parent.append(e);
		return e;
	}

	function link(parent, url) {
		if (!/^(https?:|mailto:)/i.test(url)) return null;
		const a = el("a", parent);
		a.href = url;
		a.target = "_blank";
		a.rel = "noopener noreferrer";
		return a;
	}

	const word = c => c !== undefined && /[\p{L}\p{N}]/u.test(c);

	/* depth, because the text comes from outside */
	function inline(s, parent, depth = 0) {
		let done = 0, i = 0;
		const none = new Set();		// markers that are not closed
		const flush = to => { if (to > done) parent.append(s.slice(done, to)); };

		if (depth > 20) { parent.append(s); return; }
		while (i < s.length) {
			const c = s[i];
			let end = -1, m;
			if (c === "\\" && /[!-/:-@[-`{-~]/.test(s[i+1] ?? "")) {
				flush(i);
				done = i + 1;
				i += 2;
				continue;
			} else if (c === "\\" && s[i+1] === "\n") {
				flush(i);
				el("br", parent);
				done = i += 2;
				continue;
			} else if (c === "`") {
				m = /^`+/.exec(s.slice(i, i + 50))[0];
				end = none.has(m)?-1:s.indexOf(m, i + m.length);
				while (end >= 0 && s[end+m.length] === "`") {
					while (s[end] === "`") end++;
					end = s.indexOf(m, end);
				}
				if (end < 0) {
					none.add(m);
					i += m.length;
					continue;
				}
				flush(i);
				el("code", parent).textContent = s.slice(i + m.length, end).replace(/\n/g, " ").replace(/^ (.*) $/, "$1");
				done = i = end + m.length;
				continue;
			} else if (c === "[" || (c === "!" && s[i+1] === "[")) {
				const from = i + (c === "!"?2:1);
				let open = 1;
				for (end = from; end < s.length && end < from + 2000; end++) {
					if (s[end] === "\\") end++;
					else if (s[end] === "[") open++;
					else if (s[end] === "]" && !--open) break;
				}
				m = !open && /^\(\s*<?([^\s<>]*?)>?(?:\s+"[^"]*")?\s*\)/.exec(s.slice(end + 1, end + 3000));
				if (m) {
					flush(i);
					const text = s.slice(from, end), a = link(parent, m[1]);
					if (c === "!") (a ?? parent).append(`image: ${text || m[1]}`);
					else inline(text, a ?? parent, depth + 1);
					if (!a) parent.append(` (${m[1]})`);
					done = i = end + 1 + m[0].length;
					continue;
				}
			} else if (c === "h" && !word(s[i-1]) && (m = /^https?:\/\/[^\s<>"`]+/.exec(s.slice(i, i + 3000)))) {
				let url = m[0].replace(/[.,;:!?'*_]+$/, "");
				while (url.endsWith(")") && url.split(")").length > url.split("(").length) url = url.slice(0, -1);
				flush(i);
				link(parent, url)?.append(url);
				done = i += url.length;
				continue;
			} else if (c === "*" || c === "_" || (c === "~" && s[i+1] === "~")) {
				const two = s[i+1] === c, mark = two?c + c:c;
				const opens = s[i+mark.length] !== undefined && !/\s/.test(s[i+mark.length]) && !(c === "_" && word(s[i-1]));
				if (opens && !none.has(mark)) {
					end = i + mark.length;
					while ((end = s.indexOf(mark, end)) >= 0) {
						const single = !two && s[end+1] === c;
						if (!single && end > i + mark.length && !/\s/.test(s[end-1]) &&
								s[end-1] !== "\\" && !(c === "_" && word(s[end+mark.length]))) break;
						end += single?2:mark.length;
					}
					if (end < 0) none.add(mark);
					else {
						// ***both***
						while (two && s[end+2] === c) end++;
						flush(i);
						inline(s.slice(i + mark.length, end), el(c === "~"?"s":two?"strong":"em", parent), depth + 1);
						done = i = end + mark.length;
						continue;
					}
				}
				i += mark.length;
				continue;
			} else if (c === "\n" && s.slice(i - 2, i) === "  ") {
				flush(i - 2);
				el("br", parent);
				done = ++i;
				continue;
			}
			i++;
		}
		flush(s.length);
	}

	const FENCE = /^( *)(`{3,}|~{3,})\s*([^`]*)$/, HEAD = /^ {0,3}(#{1,6})\s(.*)$/;
	const RULE = /^ {0,3}([-*_])( *\1){2,}\s*$/, ITEM = /^( *)([-*+]|\d{1,9}[.)])( +|$)(.*)$/;
	const TABLE = /^ *\|?( *:?-+:? *\|)+( *:?-+:? *)?\|? *$/;

	function cells(line) {
		const out = [""];
		line = line.trim().replace(/^\|/, "").replace(/([^\\]|^)\|$/, "$1");
		for (let i = 0, code = false; i < line.length; i++) {
			if (line[i] === "\\" && line[i+1] === "|") out[out.length-1] += line[++i];
			else if (line[i] === "|" && !code) out.push("");
			else {
				if (line[i] === "`") code = !code;
				out[out.length-1] += line[i];
			}
		}
		return out.map(s => s.trim());
	}

	function codeBlock(parent, text) {
		const box = el("div", parent, "code"), pre = el("pre", box);
		el("code", pre).textContent = text;
		const button = el("button", box);
		button.type = "button";
		button.textContent = "Copy";
		button.addEventListener("click", async () => {
			try {
				await navigator.clipboard.writeText(text);
				button.textContent = "Copied";
			} catch { button.textContent = "Not allowed"; }
			setTimeout(() => { button.textContent = "Copy"; }, 1500);
		});
	}

	function blocks(lines, parent, depth) {
		let i = 0, m;

		while (i < lines.length) {
			const line = lines[i];
			if (!line.trim()) i++;
			else if ((m = FENCE.exec(line))) {
				const close = new RegExp(`^ {0,3}${m[2][0]}{${m[2].length},}\\s*$`), text = [];
				const strip = new RegExp(`^ {0,${m[1].length}}`);
				for (i++; i < lines.length && !close.test(lines[i].replace(strip, "")); i++) text.push(lines[i].replace(strip, ""));
				i++;
				codeBlock(parent, text.join("\n"));
			} else if ((m = HEAD.exec(line))) {
				inline(m[2].trim().replace(/\s#+$/, ""), el(`h${Math.min(m[1].length, 4)}`, parent));
				i++;
			} else if (RULE.test(line)) {
				el("hr", parent);
				i++;
			} else if (/^ {0,3}>/.test(line) && depth < 10) {
				const inner = [];
				for (; i < lines.length && lines[i].trim() && (/^ {0,3}>/.test(lines[i]) || !ITEM.test(lines[i])); i++)
					inner.push(lines[i].replace(/^ {0,3}> ?/, ""));
				blocks(inner, el("blockquote", parent), depth + 1);
			} else if ((m = ITEM.exec(line)) && depth < 10) {
				const ordered = /\d/.test(m[2]), base = m[1].length, list = el(ordered?"ol":"ul", parent);
				if (ordered) list.start = parseInt(m[2], 10);
				while (i < lines.length && (m = ITEM.exec(lines[i])) && m[1].length < base + 2 &&
						m[1].length >= base && /\d/.test(m[2]) === ordered) {
					const width = m[1].length + m[2].length + 1, inner = [m[4]], li = el("li", list);
					for (i++; i < lines.length; i++) {
						const indent = /^ */.exec(lines[i])[0].length;
						if (!lines[i].trim()) {
							// an empty line, and then something that is not ours
							const next = lines.slice(i + 1, i + 3).find(l => l.trim());
							if (next === undefined || /^ */.exec(next)[0].length < Math.min(width, base + 2)) break;
						} else if (indent < Math.min(width, base + 2) && (ITEM.test(lines[i]) || HEAD.test(lines[i]) ||
								FENCE.test(lines[i]) || !lines[i-1].trim())) break;
						inner.push(lines[i].slice(Math.min(indent, width)));
					}
					// one line of text needs no paragraph
					const first = inner.findIndex((l, k) => k && (!l.trim() || ITEM.test(l) || FENCE.test(l)));
					if (!FENCE.test(inner[0]) && !ITEM.test(inner[0])) {
						inline(inner.slice(0, first < 0?undefined:first).join("\n"), li);
						if (first > 0) blocks(inner.slice(first), li, depth + 1);
					} else blocks(inner, li, depth + 1);
					while (i < lines.length && !lines[i].trim() && ITEM.test(lines[i+1] ?? "")) i++;
				}
			} else if (line.includes("|") && TABLE.test(lines[i+1] ?? "") && cells(line).length === cells(lines[i+1]).length) {
				const align = cells(lines[i+1]).map(c => /^:-*:$/.test(c)?"center":c.endsWith(":")?"right":"");
				const table = el("table", el("div", parent, "table"));
				const row = (section, tag, texts) => {
					const tr = el("tr", section);
					align.forEach((a, k) => {
						const cell = el(tag, tr);
						if (a) cell.style.textAlign = a;
						inline(texts[k] ?? "", cell);
					});
				};
				row(el("thead", table), "th", cells(line));
				const body = el("tbody", table);
				for (i += 2; i < lines.length && lines[i].includes("|") && lines[i].trim(); i++) row(body, "td", cells(lines[i]));
			} else {
				const text = [line.trimStart()];
				for (i++; i < lines.length && lines[i].trim() && !FENCE.test(lines[i]) && !HEAD.test(lines[i]) &&
						!RULE.test(lines[i]) && !/^ {0,3}>/.test(lines[i]) && !ITEM.test(lines[i]) &&
						!TABLE.test(lines[i+1] ?? ""); i++) text.push(lines[i].trimStart());
				inline(text.join("\n").trimEnd(), el("p", parent));
			}
		}
	}

	return (text, parent) => {
		parent.replaceChildren();
		let fence = null;
		const lines = text.replace(/\r\n?/g, "\n").split("\n").map(line => {
			// the tabs in code stay, others would only make it hard to see what is a list
			const m = FENCE.exec(line);
			if (fence) {
				if (m && !m[3] && m[2].startsWith(fence)) fence = null;
				return line;
			}
			if (m) fence = m[2];
			return line.replace(/^[\t ]+/, t => t.replace(/\t/g, "    "));
		});
		blocks(lines, parent, 0);
	};
})();
