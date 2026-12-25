# noetty

A small terminal front end for [noeta](https://github.com/sota-yang/noeta) in
C, instead of noeta-tui. It scrolls in the normal screen and leaves the mouse
alone, so selecting, middle click paste and the scrollback work as in the
shell. Everything that goes to and comes from the model is logged.

    apt install build-essential libcurl4-openssl-dev libjansson-dev libreadline-dev
    uv tool install noeta       # without [tui]
    make && make install
    noetty                      # noetty -h for the options, /help inside

noeta itself (Python) still does the work: it runs in the background as
`noeta -p` with the stream-json protocol, and uses about 65 MB.

noeta asks for almost nothing by default (`bypassPermissions`), also here. Use
`--permission-mode default` to be asked.

## The log

noeta gets a base URL on 127.0.0.1, where noetty listens. It logs each request
and passes it on to the real URL. One file per run, mode 0600, in
`~/.local/state/noetty`, one JSON object per line:

- `request`: `n`, `method`, `url`, `headers` and `body`, exactly as noeta sent it
- `response`: the same `n`, `status`, `seconds`, `headers`, `body` (the raw
  event stream, as a string) and `error` if it was cut short
- `upstream` and `session`: the real URL and noeta's session id

API keys in headers are replaced by `(hidden)`. Secrets in the conversation
itself (a file the model reads) are in the log. Each request holds the whole
conversation, so long sessions give large files, and nothing deletes them.

    # the system prompt, the tools
    jq 'select(.n==2 and .type=="request").body | {system, tools}' LOG
    # only what the model said
    jq -rj 'select(.type=="response").body | split("\n")[] |
        select(startswith("data: {"))[6:] | fromjson |
        .delta?.text? // .choices?[0]?.delta?.content? // empty' LOG

## Limits

- Only the provider set at the top level is logged. If you switch to a model of
  a `[providers.x]` table in config.toml, noetty warns that it is not logged.
- No markdown, images, mouse, rewind, or list of sessions (`-c` and `-r ID` do work).
- "Always" at a permission question gives the rule that noeta proposes; noetty
  does not know which rule that is.
- While the model is busy you can type, but you don't see it until the next
  prompt. It is thrown away if noeta asks permission, so that it can't approve
  anything by accident.

`make check NOETA=/path/to/noeta` runs the tests, with a fake model.

## License

GPLv3 or later, see COPYING.
