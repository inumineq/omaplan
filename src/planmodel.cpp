#include "planmodel.h"

#include <QFileInfo>
#include <QQmlEngine>
#include <QTimer>
#include <QUrl>

#include "timeline.h"

PlanModel::PlanModel(Store *store, QObject *parent)
    : QAbstractListModel(parent), m_store(store), m_today(QDate::currentDate()) {
    // A window left open overnight must move "today" along: check once a
    // minute, and on a new day reload, so every proxy re-filters.
    m_dayTimer = new QTimer(this);
    m_dayTimer->setInterval(60 * 1000);
    connect(m_dayTimer, &QTimer::timeout, this, &PlanModel::checkDay);
    m_dayTimer->start();
}

void PlanModel::checkDay() {
    const QDate now = QDate::currentDate();
    if (now == m_today)
        return;
    m_today = now;
    emit todayChanged();
    reload();
}

void PlanModel::reload() {
    beginResetModel();
    QString error;
    m_tasks = m_store->isOpen() ? m_store->tasks(&error) : QList<Task>();
    endResetModel();
    ++m_revision;
    emit revisionChanged();
    emit countChanged();
    if (!m_store->isOpen() && error.isEmpty())
        error = m_storeError;
    if (error != m_error) {
        m_error = error;
        emit errorChanged();
    }
}

void PlanModel::setStoreError(const QString &error) {
    m_storeError = error;
    reload();
}

void PlanModel::followExternalChanges() {
    bool ok = false;
    m_lastDataVersion = m_store->dataVersion(&ok);
    if (!ok)
        m_lastDataVersion = -1;
    m_settle.setSingleShot(true);
    m_settle.setInterval(50);
    connect(&m_settle, &QTimer::timeout, this, &PlanModel::checkExternalChanges);
    // Another process's commit appends to the -wal file (a checkpoint writes
    // the database itself); the folder tells when either is created, replaced
    // or removed, which drops it from the watch, so it is armed again.
    const auto changed = [this] {
        watchDatabase();
        m_settle.start();
    };
    connect(&m_databaseWatcher, &QFileSystemWatcher::fileChanged, this, changed);
    connect(&m_databaseWatcher, &QFileSystemWatcher::directoryChanged, this, changed);
    watchDatabase();
}

void PlanModel::watchDatabase() {
    const QString database = m_store->path();
    if (database.isEmpty() || database == QLatin1String(":memory:"))
        return;
    const QString path = QFileInfo(database).absoluteFilePath();
    const QStringList watched = m_databaseWatcher.files() + m_databaseWatcher.directories();
    for (const QString &candidate : {QFileInfo(path).absolutePath(), path, path + QStringLiteral("-wal")})
        if (!watched.contains(candidate) && QFileInfo::exists(candidate))
            m_databaseWatcher.addPath(candidate);
}

void PlanModel::checkExternalChanges() {
    bool ok = false;
    const int version = m_store->dataVersion(&ok);
    if (!ok || version == m_lastDataVersion)
        return; // nothing new from other processes (own writes come via planChanged)
    m_lastDataVersion = version;
    reload();
    // Name the source of the newest change ("fra CLI" in the GUI).
    QString error;
    Store::Change change;
    QString source;
    if (m_store->newestChange(&change, &error))
        source = change.source;
    emit externalChange(source);
}

QVariantList PlanModel::dayLoads(const QDate &from, int days) const {
    QVariantList out;
    for (int i = 0; i < days; ++i) {
        const DayLoad load = dayLoad(m_tasks, from.addDays(i));
        out.append(QVariantMap{{QStringLiteral("minutes"), load.minutes}, {QStringLiteral("unsized"), load.unsized}});
    }
    return out;
}

int PlanModel::rowCount(const QModelIndex &parent) const {
    return parent.isValid() ? 0 : m_tasks.size();
}

