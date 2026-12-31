# noetty

A small terminal front end for [noeta](https://github.com/sota-yang/noeta) in
C, instead of noeta-tui. The output scrolls in the normal screen, only a status
line and the prompt stay at the bottom. The mouse is left alone, so selecting,
middle click paste and the scrollback work as in the shell. Everything that
goes to and comes from the model is logged.

    apt install build-essential libcurl4-openssl-dev libjansson-dev libreadline-dev
    apt install libstrophe-dev      # optional, for noeweb in XMPP group chats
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

## noeweb: the same in a web browser

`noeweb` is a second program that shows conversations on a web page instead of
the terminal. It prints an address, open that in a browser:

    noeweb
    http://127.0.0.1:8420/?key=...

- More than one conversation at the same time, each in its own directory. They go
  on when you close the page, and two browsers can look at the same one.
- The sessions are those of noetty: what you start in one, you can continue in the
  other. Don't have the same session open in both at the same time.
- Thinking can be on or off, tools can be off, short (one line, click to open it)
  or full. Both only change what you see.
- Search in the conversation (enter: the one before), and a filter for the list
  of conversations. What is off is not searched.
- Questions about permission, images (paste, drop or choose), prompts while the
  model is busy, the live output of commands and the log are as in noetty.
- A conversation that nobody looks at and that does nothing is stopped after an
  hour (`-t`), click on it to go on. *Close* stops it now.

Options of noeta after those of noeweb are for every conversation, see `noeweb -h`.
Stopping noeweb stops the conversations too. `deploy/noeweb.service` starts it with
systemd, as your own user.

### Who can use it

**Whoever can use noeweb can run commands as you.** It only listens on 127.0.0.1,
and only to who has the key in `~/.local/state/noetty/noeweb.key`. The address has
it, after that it is in a cookie. `noeweb -u` prints the address again. Remove the
file and start noeweb again to get a new key.

To use it from elsewhere, put Apache in front of it, with https and a login.
`deploy/apache2-noeweb.conf` is a complete example. Apache sends the key (`noeweb -k`),
so a browser only needs the login. Other places than `/` work too:

    ProxyPass /noeweb/ http://127.0.0.1:8420/ retry=0 timeout=75

with `/noeweb/` and `/noeweb/api/logout` in the two `<Location>` blocks.

**Log out** works as in memorylink: browsers keep a Basic login until they are
closed, so the button replaces it with a dummy login, and the browser asks again.
Apache has to let `/api/logout` through without a login for that, and `AuthName` must
be `noeweb` (or what you give with `-r`). Conversations go on after you log out.

## noeweb in XMPP group chats

noeweb can also be used from an XMPP client, like Conversations on a phone. It needs
an account of its own on your server (`prosodyctl adduser noeta@example.com`), group
chats on the server (in Prosody: `Component "conference.example.com" "muc"`) and
`libstrophe-dev` when you compile it. Copy `deploy/xmpp.conf` to
`~/.config/noeweb/xmpp.conf`, fill it in, `chmod 600` it and start noeweb again.

It invites you to a group chat **to manage**, there you can write:

    list                          the conversations, list TEXT finds older ones
    new ~/src/thing fix the tests a new one in that directory, with a first prompt
    open 3                        a group chat for number 3 of the list
    close 3                       stop its program
    forget 3                      remove its group chat, not the conversation

**Each conversation has a group chat** of its own. What you write there goes to the
model. If the conversation was stopped, that continues it. A new conversation on the
web page gets a group chat too (`web_rooms = no` if you don't want that), and you can
use both at the same time.

- Permission: answer *yes*, *always*, or *no* with a reason. Only exactly that, other
  text is not an answer. The question shows the complete call.
- `/stop`, `/cancel`, `/model`, `/mode`, `/context`, `/cost`, `/close`. `/help` lists
  them. Other commands go to noeta, like `/compact`.
- `/tools off`, `short` (default: a line for each, together with the next text) or
  `full`, and `/thinking on`. "Typing" means that it is busy.
- You can send images, if your server has an upload service.
- What you write while noeweb is not running is lost.

**Encryption**: noeweb can't do OMEMO. Conversations may choose OMEMO for a private
group chat, then tap the lock and choose unencrypted. noeweb tells you if it gets
something that it can't read. The connections to the server use TLS, but the server
(and its archive, if you have `muc_mam`) can read everything.

**Who can use it**: only those that you give as `owner`. noeweb looks at the real
address that the server gives for each message, not at the name in the chat, and only
at messages that arrive now. The group chats are only for members and not listed. So
who has your XMPP account or your server can run commands as you, like with the web
page. In a group chat with Permission mode `bypassPermissions` nothing is asked.

## The log

noeta gets a base URL on 127.0.0.1, where noetty listens. It logs each request
and passes it on to the real URL. One file per run, mode 0600, in
`~/.local/state/noetty`, one JSON object per line:

- `request`: `n`, `method`, `url`, `headers` and `body`, exactly as noeta sent it,
  except for images: they are in it once, after that there is `(N bytes, as in
  request M)` (not with `-R`)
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

## Images

An image goes with the prompt if it has `[Image #1]` in it. That is put there by:

- ctrl-v, for an image on the clipboard. This needs `wl-paste` (package
  `wl-clipboard`) on Wayland, or `xclip` on X11, and does not work over ssh.
- dropping image files on the terminal, or pasting their complete paths
- `/image FILE`, or `/image` for the clipboard

PNG, JPEG, GIF and WebP. Remove the text to leave the image out. The agent can also
look at image files itself, just give the name.

The model must be able to see images. noeta has a list of models for that; one that
is not in it gets the images, and then the provider decides. If noeta knows that a
model can't see them, it tells the model that an image that it reads was omitted
("model is not vision-capable"), and noetty does not send a prompt with an image.
Of the DeepSeek models `deepseek-flash` can see, `deepseek-v4-pro` can't:
`/model deepseek-flash` switches. Don't switch to a model without vision in a
conversation with images in the prompts, noeta refuses that until you switch back.
With `openai_compat` the images in your prompts arrive, but what the agent reads
itself doesn't, noeta sends that as text only.

## Showing everything of a tool

Normally a tool call appears when the model has finished writing it, and long
texts are cut off. With `-F` (before the options of noeta) or `/full`:

- the arguments appear while the model writes them, a new file grows line by line
- the output of a command appears while it runs, every half second, in whole
  lines. If two commands run at the same time, there is a title above the output
  when it changes.
- nothing is cut off. A question about a call does not repeat what is just above
  it. If a command printed too much to follow, or the model gets something else
  than what was shown (noeta shortens long output), the result comes after it.

Calls of sub-agents are not shown, and the history of a continued session keeps
the short form. This also depends on the plugin (`steer.py`).

## Getting lost work back

The agent can search the logs. If it deleted a file, or lost an edit, just ask it
to get that back. noetty gives noeta an MCP server for this (itself, started as
`noetty --mcp LOG`) with these tools:

- `list_files`: the files that it wrote, edited or read, and which are gone
- `search_calls`: text in what tools were asked and what they answered
- `show_call`: one call, completely
- `recover_file`: puts a file together from the last complete `Write` or `Read`
  and the edits after that, as it was at the end or after a given call

The recovered file goes to `recovered/` next to the logs, the file itself is not
touched. So these tools do not ask for permission, putting the file back does (if
your permission mode asks). `recover_file` tells when an edit does not fit. It can't
know what a command (`sed -i`) or you changed, unless the agent read the file after
that; and a file that was made by a command can only be found with `search_calls`.

The agent only sees logs of sessions in the same directory. If you use another
provider than before, that one can get to see what is in the older logs. With
`-M` the agent does not get these tools.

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
compiled in, written to the state directory) that changes some internal functions
of noeta. If that does not fit a future noeta, prompts wait until the work is
done. The plugin is not recorded in the session, noeta-tui can still open it.

`/cancel` takes back a prompt that is still waiting: the last one, or with `/cancel 2`
number 2. In noeweb there is a button next to it, that puts the text back where you
typed it. While tools are running the model does not read anything, so then it is not
too late. A prompt that waits is lost if you quit.

A question of noeta only takes the prompt when it is empty and you did not type
for a second, so you can't approve anything by accident.

`make check NOETA=/path/to/noeta` runs the tests, with a fake model. `make
check-resize` (needs tmux) changes the size of the window at random while text
arrives, and checks that every line is still there.

## License

GPLv3 or later, see COPYING.
