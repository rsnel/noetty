# noetty

A small terminal front end for [noeta](https://github.com/sota-yang/noeta) in
C, instead of noeta-tui. The output scrolls in the normal screen, only a status
line and the prompt stay at the bottom. The mouse is left alone, so selecting,
middle click paste and the scrollback work as in the shell. Everything that
goes to and comes from the model is logged.

    apt install build-essential libcurl4-openssl-dev libjansson-dev libreadline-dev
    uv tool install noeta       # without [tui]
    make && make install
    noetty                      # noetty -h for the options, /help inside

noeta itself (Python) still does the work: it runs in the background as
`noeta -p` with the stream-json protocol, and uses about 65 MB.

noeta asks for almost nothing by default (`bypassPermissions`), also here. Use
`--permission-mode default` to be asked.

If you start noeta with a script of your own (`-n SCRIPT`), it has to pass on
the arguments: `exec noeta "$@"`. Do not set `NOETA_BASE_URL` or
`NOETA_PROVIDER` in it, noetty can't see that. Set them in a script that starts
noetty.

## The log

noeta gets a base URL on 127.0.0.1, where noetty listens. It logs each request
and passes it on to the real URL. One file per run, mode 0600, in
`~/.local/state/noetty`, one JSON object per line:

- `request`: `n`, `method`, `url`, `headers` and `body`, exactly as noeta sent it
- `response`: the same `n`, `status`, `seconds`, `headers`, `body` and `error` if
  it was cut short. A reply arrives in hundreds of pieces of a few letters,
  `body` is what they make together. If there is something in it that noetty
  does not know, `body` is a string with everything that arrived; with `-R` it
  always is.
- `upstream` and `session`: the real URL and noeta's session id

API keys in headers are replaced by `(hidden)`. Secrets in the conversation
itself (a file the model reads) are in the log. Each request holds the whole
conversation, so long sessions give large files, and nothing deletes them.

    # the system prompt, the tools
    jq 'select(.n==2 and .type=="request").body | {system, tools}' LOG
    # what the model said (Anthropic style, and OpenAI style)
    jq -r 'select(.type=="response").body.content[]?.text // empty' LOG
    jq -r 'select(.type=="response").body.choices[]?.message.content // empty' LOG

`noetty -C OLDLOG > NEWLOG` puts the pieces together in a log from before
noetty did this itself, or one that was made with `-R`.

## Limits

- Only the provider set at the top level is logged. If you switch to a model of
  a `[providers.x]` table in config.toml, noetty warns that it is not logged.
- No syntax colours in code, no images, mouse, rewind, or list of sessions (`-c` and `-r ID` do work).
- "Always" at a permission question gives the rule that noeta proposes; noetty
  does not know which rule that is.
- `screen` and the Linux console may not keep the output in their scrollback.

## Changing the size of the window

noetty waits until the size is stable for 0.1 second (0.4 in tmux) and then puts
the prompt and the last line in order. If text was on its way to the terminal
just then, the last screen is printed again. Then a few lines can be in the
scrollback twice, but nothing gets lost.

## Status line

    busy 14 s | receiving in 2.1 out 0.0 kB/s | MODEL | context 12.3k/128k 10% | $0.0123 | auto | ~/src/hash

- `connecting`, `sending`, `waiting` (for the first byte of the reply) and
  `receiving` are about the request to the model; `waiting 8 s` means that
  nothing happened for 8 seconds
- `STALLED 8 s`: a reply stopped halfway, for 5 seconds or more
- `request failed, trying again`: the reason is in the output above it
- `running Bash 12 s`: noeta waits for a tool on this computer
- only `busy`: noeta itself is working, or waits before it tries again

The speed is the average of the last 3 seconds. Below 100 columns the line is
shorter. The work directory comes last and loses its first parts (`.../hash`) if
there is no room, or is left out.

## Markdown

Headings, emphasis, lists, quotes, links, code, diffs and tables are shown with
colours. What is printed stays as it is, so noetty keeps back what is not clear
yet (code comes per line, a table when it is complete). Code has no border or
extra indent, so it can be copied. `/raw` shows the markdown itself, `NO_COLOR=1`
turns the colours off.

## Continuing a session

If there are earlier conversations in the directory, noetty asks which one to
continue; just press enter for a new one. It does not ask with `-c`, `-r` or `-N`
(always a new one).

`noetty -c` goes on with the last session in this directory, `noetty -r ID` with
any other. `noetty -l` lists them, the last one used at the end: when that was,
the ID, the directory and the first prompt. It gets them from the logs, so
sessions of noeta-tui or with a deleted log are not in it. A session always works
in the directory where it started, but with the model of your settings of now.
noetty warns if that is another model than before.

`-c` and `-r ID` first show the conversation until then, also if it was forked
or rewound in noeta-tui. A reply that was interrupted is not in it, noeta does
not keep those (our log does). This too is done by the plugin below.

## Prompts while the model works

You can type and send while the model is busy. The prompt is shown as "waiting"
until the model reads it, at the next step of its work. noeta can do that, but
not through `noeta -p`. Therefore noetty gives it a small plugin (`steer.py`,
compiled in, written to the state directory) that changes one internal function
of noeta. If that does not fit a future noeta, prompts wait until the work is
done. The plugin is not recorded in the session, noeta-tui can still open it.

A question of noeta only takes the prompt when it is empty and you did not type
for a second, so you can't approve anything by accident.

`make check NOETA=/path/to/noeta` runs the tests, with a fake model. `make
check-resize` (needs tmux) changes the size of the window at random while text
arrives, and checks that every line is still there.

## License

GPLv3 or later, see COPYING.
