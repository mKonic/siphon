#include "gui/task_model.h"

#include <QFileIconProvider>
#include <QFileInfo>
#include <QJsonObject>
#include <QSet>

namespace siphon::gui {

TaskModel::TaskModel(QObject* parent) : QAbstractTableModel(parent) {}

int TaskModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : int(m_tasks.size());
}

int TaskModel::columnCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : ColumnCount;
}

const TaskInfo* TaskModel::find(int id) const {
    const int row = m_rowById.value(id, -1);
    return row >= 0 && row < m_tasks.size() ? &m_tasks[row] : nullptr;
}

int TaskModel::rowOf(int id) const { return m_rowById.value(id, -1); }

QVariant TaskModel::headerData(int section, Qt::Orientation o, int role) const {
    if (o != Qt::Horizontal || role != Qt::DisplayRole) return {};
    switch (section) {
        case Name:     return tr("File name");
        case Size:     return tr("Size");
        case Progress: return tr("Progress");
        case Speed:    return tr("Transfer rate");
        case Eta:      return tr("Time left");
        case Status:   return tr("Status");
    }
    return {};
}

QVariant TaskModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.row() >= m_tasks.size()) return {};
    const TaskInfo& t = m_tasks[index.row()];

    switch (role) {
        case TaskIdRole:   return t.id;
        case FractionRole: return t.fraction();
        case StateRole:    return t.state;
        case CategoryRole: return int(t.typeCategory(m_rules));
        case TaskRole:     return QVariant::fromValue(t.id);
        default: break;
    }

    if (role == Qt::DecorationRole && index.column() == Name) {
        static QFileIconProvider provider;
        // By suffix rather than by looking at the file: the file may not exist
        // yet, and stat-ing every row on every repaint would put the whole table
        // on the disk's critical path.
        const QIcon icon = provider.icon(QFileInfo(t.displayName()));
        return icon.isNull() ? QIcon::fromTheme(QStringLiteral("text-x-generic")) : icon;
    }

    if (role == Qt::ToolTipRole) {
        QString tip = t.url;
        if (!t.path.isEmpty()) tip += QStringLiteral("\n") + t.path;
        if (t.needsCredentials)
            tip += tr("\n\nThis download was restored after a restart and no longer "
                      "has the sign-in it was started with.");
        if (!t.error.isEmpty()) tip += QStringLiteral("\n\n") + t.error;
        return tip;
    }

    if (role == Qt::TextAlignmentRole) {
        switch (index.column()) {
            case Size:
            case Speed:
            case Eta:
                return int(Qt::AlignRight | Qt::AlignVCenter);
            default:
                return int(Qt::AlignLeft | Qt::AlignVCenter);
        }
    }

    if (role != Qt::DisplayRole) return {};

    switch (index.column()) {
        case Name:
            // A task still being probed genuinely has no name yet; one that
            // failed never will, and displayName() falls back to the URL.
            if (!t.filename.isEmpty()) return t.filename;
            return t.state == QLatin1String("probing") || t.state == QLatin1String("queued")
                       ? tr("(resolving…)") : t.displayName();
        case Size:
            return t.total > 0 ? humanBytes(t.total) : QStringLiteral("—");
        case Progress:
            // The delegate draws the bar; this is what a copy-paste or an
            // accessibility reader gets.
            return t.total > 0 ? QStringLiteral("%1%").arg(t.fraction() * 100.0, 0, 'f', 1)
                               : QStringLiteral("—");
        case Speed:
            return t.running() ? humanRate(t.rate) : QString();
        case Eta:
            return t.running() ? humanEta(t.eta()) : QString();
        case Status:
            if (t.needsCredentials && !t.finished()) return tr("Needs sign-in");
            // Between attempts. Without this the row reads "Downloading" at
            // 0 B/s with no ETA, which is what a hung download looks like -- the
            // engine is in fact waiting out a backoff and will carry on.
            if (t.reconnecting()) return tr("Reconnecting…");
            return stateLabel(t.state);
    }
    return {};
}

void TaskModel::reload(const QVector<TaskInfo>& tasks) {
    beginResetModel();
    m_tasks = tasks;
    m_rowById.clear();
    for (int i = 0; i < m_tasks.size(); ++i) m_rowById.insert(m_tasks[i].id, i);
    endResetModel();
    emit aggregateChanged();
}

void TaskModel::setCategoryRules(const CategoryRules& rules) {
    m_rules = rules;
    if (m_tasks.isEmpty()) return;
    // Only CategoryRole actually changed, but the proxy re-filters off
    // dataChanged and a role list narrowed to one it does not watch would leave
    // the sidebar showing the old grouping until the next progress push.
    emit dataChanged(index(0, 0), index(int(m_tasks.size()) - 1, ColumnCount - 1));
}

void TaskModel::emitRowChanged(int row) {
    emit dataChanged(index(row, 0), index(row, ColumnCount - 1));
}

