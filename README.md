# Omaplan

![Omaplan's overview: today's and the coming days' tasks, with projects and priorities](docs/omaplan.png)

Omaplan is a planner for Omarchy. Write or dictate your tasks in plain text, let an AI tool you already have put
them on dates, check the proposal, and see the plan as an overview, calendar, list or timeline. Everything works
from the keyboard, and it follows Omarchy's theme, font, text size and language live. The window and the command
line share one database, so a change from the CLI or an agent shows up in the window at once, and can be undone
there.

## Install

Omaplan is built like Omarchy's own apps (C++ and Qt Quick, CMake, one binary), and its package recipe belongs in
[omarchy-pkgs](https://github.com/omacom/omarchy-pkgs). Until it is published there, build it from this repository:

```sh
omarchy-pkg-add base-devel cmake qt6-base qt6-declarative qt6-svg qt6-wayland fontconfig nodejs
bin/build                                  # cmake into build/
bin/test                                   # builds, then runs every test offscreen with ctest (two need node)
cmake --install build --prefix ~/.local    # the binary, the launcher entry and the icon, for this user
```

`omaplan` (or `omaplan open`) opens the window; every other command runs without a display. Remove a local install
with `xargs rm < build/install_manifest.txt`. See `SPEC.md`, `docs/architecture.md` and, for what is planned,
`docs/roadmap.md`.

## Keys (in the window)

Everything can be done with the keyboard. `?` (or the small `?` at the top right) shows every key in the window, and
hovering a button shows its key. `,` (or the gear beside it) opens the settings.

| Key | Action |
| --- | --- |
| `1` / `2` / `3` / `4` | Switch view: overview, calendar, list, timeline |
| `n` or Space | New tasks in plain text (AI proposal) |
| `a` | New task without AI |
| `j` / `k` or ↓ / ↑ | Select next / previous task |
| `x` | Done / not done |
| `e` or Enter | Edit the selected task |
| `Shift+←` / `Shift+→` | Move a day |
| `Shift+↑` / `Shift+↓` | Move a quarter hour |
| `Shift+` arrows on a task without a date | Put it on today, or in the calendar on the first day shown (`↑` / `↓`: at 09:00) |
| `Delete` or `d` | Delete |
| `h` / `l` or ← / → | Previous / next week or month |
| `t` | Go to today |
| `w` / `m` | Calendar: week / month |
| `u` | Calendar (week): show / hide the tasks without a date |
| `g` / `s` / `f` | List: grouping / open-done-all / project filter |
| `+` / `-` | Timeline: zoom |
| `Ctrl+Enter` | Send input / approve proposal / save |
| `Alt+S` | Compare two engines (in the input) |
| `Alt+R` | Reopen the last proposal that was not approved, without a new AI call (in the input) |
| `Ctrl+1` / `Ctrl+2` | Approve the left / right proposal when comparing |
| `Ctrl+N` / `Ctrl+Delete` | Add / remove a task in the proposal |
| `Tab` | Next field in the proposal |
| `Ctrl+R` / `Ctrl+E` | After an engine error: try again / create the task yourself |
| `Alt+←` / `Alt+→` | Compare: choose the left / right proposal |
| `Alt+1` / `Alt+2` / `Alt+3` | Editor: priority high / medium / normal |
| `Alt+X` | Editor: done / not done |
| `Ctrl+Delete` in the editor | Delete the task |
| `Esc` | Close / discard / cancel the engine (the draft is kept) |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / redo (works across GUI, CLI and MCP) |
| `,` or `Ctrl+,` | Settings; there `Alt+1`/`2`/`3` picks the section, Tab and ← / → change a value, `Ctrl+E` opens `config.toml` |
| `q` | Quit |

The day headers of the week calendar and the timeline show the hours planned that day (the durations of its open
tasks), and how many of its open tasks have no duration yet.

With the mouse, tasks can be dragged to another day in the calendar, in the week view also to another time. The
week view lists the open tasks without a date above the days; drag one onto a day, or onto a time in the grid, to
schedule it (`j` / `k` reach them too, and `Ctrl+Z` makes one undated again). The
timeline is a Gantt chart: a task with a duration over several days, or with a start and a later deadline, spans
those days, and its title sits inside the bar when it fits and beside it otherwise. Dragging a bar there moves the
task, and dragging its right edge changes the duration (or the deadline it runs to).

## Command line

Every command except `serve` and `mcp` takes `--json` (`ics` only with a path), exits 0/1 and writes errors on stderr. Dates accept ISO
(`2026-12-01`, `2026-12-01 14:30`) and English or Danish expressions (`"tomorrow"`, `"friday 12"`,
`"next monday"`, optionally `"at 14:30"`; `"i morgen"`, `"kl. 14:30"`). An empty value clears a field:
`--project ""`.

```sh
omaplan add "write blog post friday at 14:30, 30 min, project Blog"   # AI proposal (shown first)
omaplan add "buy milk tomorrow" --yes --json                           # store directly
omaplan new --title "Buy milk" --start tomorrow --project Errands
omaplan new --title Newsletter --start thursday --repeat "every thursday until 2026-12-31"
omaplan list --today --json                                            # today, plus open overdue tasks
omaplan list --week --json                                             # this week (dates.week_start)
omaplan list --from today --to "next friday" --json
omaplan show <id>  ·  omaplan edit <id> --deadline friday
omaplan move <id> "tuesday at 14:00"  ·  omaplan done <id>  ·  omaplan rm <id>
omaplan projects  ·  omaplan summary --week --json
omaplan undo --json
omaplan config list           # every setting, its value and the allowed values (also config get|set|unset|path)
omaplan config set engine.claude.model sonnet
omaplan engines --json        # which AI tools are installed, and the model each one uses
omaplan doctor                # check the database, config.toml, plan.json, the engine's tool and the skill
omaplan skill install         # bundled agent skill in ~/.claude/skills, ~/.codex/skills, ~/.vibe/skills, ...
omaplan skill install --force # also replace customized SKILL.md files
omaplan snapshot              # write plan.json for the read-only edition now
omaplan ics > plan.ics        # the plan as an iCalendar file (or omaplan ics <path>)
omaplan serve                 # the read-only edition at http://127.0.0.1:8787/
```

**Repeating tasks.** `new` and `edit` take `--repeat` in words, English or Danish (`"every thursday"`, `"daily"`,
`"every 2 weeks on monday and friday"`, `"monthly until 2027-03-01"`, `"weekly 5 times"`; `"hver torsdag"`, `"hver
anden uge"`), or as a rule (`FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130`); `--repeat ""` removes it. A repeating task is the
series' current occurrence: `done` marks it done and creates the next one, and says which (`next` in `--json`); one
`undo` takes both back. Completing late skips to the next occurrence that is not in the past. `show` and `list
--json` give the rule as a typed object (`repeat`: `rule`, `frequency`, `interval`, `weekdays`, `until`, `count`,
…). In the window, the task editor has a Repeat field, and the week, month and timeline show the later occurrences
as muted ghosts. See SPEC.md and `docs/adr/0007-repeat-rules.md`.

`list --today` and `list --week` show the tasks whose start or deadline falls in the period or that run across it
(a task from Monday to Friday is on Wednesday too), plus every open overdue task, whose ids `--json` also lists under
`overdue`. Tasks without a start or a deadline are left out of every date filter, `--from`/`--to` included; `list
--status todo` shows them. The week starts on `dates.week_start`. `--today` and `--week` cannot be combined with each
other or with `--from`/`--to`. (`summary` counts by a different rule: a task without dates counts on the day it was
created.)

`omaplan doctor` (also `--json`, and the MCP tool `doctor`) checks what Omaplan depends on, one row per check, and
changes nothing: it opens the database read-only (never creating or migrating it) and never starts an engine. It
exits 0 when every check passes, and 1 with each problem and how to fix it on stderr.

| Check | What it looks at |
|---|---|
| `database` | the database opens and `PRAGMA integrity_check` says ok (no database yet is fine) |
| `schema` | the schema version is this build's; an older one is migrated by the next command, a newer one needs a newer Omaplan |
| `journal` | the journal mode is WAL |
| `history` | every entry in the change history parses and can be undone |
| `tasks` | every task passes today's validation (the ids of those that do not; undo is unaffected) |
| `config.reads` | every line of `config.toml` can be read |
| `config.keys` | `config.toml` holds no unknown keys |
| `config.private` | `config.toml` is not readable by other users |
| `snapshot.writable` | the snapshot path can be written |
| `snapshot.fresh` | `plan.json` is not older than the latest change |
| `engine` | the configured engine's tool is on PATH (it is never started) |
| `skill` | an installed agent skill is the bundled version |
| `reminders` | whether reminders are on, and if so that the timer is enabled, running and points at an existing binary |
| `notifier` | with reminders on, that `busctl` (which sends the notifications) is on PATH |

Global options: `--db <path>` uses another database, `--lang da|en` picks the interface language (see
[Language](#language)). The Danish flags of 0.1 (`--titel`, `--frist`, `--ja`, ...) still work as hidden
aliases for backward compatibility.

## Reminders

Omaplan notifies only once you turn reminders on:

```sh
omaplan reminders install     # a systemd user timer that runs `omaplan due --notify` every minute
omaplan reminders status      # on or off, and whether the timer runs (--json too)
omaplan reminders uninstall   # disables the timer and removes the two files install wrote
omaplan due --json            # what is due right now, without notifying
```

`install` writes `omaplan-reminders.service` and `omaplan-reminders.timer` to `~/.config/systemd/user/`
(`$XDG_CONFIG_HOME`), runs the binary you installed from (with `--db` when you use another database), and enables
the timer. Nothing turns reminders on by itself, and `omaplan doctor` reports whether they are on. Nothing polls
inside the window: the timer reacts to the clock, and `Persistent=true` catches up after a suspend.

`omaplan due --notify` sends one desktop notification per open task whose reminder is due, the way Omarchy sends
its own (a D-Bus `Notify` call through `busctl`, app name Omaplan):

- a task with a start time: from `reminders.lead_minutes` before the start (default 0, at the start time) until an
  hour after it;
- a task dated today without a time, and a task whose deadline is today: from `reminders.morning` (default 8, the
  hour; `off` turns these off), or by the deadline's own time when that is earlier.

Each reminder is sent once: the database records it after sending, so the next run is silent (a crash in between
can send one twice, never none). Moving a task to a new start time re-arms its reminder; marking it done ends it.
A failed send is tried again on the next run. The title is the notification's summary, which notification daemons
show as plain text; the body (the time and the project) has its markup escaped.

```toml
[reminders]
lead_minutes = 10          # notify ten minutes before a start time (0-1440)
morning = 8                # hour for tasks without a time and today's deadlines; "off" for none
```

## Live

The GUI polls `PRAGMA data_version` every 500 ms and reloads on changes from other processes, with a short notice
about the source ("Changed from the command line"). Concurrent writes are safe (WAL + busy timeout).

## MCP

`omaplan mcp` is an MCP server over stdio (JSON-RPC 2.0) with the same actions as the command line as tools:
`list`, `show`, `new`, `edit`, `move`, `done`, `undone`, `rm`, `undo`, `redo`, `projects`, `summary`, `propose`,
`approve` and `add`, plus `config_list`, `config_get`, `config_set` and `engines` for the settings, and `doctor`
(whose `reminders` check tells an agent whether Omaplan notifies at all). There is no tool that installs reminders:
that is the user's own step. An agent may
set the language, `dates.*`, `projects.*`, `reminders.*`, the model names, the timeout, the default engine and compare, but not
what runs or where data goes (`engine.command`, `engine.local.endpoint`, `engine.local.api`, `snapshot.path`);
those take `omaplan config set` or the settings panel. It can pick the `command` engine only once you have set its
command line yourself. The arguments are named like the CLI flags (`title`, `start`, `duration`, `deadline`,
`project`, `from`, `to`, ...; `when` for `move`, `period` = `today`|`week` for `list` and `week`|`month` for
`summary`, `text` and `engine` for
`propose`/`add`), and dates accept the same expressions. Changes get the source `mcp`, show up live in the window
and can be undone from there.

Add it to Claude Code:

```sh
claude mcp add omaplan -- omaplan mcp
```

`propose` stores no tasks (only the text and the answer, as a capture): show the proposal to the user, and store it
with `approve` (with `capture_id` from the answer). `add` stores at once and is only for when the user has asked for that. Tasks in `--json` and MCP answers
list the fields the AI guessed under `guessed`, the same key as in proposals and `plan.json`.

## Read-only edition (phone and other machines)

After every change (from the window, the CLI or MCP) Omaplan writes a snapshot, `plan.json`, atomically next to the
database: `~/.local/share/omaplan/plan.json`. The format is in `docs/export.md`. If you want it somewhere else, set
it in `config.toml` or with `OMAPLAN_SNAPSHOT`:

```toml
[snapshot]
path = "~/Sync/omaplan/plan.json"
```

The configured path belongs to the standard database; with `--db` or `OMAPLAN_DB` the snapshot goes next to that
database instead, unless `OMAPLAN_SNAPSHOT` is set.

`omaplan snapshot [path]` writes it at once (e.g. the first time, or to another path).

`plan.json` is private (0600): only the user that writes it can read it, so a `serve` running as another user or
service needs a copy it owns, e.g. with rsync as below.

`omaplan serve [--port N] [--bind ADDR] [--host NAME,...] [--snapshot PATH]` shows the snapshot as a small,
server-rendered page with overview, list and timeline, plus `/plan.json` and the calendar feed `/plan.ics`
(below). It only reads `plan.json` (never the
database), cannot write, and the page works without JavaScript. It binds to `127.0.0.1:8787`; share it on your
tailnet with `tailscale serve`, so access to the page equals access to the tailnet. It answers only to `localhost`,
IP addresses, the machine's own name, `<machine>.local` and `<machine>.<tailnet>.ts.net`; add other names with
`--host`, so a web page cannot read the plan by pointing its own name at `127.0.0.1`:

```sh
omaplan serve &                  # http://127.0.0.1:8787/
tailscale serve --bg 8787        # https://<machine>.<your-tailnet>.ts.net/ on the tailnet
```

If `serve` runs on another machine (here called `server`), move the snapshot there, e.g. with rsync over Tailscale
(or Syncthing, if you already use it):

```sh
# on the machine with Omaplan: send plan.json whenever it changes
while inotifywait -qq -e close_write,moved_to ~/.local/share/omaplan/; do
  rsync -az ~/.local/share/omaplan/plan.json server:~/omaplan/plan.json
done

# on server
omaplan serve --snapshot ~/omaplan/plan.json
tailscale serve --bg 8787
```

The page picks a view with anchors (`#overview`, `#list`, `#list-project`, `#timeline`) or a link like
`/?view=timeline`. It is in English or Danish, following the browser's language (`Accept-Language` on the server,
`navigator.language` in `web/app.js`). The colours and the font follow the Omarchy theme and font on the machine
running `serve`, and otherwise the theme as it was when the snapshot was written; a device without that font
shows its own monospace. The markup is described in `web/MARKUP.md`.

### Calendar feed

`serve` also offers the plan as an iCalendar feed at `/plan.ics`, so a phone's calendar app can subscribe to it and
show the plan beside its other calendars. Like the page, it is made from `plan.json` on every request and is
read-only: changes in the calendar app never reach Omaplan. With `tailscale serve` as above, subscribe to
`https://<machine>.<your-tailnet>.ts.net/plan.ics` from a device on the tailnet: on iOS as a subscribed calendar
(Calendar accounts > Add Subscribed Calendar), on Android with an app that subscribes to iCalendar feeds (such as
ICSx⁵). The page links to it at the bottom.

The feed has the same lack of authentication as the page: anyone who can reach the address can read the whole
plan. Calendar services that fetch a feed from their own servers (Google Calendar, Outlook.com) cannot reach a
tailnet, and the feed must not be put on the open internet to make them reach it.

`omaplan ics` writes the same feed without a server and without a display: to stdout, or with `omaplan ics <path>`
to a file, written atomically and readable by you only (0600), like `plan.json`. What each task becomes, and what
the feed leaves out, is in [`docs/export.md`](docs/export.md#calendar-feed-planics).

## Agent skill

`omaplan skill install` puts the bundled skill (`src/skill/SKILL.md`) in the agent directories that exist
(`~/.claude/skills`, `~/.codex/skills`, `~/.vibe/skills`, `~/.config/opencode/skills`), so agents know when to use
Omaplan. An existing customized `SKILL.md` is kept with a conflict message; use `omaplan skill install --force` to
replace it. `omaplan skill uninstall` removes it again.

## AI engines

`omaplan add "<text>"` (or `n`/Space in the window) asks an engine for a proposal. Engines: `vibe` (Mistral Vibe
CLI), `claude` (Claude CLI), `local` (a local model: the one Omarchy runs, Ollama, or any OpenAI-compatible
endpoint) and `command` (any command that reads the prompt on stdin and prints JSON).

Until you pick one (`omaplan config set engine.default …` or the settings panel), the engine follows
`omarchy default agent`: `claude` when that is Claude Code, `local` when it is Omarchy's local model, and `vibe`
otherwise.

The `local` engine uses the model Omarchy itself runs (`omarchy models`) when one is set up and you have given no
endpoint of your own. It finds the running model and its loopback endpoint in Omarchy's status file and reads
Omarchy's API key from `~/.config/omarchy/agent-local/key` for each request. Omaplan never stores the key and never
sends it anywhere but this machine. `engine.local.model` names a recipe when you want another than Omarchy's pick,
and `engine.local.api` set to `ollama` or `openai` with an `endpoint` points it at a server of your own instead.

Before the text goes to the engine, Omaplan resolves date expressions itself and writes them into the text, e.g.
"tomorrow at 14:30" becomes "tomorrow at 14:30 [Tuesday 2026-11-24 14:30]", so small models only have to copy the
date. The prompt is in English and tells the model to keep titles and notes in the language you wrote them in.

## Settings

The settings live in `~/.config/omaplan/config.toml` (or `$OMAPLAN_CONFIG`), and nowhere else. There are three
ways to change them, and all three write the same file, keeping its comments and any keys Omaplan does not know:

- the settings panel in the window (`,`), which saves every change at once;
- `omaplan config set <key> <value>` (or the MCP tool `config_set`); `omaplan config list` shows every key;
- your editor (`Ctrl+E` in the panel opens it with `$EDITOR`).

The open window follows the file live, whichever way it changed.

```toml
language = "da"            # interface language: da | en (default: see Language)

[engine]
default = "vibe"           # default engine: vibe | claude | local | command
command = "..."            # the command for default = "command"
compare = "vibe, claude"   # the two engines Compare (Alt+S) sends the text to
timeout = 90               # seconds an engine may take (10-600)

[engine.vibe]
model = ""                 # passed to vibe --model; empty uses vibe's own

[engine.claude]
model = "sonnet"           # passed to claude --model; empty uses claude's default

[engine.local]
api = "ollama"             # ollama | openai (OpenAI-compatible endpoint)
endpoint = "http://127.0.0.1:11434"
model = "your-choice"      # free choice -- nothing is hardcoded or built in

[dates]                    # each one: leave it out to follow the language
order = "dmy"              # how 12/11 is read: dmy (12 November) | mdy (11 December)
dotted = "time"            # what 12.12 is: time (12:12) | date (12 December; "14.30", "kl. 9.05"
                           # and "2.30 pm" are still times, as they cannot be dates, and so is
                           # a last one after a date: "12.12 10.05", "friday 9.05")
week_start = "monday"      # monday | sunday
clock = "24h"              # 24h | 12h (2:30 PM)

[projects]                 # a colour per project: a slot in the theme's palette
Blog = "blue"
"Client A" = "green"
```

Project colours are slots in the Omarchy theme's palette (`red`, `orange`, `yellow`, `green`, `cyan`, `blue`,
`magenta`, `brown` and their `bright_` variants; `color1`..`color14` are read as the same slots), so they follow a
theme switch and are lifted until they read on the background. A project's colour shows on its tag and on its blocks
and bars in the calendar and timeline, in the window and in the read-only edition; the priority edge stays as it is.

Both languages read 12/11 as day/month and 12.12 as a time, start the week on Monday and use a 24-hour clock; the
`[dates]` keys change that. Omaplan never stores API keys: the `vibe` and `claude` tools keep their own login.

The section and key names of 0.1 (`[motor]`, `engine = ...`, `[motor.lokal]`, the engine id `lokal`) are
still read.

`--engine`, `--model` and `--endpoint` on the command line win over the config. If there is neither a model nor an
endpoint for `local`, you get an error with an example instead of a guess.

**Models are only examples** -- choose for yourself, e.g. `gemma4:e2b` or `qwen3.5:2b` (for Ollama), or whatever
your llama-server/LM Studio provides. Omaplan does not download or build any models itself.

**Compare:** Press `Alt+S` in the input, and the text goes to both `compare` engines at once. The two proposals are
shown side by side, and you approve one with `Ctrl+1` or `Ctrl+2`. Both answers are stored in `captures`, so they can
be compared afterwards.

In the settings panel, **Test** next to an engine sends one short request and shows the answer and the time, or why
the engine cannot run (for example that the tool is not on `PATH`). It runs only when pressed, and stores nothing.

`bin/smoke-ai [engine]` calls a real engine by hand with a short Danish text and prints the answer and the time. It
is not run by `bin/test`.

## Language

Omaplan follows the language picked under Omarchy's Setup > Region > Language, live. English and Danish are
complete; in any other language the strings show in English for now, while dates, numbers and the layout direction
(right to left for Arabic, Hebrew, Persian and Urdu) already follow it. `--lang` on the command line and `language`
in `config.toml` override Omarchy's choice, and without Omarchy the system locale decides when it names a language
with a catalog. The window, the CLI's human-readable output, error messages and date formats are translated;
`--json` output, JSON field names and the MCP tools are always English.

Translations are JSON catalogs in `src/i18n/`, compiled into the binary. To add a language, see
`docs/translating.md`.

## License

Omaplan is released under the [MIT License](LICENSE).