// One role of one task: PlanModel::data, and the ghosts' row maps.
static QVariant roleValue(const Task &task, int role) {
    switch (role) {
    case PlanModel::IdRole: return task.id;
    case PlanModel::TitleRole: return task.title;
    case PlanModel::NotesRole: return task.notes;
    case PlanModel::ProjectRole: return task.project;
    case PlanModel::PriorityRole: return task.priority;
    case PlanModel::StatusRole: return Task::statusToString(task.status);
    case PlanModel::StartRole: return task.start;
    case PlanModel::StartHasTimeRole: return task.startHasTime;
    case PlanModel::StartDateRole: return task.start.isValid() ? task.start.date() : QDate();
    case PlanModel::DurationRole: return task.durationMinutes;
    case PlanModel::DeadlineRole: return task.deadline;
    case PlanModel::DeadlineHasTimeRole: return task.deadlineHasTime;
    case PlanModel::DeadlineDateRole: return task.deadline.isValid() ? task.deadline.date() : QDate();
    case PlanModel::GuessesRole: return task.guesses;
    case PlanModel::CreatedRole: return task.created;
    case PlanModel::ModifiedRole: return task.modified;
    case PlanModel::DayKeyRole:
        return task.start.isValid() || task.deadline.isValid() ? effectiveDate(task).toString(Qt::ISODate) : QString();
    case PlanModel::SpanRole: {
        const TaskSpan span = taskSpan(task);
        return QVariantMap{{QStringLiteral("start"), span.start},
                           {QStringLiteral("end"), span.end},
                           {QStringLiteral("allDay"), span.allDay},
                           {QStringLiteral("toDeadline"), span.toDeadline},
                           {QStringLiteral("mark"), span.mark},
                           {QStringLiteral("markAllDay"), span.markAllDay}};
    }
    case PlanModel::RepeatRole: return repeatText(task.repeat);
    case PlanModel::RepeatTextRole: return describeRepeat(task.repeat, QDate::currentDate());
    default: return {};
    }
}

QVariant PlanModel::data(const QModelIndex &index, int role) const {
    if (!index.isValid() || index.row() < 0 || index.row() >= m_tasks.size())
        return {};
    return roleValue(m_tasks.at(index.row()), role);
}

QString PlanModel::ghostId(const QString &taskId, int index) {
    return taskId + QLatin1Char('#') + QString::number(index);
}

QVariantList PlanModel::ghosts(const QDate &from, const QDate &to) const {
    QVariantList out;
    // Only occurrences still to come: completing an overdue task skips the
    // past ones (Actions::setDone), so a ghost before today would never be.
    const QDate first = from.isValid() && from > m_today ? from : m_today;
    const QHash<int, QByteArray> names = roleNames();
    for (const Task &task : m_tasks) {
        if (task.status != Task::Status::Todo || !std::holds_alternative<Recurrence>(task.repeat))
            continue;
        for (const Occurrence &occurrence : occurrences(task, first, to, kGhostsPerTask)) {
            Task ghost = task;
            ghost.id = ghostId(task.id, occurrence.index);
            ghost.start = occurrence.start;
            ghost.deadline = occurrence.deadline;
            QVariantMap map;
            for (auto it = names.begin(); it != names.end(); ++it)
                map.insert(QString::fromLatin1(it.value()), roleValue(ghost, it.key()));
            map.insert(QStringLiteral("ghost"), true);
            map.insert(QStringLiteral("ghostOf"), task.id);
            out << map;
        }
    }
    return out;
}

QHash<int, QByteArray> PlanModel::roleNames() const {
    return {
        {IdRole, "taskId"},
        {TitleRole, "title"},
        {NotesRole, "notes"},
        {ProjectRole, "project"},
        {PriorityRole, "priority"},
        {StatusRole, "status"},
        {StartRole, "start"},
        {StartHasTimeRole, "startHasTime"},
        {StartDateRole, "startDate"},
        {DurationRole, "durationMinutes"},
        {DeadlineRole, "deadline"},
        {DeadlineHasTimeRole, "deadlineHasTime"},
        {DeadlineDateRole, "deadlineDate"},
        {GuessesRole, "guesses"},
        {CreatedRole, "created"},
        {ModifiedRole, "modified"},
        {DayKeyRole, "dayKey"},
        {SpanRole, "span"},
        {RepeatRole, "repeat"},
        {RepeatTextRole, "repeatText"},
    };
}

