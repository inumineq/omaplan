# Omaplan – spec

Omaplan is a planning app for the Omarchy desktop. You write or dictate your tasks in plain text, an AI tidies them
up and puts them on dates and times, and you see the plan as an overview, calendar, list or timeline.

Main use: content production and tasks over a week, a month or a period.

## The one thing the app does

From messy text to a plan you can see and move around.

## User flow

1. The app opens on **Overview**: today and the coming days as an agenda.
2. `n` (or Space) opens **input**: a large text field. You write freely or dictate with Omarchy's dictation
   (Superwhisper types into the focused field; the app does not build its own).
   Example: "podcast clip for linkedin tuesday, article on the budget must be ready friday 12, research 3 hours
   wednesday morning, newsletter every thursday in november".
3. `Ctrl+Enter` sends the text to the chosen AI engine.
4. **Proposal**: the AI's tasks are shown as an editable list before anything is stored. Fields the AI has guessed
   (e.g. "sometime next week") are clearly marked as guesses. You can correct, delete and add.
   `Ctrl+Enter` approves, Esc discards. A discarded proposal (or one left open when the window closed) is not lost:
   `Alt+R` in the input reopens the newest proposal no task came from, from the answer stored with it, without asking
   the engine again. A proposal whose text was approved never reopens, so no task is added twice.
5. Approved tasks are in the plan and can be seen in every view.

The first version only adds. "Replan my week" is the next version.

## Compare mode

In the input you can choose **Compare**: the same text goes to two engines at once (default: Mistral and Claude),
and the proposals are shown side by side. You approve one. It is useful in itself and a way to see what the engines
can do.

## Views (keys 1–4)

1. **Overview** (start): agenda for today and the next 7 days, overdue first.
2. **Calendar**: week and month (`w`/`m` switches). Tasks can be dragged to a new day/time. Above the week, the open
   tasks without a start or a deadline are listed (`u` shows or hides them); dragging one onto a day gives it that
   date, onto a time in the grid a start at that time. From the keyboard, `j`/`k` reach them and `Shift`+arrows put
   one on today (or the first day shown).
3. **List**: all tasks with checkboxes; group by date or project; filter by project and status.
4. **Timeline**: a Gantt chart over one day to two weeks (`+`/`-` zooms, `h`/`l` pages). Each task is a bar over
   the time it covers: its start plus its duration, or from its start to a deadline on a later day, so a task over
   several days spans those days. A deadline after the bar is a diamond at the end of a line; a task with only a
   deadline is the diamond. Every title can be read: it sits inside its bar when it fits, otherwise beside the
   bar (after it, before it or after the diamond), never on another task, and is only shortened when no side has
   room; tasks take as many lanes as that needs. Dragging a bar moves the task (a span takes its deadline along),
   dragging its right edge changes the duration or the deadline. The read-only edition draws the same chart a
   week per block.

The week calendar's and the timeline's day headers show the work planned that day: the durations of the open tasks
that start on it ("6 h 30 min"), and how many open tasks start on it without a duration ("+2 without duration"),
which are counted rather than given a made-up length. Done tasks, deadlines and durations of a day or more are not
hours of work and add nothing.

The views are different looks at the same data. No view has state of its own beyond zoom/filter.

## Task model

| Field | Type | Note |
|---|---|---|
| id | UUID | |
| title | text | short, imperative or noun |
| notes | text | optional |
| project | text | optional, e.g. "Blog", "Client A" |
| priority | 1–3 | 1 = high |
| status | `todo` / `done` | |
| start | date or date+time | local time (e.g. Europe/Copenhagen) |
| duration | minutes | optional; an all-day task if empty and no time |
| deadline | date or date+time | optional, separate from start |
| guessed | list of field names | which fields the AI has guessed |
| repeat | repeat rule | optional; the task is the series' current occurrence (below) |
| source | id of the capture | traceability back to the raw text |
| created, modified | timestamps | |

