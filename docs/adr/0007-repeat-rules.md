# 0007 – A repeating task is its current occurrence, with an RRULE subset

Status: decided 2026-11-29.

Until 0.3, "newsletter every Thursday in November" was turned into four tasks by the AI, and a series without an
end could not be written at all. Omaplan now has repeat rules. This records the model, because it is both a
database schema and a product decision that every surface (window, CLI, MCP, AI, `plan.json`, the calendar feed,
reminders) follows.

## Decision

**A task may carry one rule, and the task is the series' current occurrence.** There is no separate "series"
object. Completing the task marks it done and creates the next occurrence as a new task: the same title, notes,
project, priority, duration and capture, the start and deadline moved by the rule, and the rule itself. The done
task keeps no rule, so at any moment a series lives on exactly one open task.

**The stored form is a small subset of RFC 5545's RRULE, as text** (`tasks.repeat_rule`, schema version 7):
`FREQ=DAILY|WEEKLY|MONTHLY|YEARLY`, `INTERVAL` 1–99, `BYDAY` with plain weekdays (weekly), `BYMONTHDAY` with one
day and `BYMONTH` with one month (monthly, yearly), `WKST`, `BYHOUR` with `BYMINUTE` (one time), and an end as
`UNTIL` (a date) or `COUNT`. Text is parsed once, where it enters (CLI, MCP, the window, an AI answer, the database,
`plan.json`), into a typed `Recurrence` (`src/recurrence.h`: a frequency enum, the interval, a weekday set, the day
and month, the time, and the end as a variant of forever, until and count). Nothing past that boundary handles rule
strings. Input outside the subset is refused with a message that names the part (`BYSETPOS is not supported in a
repeat rule`). A rule already stored that this build cannot read, from a newer version or written by hand, is an
`UnsupportedRule`: kept verbatim, shown as "repeats (unsupported rule)", never expanded, and completing such a task
creates no successor.

**Rules are pinned when stored.** "Every week" written on a Thursday task is stored as `FREQ=WEEKLY;BYDAY=TH`,
"monthly" on the 31st as `BYMONTHDAY=31`. The pin is the series' pattern, so moving one occurrence (by drag, `move`
or the editor) does not move the series: a Thursday series whose current occurrence is moved to Friday continues on
Thursday. Writing the rule again re-pins it to the task's date. The one time pin, `BYHOUR`/`BYMINUTE`, is set only
when an occurrence's time was moved out of a daylight saving gap (02:30 does not exist on the last Sunday of March in
Europe, so that occurrence is at 03:00); it keeps the series' 02:30 for the next one and is dropped again after it.

**One pure function owns the date arithmetic**: `occurrences(task, from, to, limit)` in `src/recurrence.cpp`.
Completing a task, the window's ghost occurrences and the tests call it; the calendar feed hands the same rule to the
calendar app in RFC form, and a test compares the two. It clamps a month day the month lacks to its last day (the
31st is 30 April and 28 February; 29 February yearly is 28 February in other years), counts weeks from `WKST` (taken
from `dates.week_start` when the rule is written in words) for `INTERVAL` > 1, keeps the wall time across daylight
saving, and moves a time in the spring gap to the first minute after it.

**Completing is one step in the change log.** The update of the done task and the creation of the successor are two
rows in `changes` with the same `batch` (the column version 5 added for approving a proposal), so one undo removes
the successor and reopens the task, and one redo does both again. History written before this version has no
`repeat` in its JSON and reads as "no rule", so old undo rows keep working.

### The edge cases, decided

- **Completing late** creates the first occurrence after the task's own date that is not before today. Occurrences
  missed while the task was overdue are skipped, never created as a backlog; `done` says how many it skipped, and
  they count against `COUNT`. Completing on the day itself, or early, gives the next one after the task's date.
- **Undone** reopens only that occurrence. Its successor stays and carries the rule; the reopened task has none.
- **Deleting** a task deletes it and with it the rule: the series ends. The window's message says so, and Ctrl+Z
  brings both back.
- **Editing the rule** of the current occurrence changes the series from it on; an empty value ends it.
- **A rule needs a date**: a task without a start or a deadline cannot repeat, and clearing the last date of a
  repeating task is refused.
- **`COUNT`** counts the task itself: `COUNT=1` has no next occurrence, and completing it ends the series.
- **The window's ghosts**: the week, month and timeline show at most eight later occurrences per task in view, as
  read-only ghosts; the planned hours in day headers count tasks only, since a ghost becomes work only when it is a
  task.

## Alternative considered: a series table with materialised or virtual occurrences

A `series` table holds the rule and the template fields, and occurrences are either virtual (computed for every view,
with an exceptions table for the ones moved, edited or completed) or materialised ahead of time. This is how
calendar apps work, and it would let the views and the feed show every occurrence as an equal.

It loses here because Omaplan is a task list first. With virtual occurrences, every surface that lists, filters,
moves, completes, reminds or exports a task must also understand "an occurrence that is not a row", and the CLI and
MCP would need ids for things that do not exist; exceptions (this one moved, that one done) are the hard part of
every calendar and would be the hard part here. Materialising ahead of time creates rows no one asked for and the
question of how far ahead. With the task as its current occurrence, everything that works on tasks (reminders, the
overview, `list --today`, undo, the snapshot) works on repeating tasks unchanged; the next occurrence is re-armed for
reminders simply because it is a new task. The cost is that future occurrences are not tasks: they are drawn as
ghosts and cannot be edited one by one before their time.

An RRULE subset rather than our own JSON shape was chosen because the calendar feed needs RFC 5545 anyway, agents
and models already know the notation, and a newer build can widen the subset without a schema change: an older
build keeps what it cannot read.

## Consequences

- Schema version 7; an older build refuses a database from this one with its "newer schema" message, as it already
  did for any newer version. `omaplan doctor` knows version 7.
- `plan.json` is version 4: a task carries `repeat` as the typed object `--json` shows. The read-only page marks a
  repeating task but draws no later occurrences, to keep one copy of the arithmetic.
- The calendar feed writes a repeating task as a series: an `RRULE`, a timed one in the plan's zone with a
  `VTIMEZONE` so its wall time holds across daylight saving, and month ends in RFC form
  (`BYMONTHDAY=28,29,30,31;BYSETPOS=-1`). Omaplan's clamping differs from RFC 5545's skipping, and its gap rule
  (03:00) from RFC 5545's (the offset before the gap, so 03:30) for that one occurrence; `docs/export.md` lists
  both.
- AI answers may carry `repeat` (`docs/ai-schema.json`); a malformed one becomes an "unresolved" note on the task
  rather than a rejected answer or a silently dropped rule.
