"""Part of noetty (GPLv3 or later), written by noetty at each start.

It changes some things of `noeta -p`:

- noeta reads a message between two steps of its work, but `noeta -p` keeps a
  message back until the work is done. This passes it on when the model is going
  to be called again, and tells noetty that. Until then it can be cancelled.
- a session that is continued first sends its history, for the terminal.
- a prompt with an image that the model cannot see is refused. noeta would keep
  it, and from then on every request of the session would fail.
- the arguments of a tool are passed on while the model writes them, and the
  output of a command while it runs.

It adds nothing to the task, so noeta-tui can continue the session. If noeta
changes too much, we leave it alone; then a message simply waits until the work
is done, and there is no history."""

import asyncio
import json
import logging

from noeta import Extension


class NoettySteer(Extension):
    name = "noetty_steer"  # a plugin file needs one, no agent uses it
    # joins no agent, that would tie its tasks to this plugin


def _patch():
    from msgspec.structs import replace
    from noeta.core.events import (Cancel, ChildEnded, Compacted, ExtensionRecorded, InputTaken,
                                   ModelCalled, ModelReplied, Say, TaskCreated, ToolFinished,
                                   Waiting)
    from noeta.core.runner.task import TaskRun
    from noeta.backends.providers._common import model_admits_images
    from noeta.core.types import Image
    from noeta.host.stream_json import StreamJson

    set_model, refuse_open_asks = StreamJson._on_set_model, StreamJson.refuse_open_asks
    send, send_now, event, init, follow = (
        StreamJson.send, StreamJson._send_now, StreamJson._event,
        StreamJson._init_message, StreamJson._follow)

    take_input = TaskRun.take_input
    talks = {}  # task id -> StreamJson, there is only one

    def note(self, subtype, **fields):
        self._put(self._message(type="system", subtype=subtype, **fields))

    async def pass_on(self):
        """Give what waits (in noeta's own queue) to the task, for its next
        step. A command stays, that is for noeta when the work is done."""
        while True:
            item = next(((m, u) for m, u in self._queued if u not in self._noetty_sent
                         and not m.text.startswith("/")), None)
            if item is None:
                return
            message, uuid = item
            self._noetty_sent.add(uuid)  # too late to cancel
            self._queued.remove(item)
            self._uuids[uuid] = await self.client.send(self.task_id, message, when="now")

    async def new_take_input(self):
        """Between two steps of a task."""
        talk = talks.get(self.task_id)
        # as long as there are tools to run the model does not read anything
        if talk is not None and talk._queued and talk._turn is not None \
                and not self.state.open_calls:
            try:
                items = await self.store.inbox(self.task_id, after=self.state.inbox_read)
                # after an interrupt it is a turn of its own
                if not any(isinstance(item.body, Cancel) for item in items):
                    await pass_on(talk)
            except Exception as exc:
                logging.getLogger("noetty").warning("a prompt waits longer: %s", exc)
        await take_input(self)

    async def new_send(self, message, prompt_uuid):
        await self._noetty_replayed.wait()  # first the old, then the new
        model = getattr(self, "_noetty_model", None)
        if model and any(isinstance(b, Image) for b in message.content) \
                and not model_admits_images(model):
            note(self, "noetty_refused", prompt=prompt_uuid, model=model,
                 busy=self._turn is not None)
            return
        await send(self, message, prompt_uuid)
        if self._noetty_idle and self._turn is not None and not self._finishing:
            await pass_on(self)

    async def new_refuse_open_asks(self):
        """The input ended, noetty stops: what waits is not going to happen."""
        self._queued[:] = [(m, u) for m, u in self._queued if u in self._noetty_sent]
        await refuse_open_asks(self)

    async def cancel_prompt(self, request):
        uuid = request.get("prompt")
        for item in self._queued:
            if item[1] == uuid and uuid not in self._noetty_sent:
                self._queued.remove(item)
                note(self, "noetty_cancelled", prompt=uuid)
                return {}
        # noeta hides the text of an exception
        return {"text": "Too late to cancel, the model already has this prompt."}

    async def new_send_now(self, message, prompt_uuid):
        self._noetty_sent.add(prompt_uuid)
        self._noetty_idle = False
        note(self, "noetty_taken", prompt=prompt_uuid)
        await send_now(self, message, prompt_uuid)

    async def new_event(self, rec):
        if isinstance(rec.event, InputTaken):
            seqs = {item.seq for item in rec.event.items}
            for uuid, seq in self._uuids.items():
                if seq in seqs:
                    note(self, "noetty_taken", prompt=uuid)
        await event(self, rec)
        # the model is done, but not its sub-agents in the background: then there
        # is no next step, a prompt has to wake it up
        self._noetty_idle = isinstance(rec.event, Waiting) and rec.event.on == "input" \
            and self._turn is not None and self._turn.taken
        if self._noetty_idle and not self._finishing:
            await pass_on(self)

    async def new_init(self):
        self._noetty_replayed = asyncio.Event()
        self._noetty_sent, self._noetty_idle = set(), False
        talks[self.task_id] = self
        message = await init(self)
        if self.options.resume:
            # a session stays in its directory, wherever it is continued
            message["cwd"] = await self._recorded_cwd() or message.get("cwd")
            # the model that it had is replaced by the one of now
            if self.options.model:
                message["noetty_old_model"] = message.get("model")
                message["model"] = self.options.model
        self._noetty_model = message.get("model")
        return {**message, "noetty_steer": True,
                "noetty_replay": bool(self.options.resume)}

    async def new_set_model(self, request):
        answer = await set_model(self, request)
        self._noetty_model = request.get("model") or self.options.model
        if self._noetty_model == "default":
            self._noetty_model = self.options.model
        note(self, "noetty_model", model=self._noetty_model)
        return answer

    async def history(self, through):
        """The events of the conversation up to ``through``, oldest first. A
        fork or a rewind is a new task that goes on from a point in another."""
        parts, task, seen = [], self.task_id, set()
        while task and task not in seen:
            seen.add(task)
            events = await self.client.events(task, 0)
            parts.append([rec for rec in events if through is None or rec.seq <= through])
            first = events[0].event if events else None
            if not isinstance(first, TaskCreated):
                break
            task, through = first.history_from, first.history_through
        return [rec for part in reversed(parts) for rec in part]

    async def replay(self, through):
        for rec in await history(self, through):
            ev = rec.event
            if isinstance(ev, InputTaken):
                for item in ev.items:
                    if isinstance(item.body, ChildEnded):
                        await event(self, replace(rec, event=replace(ev, items=[item])))
                    elif isinstance(item.body, Say) \
                            and item.body.message.origin in (None, "human"):
                        note(self, "noetty_prompt", content=item.body.message.text, at=rec.at)
            elif isinstance(ev, (ModelCalled, ModelReplied, ToolFinished, Compacted,
                                 ExtensionRecorded)):
                await event(self, rec)
            await asyncio.sleep(0)  # let it be written, not pile up
        self._called = 0

    async def new_follow(self, after):
        try:
            if self.options.resume:
                await replay(self, after)
        except Exception as exc:
            logging.getLogger("noetty").warning("cannot show all of the history: %s", exc)
        finally:
            note(self, "noetty_replayed")
            self._noetty_replayed.set()
        await follow(self, after)

    StreamJson.send, StreamJson._send_now = new_send, new_send_now
    StreamJson._event, StreamJson._init_message = new_event, new_init
    StreamJson._follow, StreamJson._on_set_model = new_follow, new_set_model
    StreamJson._on_noetty_cancel = cancel_prompt
    StreamJson.refuse_open_asks = new_refuse_open_asks
    TaskRun.take_input = new_take_input


