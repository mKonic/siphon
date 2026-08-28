#pragma once
// The task table, and the filter that turns the sidebar's categories into rows.
//
// The model owns the only copy of what the GUI knows about each task. Every view
// -- the table, the per-download window, the tray tooltip -- reads from here, so
// a progress push updates all of them by touching one place.

#include "gui/task_info.h"

#include <QAbstractTableModel>
#include <QHash>
#include <QSortFilterProxyModel>
#include <QVector>

namespace siphon::gui {

class TaskModel : public QAbstractTableModel {
    Q_OBJECT

public:
    enum Column { Name, Size, Progress, Speed, Eta, Status, ColumnCount };
    // Roles the delegate reads, so it never has to parse a display string back
    // into the number it was made from.
    enum Role {
        TaskIdRole = Qt::UserRole + 1,
        FractionRole,
        StateRole,
        CategoryRole,
        TaskRole,
    };

    explicit TaskModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation o,
                        int role = Qt::DisplayRole) const override;

    const TaskInfo* find(int id) const;
    int rowOf(int id) const;
    QVector<TaskInfo> tasks() const { return m_tasks; }

    // Aggregate, for the tray tooltip and the window title.
    double totalRate() const;
    int activeCount() const;

    // The daemon's overrides, so CategoryRole answers with the same table the
    // engine filed the download by. Changing them re-sorts the list: an
    // extension remapped from Programs to Documents moves every matching row.
    void setCategoryRules(const CategoryRules& rules);
    const CategoryRules& categoryRules() const { return m_rules; }

public slots:
    void reload(const QVector<TaskInfo>& tasks);
    void applyProgress(const QVector<QJsonObject>& updates);
    void applyState(int id, const QString& state, const QString& error);
    // Drop rows for tasks the daemon no longer has. Returns the ids that
    // were actually here, so a caller can close what it opened for them.
    QVector<int> removeTasks(const QVector<int>& ids);

signals:
    // Emitted the moment a task reaches "completed", once per task -- what the
    // notification and the tray balloon hang off. Distinct from applyState,
    // which also fires for every intermediate transition.
    void taskCompleted(const TaskInfo& task);
    void taskFailed(const TaskInfo& task);
    void aggregateChanged();

private:
    void emitRowChanged(int row);

    QVector<TaskInfo> m_tasks;
    QHash<int, int> m_rowById;
    CategoryRules m_rules;
};

// The sidebar's selection, as a filter. Status categories test the state;
// type categories test the extension.
class CategoryFilter : public QSortFilterProxyModel {
    Q_OBJECT

public:
    explicit CategoryFilter(QObject* parent = nullptr);
    void setCategory(Category category);
    Category category() const { return m_category; }

protected:
    bool filterAcceptsRow(int row, const QModelIndex& parent) const override;
    bool lessThan(const QModelIndex& left, const QModelIndex& right) const override;

private:
    Category m_category = Category::All;
};

}  // namespace siphon::gui
