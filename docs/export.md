# Export format: `plan.json`

`plan.json` is the snapshot of the plan that `omaplan` writes **atomically** (write beside, rename) to
`~/.local/share/omaplan/plan.json` after every change. `omaplan serve` reads only this file, never the database,
and serves it as the read-only edition together with `/plan.json` (see SPEC.md and ADR 0003).

Machine-readable schema: `docs/export-schema.json` (JSON Schema draft 2020-12, same style as `docs/ai-schema.json`).
An invented example lives in `web/example/plan.json`; `web/test.mjs` validates it against the schema.

## Top level

| Key | Type | Note |
|---|---|---|
| `format` | `"omaplan-plan"` | constant, so the file can be recognised |
| `version` | integer | format version; this edition is `4` (3 had no `repeat` on tasks; 2 had no `clock`, `project_colors` or palette slots in `theme`) |
| `exported` | ISO 8601 **with offset** | time of the export, e.g. `2026-11-23T13:57:00+01:00` |
| `timezone` | IANA name | local time zone, e.g. `Europe/Copenhagen` |
| `language` | BCP 47 | the app's user interface language, e.g. `en` or `da` |
| `theme` | object, optional | theme colours `#RRGGBB`: `accent`, `accent_fg`, `accent_text`, `bg`, `bg_raised`, `fg`, `muted`, `border`, `danger`, `ok`; the palette slots project colours name (`red`, `orange`, `yellow`, `green`, `cyan`, `blue`, `magenta`, `brown`, `bright_red`, `bright_yellow`, `bright_green`, `bright_cyan`, `bright_blue`, `bright_magenta`), each lifted to read on `bg`; and `font`, Omarchy's font family (fontconfig's `monospace`) |
| `clock` | `"24h"` / `"12h"`, optional | how the page writes times (`dates.clock` in `config.toml`); `24h` when absent |
| `project_colors` | object, optional | project name → palette slot (`[projects]` in `config.toml`), only for projects in `tasks` |
| `tasks` | array | every task, see below |

The read-only edition does not use `language` to pick its own language: `omaplan serve` follows the browser's
`Accept-Language` header and `web/app.js` follows `navigator.language` (see `web/MARKUP.md`).

## Tasks

The fields follow the task model in SPEC.md:

| Key | Type | Note |
|---|---|---|
| `id` | UUID | |
| `title` | text, 1–200 characters | |
| `notes` | text, optional | |
| `project` | text, optional | e.g. `"Blog"`, `"Client A"` |
| `priority` | 1–3 | 1 = high |
| `status` | `"todo"` / `"done"` | |
| `start` | optional: `"YYYY-MM-DD"`, `"YYYY-MM-DDTHH:MM"` or `null` | local time, **without offset**. `null`/absent = not scheduled ("No date") |
| `duration_min` | minutes, optional | an all-day task when absent and start has no time |
| `deadline` | date or date and time, optional | local time without offset, separate from start |
| `guessed` | array of `start`, `duration_min`, `deadline`, `project`, `priority` | which fields the AI guessed |
| `repeat` | object, optional | the task's repeat rule, absent when it does not repeat; see below |
| `source` | UUID or `null` | id of the capture in `captures` |
| `created` | ISO 8601 with offset | |
| `modified` | ISO 8601 with offset | |

### Repeat rules

A repeating task is one task with a rule, and the task is the series' **current occurrence** (ADR 0007): completing
it creates the next one as a new task, which takes the rule along. `repeat` is the same typed object `omaplan show
--json` gives, so a reader need not parse RRULE:

```json
"repeat": {
  "rule": "FREQ=WEEKLY;BYDAY=TH;UNTIL=20261231",
  "supported": true,
  "frequency": "weekly",
  "interval": 1,
  "weekdays": ["thursday"],
  "month_day": null,
  "month": null,
  "time": null,
  "until": "2026-12-31",
  "count": null
}
```

