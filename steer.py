"""Part of noetty (GPLv3 or later), written by noetty at each start.

noeta reads a message between two steps of its work, but `noeta -p` keeps a
message back until the work is done. This passes it on immediately, and tells
noetty when the model gets to see it. It adds nothing to the task, so noeta-tui
can continue the session. If noeta changes too much, we leave it alone; then a
message simply waits until the work is done."""

import logging

from noeta import Extension


class NoettySteer(Extension):
    name = "noetty_steer"
    # joins no agent, that would tie its tasks to this plugin


def _patch():
    from noeta.core.events import InputTaken
    from noeta.host.stream_json import StreamJson

    send, send_now, event, init = (StreamJson.send, StreamJson._send_now,
                                   StreamJson._event, StreamJson._init_message)

    def taken(self, uuid):
        self._put(self._message(type="system", subtype="noetty_taken", prompt=uuid))

    async def new_send(self, message, prompt_uuid):
        busy = self._turn is not None and not self._finishing and not self._queued
        if not busy or message.text.startswith("/"):
            return await send(self, message, prompt_uuid)
        self._uuids[prompt_uuid] = await self.client.send(
            self.task_id, message, when="now")

    async def new_send_now(self, message, prompt_uuid):
        taken(self, prompt_uuid)
        await send_now(self, message, prompt_uuid)

    async def new_event(self, rec):
        if isinstance(rec.event, InputTaken):
            seqs = {item.seq for item in rec.event.items}
            for uuid, seq in self._uuids.items():
                if seq in seqs:
                    taken(self, uuid)
        await event(self, rec)

    async def new_init(self):
        return {**await init(self), "noetty_steer": True}

    StreamJson.send, StreamJson._send_now = new_send, new_send_now
    StreamJson._event, StreamJson._init_message = new_event, new_init


try:
    _patch()
except Exception as exc:
    logging.getLogger("noetty").warning(
        "prompts wait until the model is done, this noeta is different: %s", exc)
