"""Part of noetty (GPLv3 or later), written by noetty at each start.

It changes two things of `noeta -p`:

- noeta reads a message between two steps of its work, but `noeta -p` keeps a
  message back until the work is done. This passes it on immediately, and tells
  noetty when the model gets to see it.
- a session that is continued first sends its history, for the terminal.

It adds nothing to the task, so noeta-tui can continue the session. If noeta
changes too much, we leave it alone; then a message simply waits until the work
is done, and there is no history."""

import asyncio
import logging

from noeta import Extension


class NoettySteer(Extension):
    name = "noetty_steer"  # a plugin file needs one, no agent uses it
    # joins no agent, that would tie its tasks to this plugin


def _patch():
    from msgspec.structs import replace
    from noeta.core.events import (ChildEnded, Compacted, ExtensionRecorded, InputTaken,
                                   ModelCalled, ModelReplied, Say, TaskCreated, ToolFinished)
    from noeta.host.stream_json import StreamJson

    send, send_now, event, init, follow = (
        StreamJson.send, StreamJson._send_now, StreamJson._event,
        StreamJson._init_message, StreamJson._follow)

    def note(self, subtype, **fields):
        self._put(self._message(type="system", subtype=subtype, **fields))

    async def new_send(self, message, prompt_uuid):
        await self._noetty_replayed.wait()  # first the old, then the new
        busy = self._turn is not None and not self._finishing and not self._queued
        if not busy or message.text.startswith("/"):
            return await send(self, message, prompt_uuid)
        self._uuids[prompt_uuid] = await self.client.send(
            self.task_id, message, when="now")

    async def new_send_now(self, message, prompt_uuid):
        note(self, "noetty_taken", prompt=prompt_uuid)
        await send_now(self, message, prompt_uuid)

    async def new_event(self, rec):
        if isinstance(rec.event, InputTaken):
            seqs = {item.seq for item in rec.event.items}
            for uuid, seq in self._uuids.items():
                if seq in seqs:
                    note(self, "noetty_taken", prompt=uuid)
        await event(self, rec)

    async def new_init(self):
        self._noetty_replayed = asyncio.Event()
        message = await init(self)
        if self.options.resume:
            # a session stays in its directory, wherever it is continued
            message["cwd"] = await self._recorded_cwd() or message.get("cwd")
            # the model that it had is replaced by the one of now
            if self.options.model:
                message["noetty_old_model"] = message.get("model")
                message["model"] = self.options.model
        return {**message, "noetty_steer": True,
                "noetty_replay": bool(self.options.resume)}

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
    StreamJson._follow = new_follow


try:
    _patch()
except Exception as exc:
    logging.getLogger("noetty").warning(
        "prompts wait until the model is done and there is no history, "
        "this noeta is different: %s", exc)