static Task taskOf(const QAbstractItemModel *model, const QModelIndex &index) {
    Task task;
    task.id = model->data(index, PlanModel::IdRole).toString();
    task.title = model->data(index, PlanModel::TitleRole).toString();
    task.notes = model->data(index, PlanModel::NotesRole).toString();
    task.project = model->data(index, PlanModel::ProjectRole).toString();
    task.priority = model->data(index, PlanModel::PriorityRole).toInt();
    bool statusOk = false;
    task.status = Task::statusFromString(model->data(index, PlanModel::StatusRole).toString(), &statusOk);
    task.start = model->data(index, PlanModel::StartRole).toDateTime();
    task.startHasTime = model->data(index, PlanModel::StartHasTimeRole).toBool();
    task.durationMinutes = model->data(index, PlanModel::DurationRole).toInt();
    task.deadline = model->data(index, PlanModel::DeadlineRole).toDateTime();
    task.deadlineHasTime = model->data(index, PlanModel::DeadlineHasTimeRole).toBool();
    task.guesses = model->data(index, PlanModel::GuessesRole).toStringList();
    task.created = model->data(index, PlanModel::CreatedRole).toDateTime();
    task.modified = model->data(index, PlanModel::ModifiedRole).toDateTime();
    return task;
}


OverviewModel::OverviewModel(QObject *parent) : SortProxy(parent) {
    setSortRole(PlanModel::StartRole);
}

QDate OverviewModel::agendaDate(const Task &task, const QDate &today) {
    if (isOverdue(task, today) || (!task.start.isValid() && !task.deadline.isValid()))
        return {};
    QDate date = effectiveDate(task);
    if (date < today && task.status == Task::Status::Todo)
        date = today; // started earlier, due later: in progress today
    return date;
}

static QString agendaSection(const Task &task, const QDate &today) {
    if (isOverdue(task, today))
        return QStringLiteral("overdue");
    const QDate date = OverviewModel::agendaDate(task, today);
    return date.isValid() ? date.toString(Qt::ISODate) : QStringLiteral("none");
}

QVariant OverviewModel::data(const QModelIndex &index, int role) const {
    if (role != AgendaSectionRole)
        return SortProxy::data(index, role);
    return agendaSection(taskOf(sourceModel(), mapToSource(index)), QDate::currentDate());
}

QHash<int, QByteArray> OverviewModel::roleNames() const {
    QHash<int, QByteArray> names = SortProxy::roleNames();
    names.insert(AgendaSectionRole, "agendaSection");
    return names;
}

bool OverviewModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    const Task task = taskOf(sourceModel(), sourceModel()->index(sourceRow, 0, sourceParent));
    const QDate today = QDate::currentDate();
    if (isOverdue(task, today))
        return true;
    // Open unscheduled tasks belong on the agenda too (last, "No date").
    if (!task.start.isValid() && !task.deadline.isValid())
        return task.status == Task::Status::Todo;
    const QDate date = agendaDate(task, today);
    return date >= today && date <= today.addDays(7);
}

bool OverviewModel::lessThan(const QModelIndex &left, const QModelIndex &right) const {
    const Task a = taskOf(sourceModel(), left);
    const Task b = taskOf(sourceModel(), right);
    const QDate today = QDate::currentDate();
    const bool overdueA = isOverdue(a, today), overdueB = isOverdue(b, today);
    if (overdueA != overdueB)
        return overdueA;
    const QDate dateA = overdueA ? effectiveDate(a) : agendaDate(a, today);
    const QDate dateB = overdueB ? effectiveDate(b) : agendaDate(b, today);
    if (dateA.isValid() != dateB.isValid())
        return dateA.isValid();
    if (dateA != dateB)
        return dateA < dateB;
    // Timed tasks in time order before all-day tasks of the same day.
    if (a.startHasTime != b.startHasTime)
        return a.startHasTime;
    if (a.start != b.start)
        return a.start < b.start;
    return a.title < b.title;
}

CalendarModel::CalendarModel(QObject *parent) : SortProxy(parent) {
    setSortRole(PlanModel::StartRole);
}