void TaskModel::applyProgress(const QVector<QJsonObject>& updates) {
    for (const QJsonObject& o : updates) {
        const int row = m_rowById.value(o.value("id").toInt(), -1);
        if (row < 0) continue;
        m_tasks[row].merge(o);
        emitRowChanged(row);
    }
    if (!updates.isEmpty()) emit aggregateChanged();
}

QVector<int> TaskModel::removeTasks(const QVector<int>& ids) {
    QVector<int> gone;
    for (int id : ids)
        if (m_rowById.contains(id)) gone.push_back(id);
    if (gone.isEmpty()) return gone;

    // A reset rather than per-row removals: a clear takes out an arbitrary
    // scatter of rows at once, and every removal would otherwise renumber the
    // ones after it while the view is still holding the old indices.
    beginResetModel();
    const QSet<int> doomed(gone.begin(), gone.end());
    m_tasks.removeIf([&](const TaskInfo& t) { return doomed.contains(t.id); });
    m_rowById.clear();
    for (int i = 0; i < m_tasks.size(); ++i) m_rowById.insert(m_tasks[i].id, i);
    endResetModel();
    emit aggregateChanged();
    return gone;
}

void TaskModel::applyState(int id, const QString& state, const QString& error) {
    const int row = m_rowById.value(id, -1);
    if (row < 0) {
        // A task the model has never seen -- added from the browser while this
        // window was open. The caller refreshes; nothing to do here.
        return;
    }

    const QString was = m_tasks[row].state;
    m_tasks[row].state = state;
    m_tasks[row].error = error;
    if (state == QLatin1String("completed")) {
        // Fill the bar. The last progress push almost never lands exactly on the
        // final byte, so a completed row would otherwise sit at 99.7% forever.
        if (m_tasks[row].total > 0) m_tasks[row].downloaded = m_tasks[row].total;
        m_tasks[row].rate = 0;
    }
    if (state != QLatin1String("downloading")) m_tasks[row].rate = 0;
    emitRowChanged(row);
    emit aggregateChanged();

    // Only on the transition, so a `list` refresh that re-reports a finished
    // task does not notify about it a second time.
    if (was != state) {
        if (state == QLatin1String("completed")) emit taskCompleted(m_tasks[row]);
        else if (state == QLatin1String("failed")) emit taskFailed(m_tasks[row]);
    }
}

double TaskModel::totalRate() const {
    double total = 0;
    for (const TaskInfo& t : m_tasks)
        if (t.running()) total += t.rate;
    return total;
}

int TaskModel::activeCount() const {
    int n = 0;
    for (const TaskInfo& t : m_tasks)
        if (t.running()) ++n;
    return n;
}

// ---------------------------------------------------------------------------

CategoryFilter::CategoryFilter(QObject* parent) : QSortFilterProxyModel(parent) {
    setDynamicSortFilter(true);
}

void CategoryFilter::setCategory(Category category) {
    if (m_category == category) return;
    m_category = category;
    invalidateFilter();
}

bool CategoryFilter::filterAcceptsRow(int row, const QModelIndex& parent) const {
    const QModelIndex idx = sourceModel()->index(row, 0, parent);
    const QString state = idx.data(TaskModel::StateRole).toString();

    switch (m_category) {
        case Category::All:
            // Cancelled tasks are ones the user threw away. They stay reachable
            // until removed, but they do not belong in the default view.
            return state != QLatin1String("cancelled");
        case Category::Downloading:
            return state == QLatin1String("downloading") ||
                   state == QLatin1String("probing") ||
                   state == QLatin1String("queued");
        case Category::Paused:    return state == QLatin1String("paused");
        case Category::Completed: return state == QLatin1String("completed");
        case Category::Failed:
            return state == QLatin1String("failed") || state == QLatin1String("cancelled");
        default: break;
    }
    return idx.data(TaskModel::CategoryRole).toInt() == int(m_category);
}

bool CategoryFilter::lessThan(const QModelIndex& left, const QModelIndex& right) const {
    // Sort the numeric columns by their number rather than by the string that
    // renders them, or "9.9 MB" sorts after "10.1 GB".
    const int column = left.column();
    if (column == TaskModel::Progress)
        return left.data(TaskModel::FractionRole).toDouble() <
               right.data(TaskModel::FractionRole).toDouble();

    if (column == TaskModel::Size || column == TaskModel::Speed ||
        column == TaskModel::Eta) {
        const auto* model = qobject_cast<const TaskModel*>(sourceModel());
        if (model) {
            const TaskInfo* a = model->find(left.data(TaskModel::TaskIdRole).toInt());
            const TaskInfo* b = model->find(right.data(TaskModel::TaskIdRole).toInt());
            if (a && b) {
                if (column == TaskModel::Size)  return a->total < b->total;
                if (column == TaskModel::Speed) return a->rate < b->rate;
                return a->eta() < b->eta();
            }
        }
    }
    return QSortFilterProxyModel::lessThan(left, right);
}

}  // namespace siphon::gui

#include "moc_task_model.cpp"
