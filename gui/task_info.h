#pragma once
// One download, as the GUI sees it, plus the formatting every view needs.
//
// Deliberately a plain struct rather than a QObject: tasks arrive several times
// a second from the daemon's progress push, and allocating a QObject per update
// to carry six numbers would be the most expensive thing this application does.

#include "core/categories.h"

#include <QJsonObject>
#include <QString>

namespace siphon::gui {

// The sidebar's rows. The first five are states; the rest mirror
// siphon::FileCategory exactly, because the folder a download is filed into and
// the heading it is listed under must never disagree -- see core/categories.h.
enum class Category {
    All, Downloading, Paused, Completed, Failed,
    Compressed, Documents, Music, Programs, Video,
};

Category categoryOf(FileCategory category);

// What to head the sidebar row with. The user's folder name when they set one,
// so the heading a download is listed under and the directory it is in read the
// same; the built-in name when the folder was blanked, because the kind still
// exists even when nothing is filed under it.
QString categoryLabel(FileCategory category, const CategoryRules& rules);

struct TaskInfo {
    int id = 0;
    QString url;
    QString filename;
    QString path;
    QString state;
    QString error;
    qint64 downloaded = 0;
    qint64 total = -1;
    double rate = 0;
    int connections = 0;
    int segments = 0;
    // Connections this task lost and got back. Zero for almost everything; a
    // number here is the only thing separating a download waiting out a backoff
    // from one that has silently stopped, since both show no rate at all.
    int retries = 0;
    bool needsCredentials = false;

    bool running() const { return state == "downloading" || state == "probing"; }
    // Between attempts: still running, nothing moving, and it has already been
    // knocked down at least once.
    bool reconnecting() const { return running() && retries > 0 && rate <= 1.0; }
    bool finished() const { return state == "completed"; }

    // The daemon reports -1 for a size it has not learned yet, and 0 progress is
    // not the same as 0%.
    double fraction() const {
        if (total <= 0) return 0.0;
        return double(downloaded) / double(total);
    }

    // Seconds remaining, or -1 when it cannot be known. A number invented from
    // a rate of zero would count down from infinity, which every download
    // manager that does it gets mocked for.
    qint64 eta() const {
        if (total <= 0 || rate <= 1.0 || !running()) return -1;
        const qint64 left = total - downloaded;
        return left > 0 ? qint64(double(left) / rate) : 0;
    }

    // From a `list` entry. A progress push carries only five fields, so merge()
    // rather than this is what applies one.
    static TaskInfo fromJson(const QJsonObject& o);
    // Apply a progress or task-state push without discarding what it omits.
    void merge(const QJsonObject& o);

    // The rules are passed in rather than looked up: they belong to the daemon
    // connection, and a per-task struct reaching for a global to answer this is
    // how a test ends up needing a live daemon to sort a list.
    Category typeCategory(const CategoryRules& rules) const;

    // What to call this in a list. The daemon only learns the real name from the
    // response, so a task that failed before it got one has none -- and showing
    // "(resolving…)" next to "Error" describes a state it is not in. The URL's
    // last path component is what the user recognises anyway.
    QString displayName() const;
};

QString humanBytes(qint64 n);
QString humanRate(double bytesPerSec);
QString humanEta(qint64 seconds);
QString stateLabel(const QString& state);

}  // namespace siphon::gui