void CalendarModel::setFrom(const QDate &from) {
    if (m_from == from)
        return;
    beginFilterChange();
    m_from = from;
    emit rangeChanged();
    endFilterChange();
}

void CalendarModel::setTo(const QDate &to) {
    if (m_to == to)
        return;
    beginFilterChange();
    m_to = to;
    emit rangeChanged();
    endFilterChange();
}

void CalendarModel::setRange(const QDate &from, const QDate &to) {
    beginFilterChange();
    m_from = from;
    m_to = to;
    emit rangeChanged();
    endFilterChange();
}

bool CalendarModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    if (!m_from.isValid() || !m_to.isValid())
        return true;
    const Task task = taskOf(sourceModel(), sourceModel()->index(sourceRow, 0, sourceParent));
    // A calendar shows dated tasks only; undated ones live in the list.
    if (!task.start.isValid() && !task.deadline.isValid())
        return false;
    const QDate date = effectiveDate(task);
    return date >= m_from && date <= m_to;
}

bool CalendarModel::lessThan(const QModelIndex &left, const QModelIndex &right) const {
    // Day by day; within a day all-day tasks (shown on top) before timed
    // ones in time order — the order the week view draws them in.
    const Task a = taskOf(sourceModel(), left);
    const Task b = taskOf(sourceModel(), right);
    const QDate dateA = effectiveDate(a), dateB = effectiveDate(b);
    if (dateA != dateB)
        return dateA < dateB;
    if (a.startHasTime != b.startHasTime)
        return !a.startHasTime;
    if (a.start != b.start)
        return a.start < b.start;
    return a.title.localeAwareCompare(b.title) < 0;
}

PlanListModel::PlanListModel(QObject *parent) : SortProxy(parent) {
}

void PlanListModel::setProjectFilter(const QString &filter) {
    if (m_projectFilter == filter)
        return;
    beginFilterChange();
    m_projectFilter = filter;
    emit projectFilterChanged();
    endFilterChange();
}

void PlanListModel::setStatusFilter(const QString &filter) {
    if (m_statusFilter == filter)
        return;
    beginFilterChange();
    m_statusFilter = filter;
    emit statusFilterChanged();
    endFilterChange();
}

void PlanListModel::setGrouping(const QString &grouping) {
    if (m_grouping == grouping)
        return;
    m_grouping = grouping;
    emit groupingChanged();
    invalidate();
}

bool PlanListModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    const Task task = taskOf(sourceModel(), sourceModel()->index(sourceRow, 0, sourceParent));
    if (!m_projectFilter.isEmpty() && task.project != m_projectFilter)
        return false;
    return m_statusFilter.isEmpty() || Task::statusToString(task.status) == m_statusFilter;
}

bool PlanListModel::lessThan(const QModelIndex &left, const QModelIndex &right) const {
    const Task a = taskOf(sourceModel(), left);
    const Task b = taskOf(sourceModel(), right);
    // Grouped by project: projects alphabetically, "no project" last, so
    // each project's rows sit together under one section header.
    if (m_grouping == QLatin1String("project") && a.project != b.project) {
        if (a.project.isEmpty() != b.project.isEmpty())
            return !a.project.isEmpty();
        return a.project.localeAwareCompare(b.project) < 0;
    }
    // Dated tasks by day (timed before all-day), undated last; done ones
    // stay in place so a checked task does not jump away under the cursor.
    const bool datedA = a.start.isValid() || a.deadline.isValid();
    const bool datedB = b.start.isValid() || b.deadline.isValid();
    if (datedA != datedB)
        return datedA;
    const QDate dateA = effectiveDate(a), dateB = effectiveDate(b);
    if (dateA != dateB)
        return dateA < dateB;
    if (a.startHasTime != b.startHasTime)
        return a.startHasTime;
    if (a.start != b.start)
        return a.start < b.start;
    return a.title.localeAwareCompare(b.title) < 0;
}

GanttModel::GanttModel(QObject *parent) : SortProxy(parent) {
    setSortRole(PlanModel::StartRole);
}