In JSON the guessed fields are `guessed` everywhere (AI proposals, `--json`, MCP, `plan.json`); `guesses` from
before 0.2 is still read. The duration is `duration_min` in AI proposals and `plan.json`, and `duration_minutes`
in `--json` and MCP answers, next to `start_has_time` and `deadline_has_time`.

### Repeating tasks

A task may repeat: "newsletter every thursday in november" is one task with the rule "every Thursday until 30
November", not four tasks. The task is the series' **current occurrence**. Completing it marks it done and creates
the next occurrence as a new task with the same title, notes, project, priority, duration and rule, its start and
deadline moved by the rule; one undo takes both back. Nothing is created past the rule's end (a last date or a number
of times). See ADR 0007.

- **Rules**: daily, weekly (on one or more weekdays), monthly (on a day; "the 31st" is the last day of a shorter
  month) or yearly, every *n* of them, forever, until a date, or a number of times. Stored as a subset of RFC 5545's
  RRULE (`FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130`); the CLI, MCP, the window and the AI's proposals also take words in
  English and Danish ("every thursday", "every 2 weeks on monday and friday", "monthly until 2027-03-01", "weekly 5
  times"; "hver torsdag", "hver anden uge", "dagligt", "månedligt indtil 1. marts", "hver dag 3 gange"). An empty
  value removes the rule. A rule needs a start or a deadline. A rule outside the subset is refused at input with its
  name; one a newer version stored is kept as it is and shown as "repeats (unsupported rule)".
- **Completing late** gives the next occurrence that is not in the past; the ones missed while it was overdue are
  skipped (and counted against a number of times), not created as a backlog.
- **Moving** an occurrence (drag, `move`, the editor) moves only it: the series keeps its weekday or day of the
  month. Writing the rule again takes the pattern from the task's date. **Undone** reopens only that occurrence;
  its successor keeps the series. **Deleting** the task ends the series.
- **Daylight saving**: an occurrence keeps its wall time; one whose time does not exist (the spring gap) is at the
  first minute after it, and the series is back at its own time the day after.
- **The window** shows the rule as a sentence in the editor and on rows, a ↻ on calendar chips and timeline bars,
  and the later occurrences in view as muted ghosts in the week, month and timeline, at most eight per task.
  Ghosts are read-only: Enter or a double-click opens the task. The planned hours count tasks, not ghosts.
- **Reminders** need nothing of their own: the next occurrence is a new task with its own start.
- **`plan.json`** carries the rule; the read-only page marks a repeating task; the calendar feed repeats the event
  with an `RRULE` (docs/export.md).

## AI engines

One shared interface with several providers, chosen in the settings and per input:

- **Mistral** via the Vibe CLI
- **Claude** via `claude -p` (the user's subscription)
- **Local**: the local model Omarchy runs (found through Omarchy's status file, with Omarchy's key read from its
  file for each request and never stored), or a model of the user's own via Ollama or an OpenAI-compatible endpoint
- **Command**: any command line that reads the prompt on stdin and writes JSON on stdout

Until the user chooses, the default engine follows `omarchy default agent` (`claude` or `local`), and is `vibe`
otherwise.

All engines get the same prompt and must return JSON following the same schema (`docs/ai-schema.json`).
The app validates the answer; an invalid answer is shown as an error in the window with the engine's raw answer,
never as silent loss. No API keys in the app or in the repo. See ADR 0002.

## Settings

`config.toml` is the only source of the settings. The settings panel (`,` or `Ctrl+,`, the gear beside `?`),
`omaplan config get|set|unset|list`, the MCP tools `config_list`/`config_get`/`config_set` and a text editor all
read and write the same file, through `actions`; a write keeps comments, unknown keys and the 0.1 names. The window
follows the file live. The panel has three sections:

- **AI engine**: default engine, model per engine (`--model` for vibe and claude), endpoint and API for local, the
  command line, compare and timeout, and whether each tool is installed (`omaplan engines`). Test sends one short
  real request when pressed – never on its own – and shows the answer and the time, or a clear error.
- **Date and time**: language; how 12/11 is read (day/month or month/day); whether 12.12 is a time or a date; the
  first day of the week; 24- or 12-hour clock. Unset keys follow the language (both English and Danish: day/month,
  12.12 a time, Monday, 24 hours). The parser, the date annotation for the AI, and every display follow it; the
  panel previews how a few examples are read.
- **Project colours**: a palette slot from the Omarchy theme per project (`[projects]`), never a free colour, lifted
  until it reads on the background. The colour shows on the project tag and on calendar blocks and timeline bars, in
  the window and the read-only edition; the priority edge is unchanged.

Fully keyboard-driven (Tab, ← / →, Alt+1/2/3, Ctrl+E opens the file, Esc closes).

## AI integration (core requirement)

Omaplan must be fully operable by any AI agent on an Omarchy machine (Claude Code, Codex, Mistral Vibe,
OpenCode and others), as well as by the user. Everything you can do in the GUI you can do from the command line.
See ADR 0004.

### Command line

Like Hype: every command takes `--json`, exit 0/1, errors on stderr, `QT_QPA_PLATFORM=offscreen`, stable ids,
and `--help` with examples. Dates accept ISO and expressions in English or Danish ("tomorrow", "friday 12",
"i morgen").

- `omaplan open` – GUI (default without arguments)
- `omaplan add "<free text>" [--engine …] [--yes]` – AI proposal; without `--yes` the proposal is printed, with it
  it is stored
- `omaplan new --title T [--start …] [--duration …] [--deadline …] [--project …] [--priority …] [--repeat …]` –
  create directly, without AI
- `omaplan list [--today|--week|--from … --to …] [--project] [--status] [--json]`, `omaplan show <id>`; `--today`
  and `--week` list the tasks dated in the period or running across it plus every open overdue task, never an
  undated one
- `omaplan edit <id> [fields]`, `omaplan move <id> <when>`, `omaplan done <id>` (on a repeating task it also
  creates and names the next occurrence), `omaplan undone <id>`, `omaplan rm <id>`; `show` and `list --json` give a
  rule as a typed object (`repeat`: `rule`, `frequency`, `interval`, `weekdays`, `until`, `count`, …)
- `omaplan projects`, `omaplan summary [--week|--month]` – short text/JSON summary to give an agent context
- `omaplan undo` – undo the latest change, whether it came from the GUI or the CLI
- `omaplan doctor` – read-only health checks (database, schema, WAL, undo history, tasks, config.toml, plan.json,
  the engine's tool, the agent skill, the reminders); exit 1 with each problem and its fix on stderr
- `omaplan due [--notify]` – the open tasks whose reminder is due; `--notify` sends each one once as a desktop
  notification; `omaplan reminders install|uninstall|status` – the systemd user timer that runs it every minute
  (see Reminders)
- `omaplan snapshot <path>`, `omaplan ics [path]` (the calendar feed), `omaplan serve …` (read-only edition, phase 3)
- `omaplan mcp` – MCP server over stdio with the same actions as tools
- `omaplan skill install` – install the bundled agent skill in every agent directory that exists
  (`~/.claude/skills`, `~/.codex`, `~/.vibe`, `~/.config/opencode` and others); `omaplan skill uninstall` removes it

Global options: `--db <path>` and `--lang da|en` (interface language, see below).

### Live

GUI and CLI share the database. Changes from an agent show up in an open window at once (the GUI watches the
database for changes), briefly marked with the source of the change ("from CLI"). Concurrent writes are safe
(SQLite transactions, WAL, busy timeout).

### Agent skill

A short skill bundled in the binary: what Omaplan is, when the agent should use it ("put it in my plan",
"what do I have this week"), the most important commands with examples, and the rule to show proposals before
`--yes`, unless the user has asked to store directly.

## Reminders

Omaplan notifies only when the user turns reminders on with `omaplan reminders install`: a systemd user service and
timer (`OnCalendar=minutely`, `Persistent=true`) under `$XDG_CONFIG_HOME/systemd/user` that run `omaplan due
--notify` with the binary that installed them. Nothing installs them implicitly, the window keeps no timer of its
own, and `uninstall` removes exactly the two files `install` wrote.

- A task with a start time is due from `reminders.lead_minutes` (default 0) before its start until an hour after
  it. A task dated today without a time, and a deadline today, are due from `reminders.morning` (default 8; `off`
  for none), or by the deadline's own time when that is earlier. Done tasks never are.
- Each reminder (task, kind, moment) is sent once and then recorded in the database (table `notified`, one owner:
  the store), so a second run is silent, a crash between sending and recording sends it twice at worst, a new start
  time re-arms it and done ends it.
- A notification is a D-Bus `Notify` call through `busctl`, as Omarchy sends them: app name Omaplan, icon
  `omaplan`, normal urgency, the title as the summary (plain text) and the time and project as the body, markup
  escaped. Every value is one argument; no shell is involved.

## Read-only edition on the tailnet (addition, phase 3)

The plan can be read from a phone or another machine on the user's Tailscale network, read-only.

- After every change the app writes a snapshot, `plan.json`, atomically (write beside, rename). Format:
  `docs/export.md`.
- `omaplan serve` runs on a machine that can act as server and shows the snapshot as a small, server-rendered
  HTML page (overview, list and timeline, mobile friendly, Omarchy dark) plus `/plan.json`. No writing, no
  JavaScript required. The page is in English or Danish, following the browser's language.
- `/plan.ics` is the same snapshot as an iCalendar feed, so a phone's calendar app can subscribe to the plan;
  `omaplan ics` writes it without a server. Read-only like the page; the mapping is in `docs/export.md`.
- Binds to `127.0.0.1` by default; shared on the tailnet with `tailscale serve`. No login of its own: access =
  tailnet.
- How the snapshot gets to the server machine is the user's choice (Syncthing, rsync over Tailscale, or the
  server is the same machine). The README shows the rsync example.

## Omarchy conventions (from the omarchy-app skill)

Follows the theme live (colours from `colors.toml`, and Omarchy's font: fontconfig's `monospace`, which
`omarchy-font-set` writes), follows Omarchy's language live (all strings through `qsTr`/`tr`, translations in
`src/i18n/<code>.json`; English and Danish are complete, see `docs/translating.md`), Omarchy's text size, corners from
Hyprland, keyboard first (`?` shows the keys, `q` quits, Space is the main action, Ctrl+Z/Ctrl+Shift+Z), atomic
saving, errors shown in the window. Built with CMake; the package recipe lives in omarchy-pkgs, and the
package puts it in the app launcher.

## Interface language

The interface language is the first of: `--lang`, `language` in `config.toml`, Omarchy's language file, the system
locale (when it has a catalog), English. A chosen language without a catalog still counts: the strings stay
English, and dates, numbers and the layout direction follow the language. The GUI, the CLI's human-readable
output, error messages and date formats are translated. `--json`, JSON field names, MCP tool names and
descriptions, code and documentation are always English. User input may be in any language.

## Outside the first version

Replanning, import from calendars (.ics) and writing back from a calendar (the read-only feed
exists), Google Calendar, sync between machines,
writing through the read-only edition.

## Phases

1. **Core** (Mistral builds): data model and store, AI engines with Mistral and Claude, input and proposal,
   the four views, the whole command line except `serve`, live updates from the CLI, agent skill, tests.
2. **Second pass** (Claude): review and improvement of phase 1, `omaplan mcp`, compare mode,
   polishing the views, Danish translation.
3. **Read-only edition**: `snapshot` and `serve`.
4. **Independent review** (Codex) before installation.