def new_output(old, new):
    """What came after the snapshot ``old`` of the end of an output, and
    whether something in between is missing. ``new`` can start later."""
    if new.startswith(old):
        return new[len(old):], False
    new = new.lstrip("\ufffd")  # it may start halfway a character
    tail = old[-256:]
    at = new.rfind(tail)
    while at >= 0:
        if old.endswith(new[:at + len(tail)]):
            return new[at + len(tail):], False
        at = new.rfind(tail, 0, at + len(tail) - 1)
    return new, True


def _patch_live():
    import contextvars
    from noeta.backends.providers import (_anthropic_stream, _openai_compat_stream,
                                          _openai_responses_stream, openai_responses)
    from noeta.core.events import ToolFinished
    from noeta.core.types import Delta
    from noeta.host.stream_json import StreamJson
    from noeta.plugins.shell import tools

    KIND = "noetty_args"  # noeta itself has text, thinking, block and tool

    def tell(on_delta, index, call, name, text):
        if on_delta is not None:
            on_delta(Delta(kind=KIND, index=index, call_id=call, tool=name, text=text))

    # Anthropic
    Messages = _anthropic_stream.StreamAccumulator
    start_block, apply_delta = Messages._start_block, Messages._apply_delta

    def tell_block(self, payload, text):
        block = self._blocks.get(payload.get("index"))
        if block is not None and block.get("type") == "tool_use":
            tell(self._on_delta, payload["index"], str(block.get("id") or ""),
                 str(block.get("name") or ""), text)

    def new_start_block(self, payload):
        start_block(self, payload)
        tell_block(self, payload, "")

    def new_apply_delta(self, payload):
        apply_delta(self, payload)
        text = (payload.get("delta") or {}).get("partial_json")
        if isinstance(text, str) and text:
            tell_block(self, payload, text)

    # Chat Completions
    Chat = _openai_compat_stream.ChatStreamAccumulator
    feed_tool_call = Chat._feed_tool_call

    def new_feed_tool_call(self, fragment):
        feed_tool_call(self, fragment)
        index = fragment.get("index")
        if not isinstance(index, int):
            index = max(self._tool_calls)
        entry, function = self._tool_calls[index], fragment.get("function") or {}
        text = function.get("arguments")
        tell(self._on_delta, index, entry["id"], entry["name"],
             text if isinstance(text, str) else "")

    # Responses
    consume, iter_events = (_openai_responses_stream.consume_stream,
                            _openai_responses_stream.iter_sse_events)
    sink = contextvars.ContextVar("noetty_sink", default=None)

    async def new_consume(response, on_delta, silence):
        sink.set(on_delta)
        return await consume(response, on_delta, silence)

    async def new_iter_events(lines):
        calls = {}
        async for name, data in iter_events(lines):
            if "function_call" in data[:4096]:
                try:
                    ev = json.loads(data)
                    kind, index = name or ev.get("type"), ev.get("output_index")
                    if kind == "response.output_item.added" \
                            and ev["item"].get("type") == "function_call":
                        calls[index] = ev["item"]["call_id"], ev["item"]["name"]
                        tell(sink.get(), index, *calls[index], "")
                    elif kind == "response.function_call_arguments.delta" and index in calls:
                        tell(sink.get(), index, *calls[index], ev["delta"])
                except (ValueError, KeyError, TypeError, AttributeError):
                    pass  # noeta itself complains if there is something wrong
            yield name, data

    # and to noetty
    on_delta, event = StreamJson._on_delta, StreamJson._event

    def note(self, subtype, **fields):
        self._put(self._message(type="system", subtype=subtype, **fields))

    def new_on_delta(self, task_id, delta):
        if task_id != self.task_id:
            return
        seq, attempt = getattr(self, "_noetty_attempt", (0, 0))
        if delta.kind != "tool" and delta.call_seq == seq and delta.attempt != attempt:
            if delta.attempt < attempt:
                return
            note(self, "noetty_cut")
        if delta.kind != "tool":
            self._noetty_attempt = delta.call_seq, delta.attempt
        if delta.kind == KIND:
            note(self, "noetty_args", index=delta.index, call=delta.call_id,
                 name=delta.tool, text=delta.text)
            return
        if delta.kind == "tool":
            shown = self.__dict__.setdefault("_noetty_shown", {})
            snapshot = delta.text.rstrip("\ufffd")  # it may stop there too
            text, missing = new_output(shown.get(delta.call_id, ""), snapshot)
            shown[delta.call_id] = snapshot
            if text:
                note(self, "noetty_output", call=delta.call_id, text=text, missing=missing)
        on_delta(self, task_id, delta)

    async def new_event(self, rec):
        if isinstance(rec.event, ToolFinished):
            self.__dict__.get("_noetty_shown", {}).pop(rec.event.result.call_id, None)
        await event(self, rec)

    Messages._start_block, Messages._apply_delta = new_start_block, new_apply_delta
    Chat._feed_tool_call = new_feed_tool_call
    _openai_responses_stream.iter_sse_events = new_iter_events
    openai_responses.consume_stream = new_consume
    StreamJson._on_delta, StreamJson._event = new_on_delta, new_event
    # look more often, and further back
    for tool in vars(tools).values():
        if hasattr(tool, "progress_after"):
            tool.progress_after = tool.progress_every = 0.5
    tools.PROGRESS_BYTES = 65536


try:
    _patch()
except Exception as exc:
    logging.getLogger("noetty").warning(
        "prompts wait until the model is done and there is no history, "
        "this noeta is different: %s", exc)

try:
    _patch_live()
except Exception as exc:
    logging.getLogger("noetty").warning(
        "tool calls are not shown live, this noeta is different: %s", exc)