void GanttModel::setFrom(const QDate &from) {
    if (m_from == from)
        return;
    beginFilterChange();
    m_from = from;
    emit rangeChanged();
    endFilterChange();
}

void GanttModel::setTo(const QDate &to) {
    if (m_to == to)
        return;
    beginFilterChange();
    m_to = to;
    emit rangeChanged();
    endFilterChange();
}

// Where a task begins on the timeline: its bar, else its deadline mark.
static QDateTime spanBegin(const TaskSpan &span) {
    return span.start.isValid() ? span.start : span.mark;
}

bool GanttModel::filterAcceptsRow(int sourceRow, const QModelIndex &sourceParent) const {
    const TaskSpan span = taskSpan(taskOf(sourceModel(), sourceModel()->index(sourceRow, 0, sourceParent)));
    if (!span.start.isValid() && !span.mark.isValid())
        return false;
    if (!m_from.isValid() || !m_to.isValid())
        return true;
    const QDateTime from(m_from, QTime(0, 0)), end(m_to.addDays(1), QTime(0, 0));
    const bool bar = span.start.isValid() && span.start < end && span.end > from;
    const bool mark = span.mark.isValid() && span.mark >= from && span.mark < end;
    return bar || mark;
}

bool GanttModel::lessThan(const QModelIndex &left, const QModelIndex &right) const {
    const Task a = taskOf(sourceModel(), left), b = taskOf(sourceModel(), right);
    const QDateTime beginA = spanBegin(taskSpan(a)), beginB = spanBegin(taskSpan(b));
    if (beginA != beginB)
        return beginA < beginB;
    return a.title.localeAwareCompare(b.title) < 0;
}

QVariantList GanttModel::pack(const QVariantList &items, double total, double gap, double pad, double spacing) const {
    QList<Timeline::Item> input;
    for (const QVariant &value : items) {
        const QVariantMap map = value.toMap();
        Timeline::Item item;
        item.barStart = map.value(QStringLiteral("barStart")).toDouble();
        item.barEnd = map.value(QStringLiteral("barEnd")).toDouble();
        item.hasMark = map.value(QStringLiteral("hasMark")).toBool();
        item.markStart = map.value(QStringLiteral("markStart")).toDouble();
        item.markEnd = map.value(QStringLiteral("markEnd")).toDouble();
        item.labelWidth = map.value(QStringLiteral("labelWidth")).toDouble();
        input << item;
    }
    static const char *const sides[] = {"inside", "afterBar", "afterMark", "before"};
    QVariantList result;
    for (const Timeline::Placement &p : Timeline::layout(input, {total, gap, pad, spacing}))
        result << QVariantMap{{QStringLiteral("lane"), p.lane},
                              {QStringLiteral("side"), QString::fromLatin1(sides[int(p.side)])},
                              {QStringLiteral("labelStart"), p.labelStart},
                              {QStringLiteral("labelWidth"), p.labelWidth},
                              {QStringLiteral("shortened"), p.shortened},
                              {QStringLiteral("start"), p.start},
                              {QStringLiteral("end"), p.end}};
    return result;
}

QStringList SortProxy::ids() const {
    QStringList result;
    for (int row = 0; row < rowCount(); ++row)
        result << data(index(row, 0), PlanModel::IdRole).toString();
    return result;
}

QVariantList SortProxy::rows() const {
    QVariantList result;
    const QHash<int, QByteArray> names = roleNames();
    for (int row = 0; row < rowCount(); ++row) {
        QVariantMap map;
        const QModelIndex idx = index(row, 0);
        for (auto it = names.begin(); it != names.end(); ++it)
            map.insert(QString::fromLatin1(it.value()), data(idx, it.key()));
        result << map;
    }
    return result;
}

void registerQmlTypes() {
    qmlRegisterType<OverviewModel>("Omaplan", 1, 0, "OverviewModel");
    qmlRegisterType<CalendarModel>("Omaplan", 1, 0, "CalendarModel");
    qmlRegisterType<PlanListModel>("Omaplan", 1, 0, "PlanListModel");
    qmlRegisterType<GanttModel>("Omaplan", 1, 0, "GanttModel");
}