| Key | Type | Note |
|---|---|---|
| `rule` | text | the stored rule, a subset of RFC 5545's RRULE (below) |
| `supported` | boolean | `false` for a rule the exporting build cannot read (a newer build's); then only `rule` is there |
| `frequency` | `daily` / `weekly` / `monthly` / `yearly` | |
| `interval` | 1–99 | every *n* days, weeks, months or years |
| `weekdays` | array of weekday names | weekly: the days it falls on |
| `month_day` | 1–31 or `null` | monthly and yearly: the day; a month without it uses its last day (the 31st is 30 April and 28 February) |
| `month` | 1–12 or `null` | yearly: the month |
| `time` | `"HH:MM"` or `null` | the wall time the series keeps when this occurrence's own time was moved out of a daylight saving gap |
| `until` | date or `null` | the last day an occurrence may fall on |
| `count` | integer or `null` | occurrences left, this one included |

The rule subset: `FREQ=DAILY|WEEKLY|MONTHLY|YEARLY`, `INTERVAL`, `BYDAY` with plain weekdays (weekly),
`BYMONTHDAY` with one day (monthly, yearly), `BYMONTH` with one month (yearly), `WKST` (weekly), `BYHOUR` with
`BYMINUTE` (one time), and `UNTIL` (a date) or `COUNT`. Later occurrences are not in `plan.json`; the window
computes them from the rule, and the calendar feed hands the rule to the calendar app.

The read-only page marks a repeating task ("↻ repeats" in its meta line) and shows only the task itself, not its
later occurrences: the page has no occurrence arithmetic of its own, and a second copy of it in `web/app.js` and
`src/render.cpp` could disagree with the one the app uses.

### Dates and times

- `start` and `deadline` are **local time without offset** (`2026-11-27` or `2026-11-27T12:00`); the zone is
  given once at the top level in `timezone`, so `2026-11-27T12:00` means 12:00 local time that day.
- `exported`, `created` and `modified` are instants and carry an **offset** (`2026-11-23T13:57:00+01:00`).
- Nothing is shifted between zones on export; daylight saving time lives in the offset.

### Semantics the views use

- **Not scheduled**: `start` is `null` or absent. Such a task goes in the group **No date** (last) in the list by
  date, and it is **not** shown in the overview or the timeline (a deadline still shows as a mark in the timeline).
- **Overdue**: `status == "todo"`, the task has a date, and the earlier of `start`/`deadline` is before today.
- **All-day task**: `start` without a time and without `duration_min`.
- The **overview** shows today and the next 7 days (8 dates) plus overdue tasks at the top.
- The **timeline** covers every week from the earliest date to the latest (a task's first and last day and its
  deadline). A task spans `start` + `duration_min`; without a duration but with a deadline on a later day it spans
  from `start` to the deadline; otherwise its day (no time) or 30 minutes. A deadline after that, or a task with
  only a deadline, is a mark. A day runs from the earliest start to the latest same-day end of tasks with a time,
  rounded to whole hours, at least 08–18. The full rule is in `web/MARKUP.md`.
- Order within a day: tasks with a time first (by time), then all-day tasks, then priority, then title.

## Calendar feed: `plan.ics`

`omaplan serve` also serves the plan as an iCalendar feed (RFC 5545) at `/plan.ics`, with the content type
`text/calendar; charset=utf-8` and the same headers, limits and methods (GET, HEAD) as the other routes. It is made
from `plan.json` on every request (`Ics::calendar` in `src/ics.cpp`), so the server still never reads the database,
and a snapshot copied to another machine serves the same feed. `omaplan ics` prints the same bytes; `omaplan ics
<path>` writes them atomically with mode 0600. A missing `plan.json` gives 404, one that is no Omaplan snapshot 500.

The feed is **read-only**: Omaplan reads nothing back from a calendar app. It has the same lack of authentication as
the page: access to the address is access to the plan.

### What a task becomes

| Task in `plan.json` | Event |
|---|---|
| `start` with a time | timed `VEVENT`: `DTSTART` = `start`, `DTEND` = `start` + `duration_min`, or + 30 minutes without one (the timeline's default) |
| `start` without a time | all-day `VEVENT` on that day (`DTSTART;VALUE=DATE`, `DTEND` the day after), even with a `duration_min` |
| no `start`, but a `deadline` | all-day `VEVENT` on the deadline's day, `SUMMARY` "Deadline: *title*" |
| neither `start` nor `deadline` | left out |
| `status` `"done"` | the same event, `SUMMARY` prefixed with "✓ " |
| a `repeat` rule this build reads | the same event with an `RRULE`, so the calendar app repeats it (below) |

Every event also has:

- `UID` = `<id>@omaplan`, so a calendar app updates the event instead of adding a new one.
- `DTSTAMP` = `modified` in UTC (`exported` when a task has none), never the time of the request.
- `DESCRIPTION` = `notes`, then "Deadline: `YYYY-MM-DD`" or "Deadline: `YYYY-MM-DD HH:MM`" when the task has a
  deadline. Left out when both are empty.
- `CATEGORIES` = `project`, when there is one.
- `PRIORITY` = 1, 5 or 9 for priority 1, 2 or 3 (iCalendar's high, medium and low).

"Deadline:" is a CLI string (`src/i18n/`), so it is in the interface language of the process writing the feed.
The task order is the order of `tasks`. The calendar has `VERSION:2.0`, `PRODID:-//Omaplan//Omaplan//EN`,
`CALSCALE:GREGORIAN`, `METHOD:PUBLISH`, `X-WR-CALNAME:Omaplan`, and asks to be refreshed hourly
(`REFRESH-INTERVAL;VALUE=DURATION:PT1H`, `X-PUBLISHED-TTL:PT1H`).

### Repeating tasks

A repeating task's event carries an `RRULE`: the rule from `plan.json`, written the way RFC 5545 reads it. The task
is the series' current occurrence, so `DTSTART` is its date and the series runs on from there; a done occurrence has
no rule left (its successor carries it), so the done event and the open series never overlap.

- **Wall time across daylight saving.** A series in UTC would move an hour at every change, so a repeating task
  with a time is written in the plan's zone: `DTSTART;TZID=Europe/Copenhagen:20261203T083000`, with one
  `VTIMEZONE` for the zone in the calendar. Its two observances carry yearly rules (`FREQ=YEARLY;BYMONTH=3;
  BYDAY=-1SU`) when the zone's changes keep such a pattern for 30 years from the first series; otherwise each
  change of those years is written out. A zone without changes keeps UTC times, which then keep their wall time.
  Tasks that do not repeat stay in UTC as before, so a plan without repeating tasks gives the same feed it did.
- **UNTIL has DTSTART's value type** (RFC 5545 3.3.10): a date (`UNTIL=20261231`) for an all-day event, and for a
  timed one the end of that day in the plan's zone as a UTC date-time (`UNTIL=20261231T225959Z`).
- **Month ends.** Omaplan puts "the 31st" on the last day of a shorter month, where RFC 5545 skips the month; the
  feed writes the same dates in RFC form: `BYMONTHDAY=28,29,30,31;BYSETPOS=-1` (and `BYMONTH=2;BYMONTHDAY=28,29;
  BYSETPOS=-1` for 29 February every year).
- **The spring gap.** An occurrence whose time does not exist (02:30 on the last Sunday of March in Europe) is at
  03:00 in Omaplan, the first minute after the gap; RFC 5545 reads it with the offset before the gap, so a
  calendar app shows that one occurrence at 03:30. Once that occurrence is the open task, its rule carries
  `BYHOUR`/`BYMINUTE` with the series' time, so the next day is at 02:30 again in both.
- **The deadline** in `DESCRIPTION` is the current occurrence's.
- A rule the exporting build cannot read (`supported: false`) gives a single event, as the task does in the window.

### Decisions and limits

- **Times are UTC.** `start` is local wall time in the plan's `timezone`; the feed converts it to UTC (`…Z`), which
  every calendar app reads the same way and shows in the device's zone. Floating times are read in whatever zone
  the app picks (some take UTC), and `TZID` would need a `VTIMEZONE` with the zone's rules written out. The
  conversion is only as right as `timezone`: a snapshot written on a machine set to the wrong zone gives wrong
  times. All-day events are dates and have no zone.
- **Done tasks stay** with a "✓ " prefix rather than `STATUS:COMPLETED`, which `VEVENT` does not have (only
  `VTODO`, which few phone calendars show). Leaving out past done tasks would make the feed depend on today's date
  and change every night with no change to the plan.
- **One event per task** (a series for a repeating one). A task with both a start and a deadline is one event at its start, with the deadline in
  the description; the timeline's span from start to a later deadline is not repeated as a multi-day event.
- **Deterministic:** the output depends only on the plan's tasks and `timezone` (and `exported` for a task without
  `modified`), so an unchanged plan gives byte-identical output, whenever and wherever it is made.
- **Untrusted text:** titles, notes and project names may come from an AI or an agent. In every text value `\`,
  `;`, `,` and line breaks are escaped (`\\`, `\;`, `\,`, `\n`) and other control characters are dropped, so no
  text can end its property or start another. Lines end in CRLF and are folded at 75 octets, never inside a UTF-8
  sequence.
- An empty plan is a calendar without events.

## Version history

- **2**: English keys (`exported`, `timezone`, `language`, `theme`, `tasks`; per task `title`, `notes`,
  `project`, `priority`, `duration_min`, `deadline`, `guessed`, `source`, `created`, `modified`).
- **1**: the same content with Danish keys. Not read any more.

## The markup contract (how `serve` writes HTML)

`omaplan serve` renders exactly the same markup server-side as `web/app.js` renders in the browser.
`web/index.html` (English) and `web/index.da.html` (Danish) are the reference renderings of
`web/example/plan.json`. The full contract (elements, classes, data attributes, text formats, the Gantt
algorithm, CSS variables, languages) is in **`web/MARKUP.md`**.

In short:

- The page works **without JavaScript**: the four views are `<section class="view">` elements with the ids
  `overview`, `list`, `list-project` and `timeline` inside `<main id="plan" data-today="YYYY-MM-DD">`; a view is
  chosen with anchors (`#list` etc.) and CSS `:target` (the overview shows by default), or with `?view=list`.
- Colours are CSS variables on `:root` (`--bg`, `--accent`, …), so the server can set the theme live from
  Omarchy; the optional `theme` in `plan.json` maps 1:1 to the variables.
- `web/app.js` fetches `plan.json` from the same origin and renders the same markup again; on `file://` or a
  failed fetch the server-rendered markup stays.
- No external CDNs, fonts or network requests beyond `plan.json` and `i18n/<language>.json` from the same origin.
- All text is HTML-escaped (`&`, `<`, `>`, `"`, `'`).
- Page texts come from `web/i18n/en.json` and `web/i18n/da.json`; the week starts on Monday.
