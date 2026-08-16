#include "gui/task_info.h"

#include <QFileInfo>
#include <QJsonValue>
#include <QObject>
#include <QUrl>

namespace siphon::gui {

TaskInfo TaskInfo::fromJson(const QJsonObject& o) {
    TaskInfo t;
    t.id = o.value("id").toInt();
    t.url = o.value("url").toString();
    t.filename = o.value("filename").toString();
    t.path = o.value("path").toString();
    t.state = o.value("state").toString();
    t.error = o.value("error").toString();
    t.downloaded = qint64(o.value("downloaded").toDouble());
    t.total = o.contains("total") ? qint64(o.value("total").toDouble()) : -1;
    t.rate = o.value("rate").toDouble();
    t.connections = o.value("connections").toInt();
    t.segments = o.value("segments").toInt();
    // Absent means none, and a full list is the thing that clears a count left
    // over from a previous run of the same task.
    t.retries = o.value("retries").toInt();
    t.needsCredentials = o.value("needs_credentials").toBool();
    return t;
}

void TaskInfo::merge(const QJsonObject& o) {
    // Only what is present. A progress frame is five fields by design -- Chrome
    // rejects any frame over 1 MiB and a busy daemon must not grow its push in
    // proportion to how busy it is -- so treating an absent field as empty here
    // would blank the filename several times a second.
    if (o.contains("state")) state = o.value("state").toString();
    if (o.contains("downloaded")) downloaded = qint64(o.value("downloaded").toDouble());
    if (o.contains("total")) total = qint64(o.value("total").toDouble());
    if (o.contains("rate")) rate = o.value("rate").toDouble();
    if (o.contains("connections")) connections = o.value("connections").toInt();
    if (o.contains("segments")) segments = o.value("segments").toInt();
    if (o.contains("retries")) retries = o.value("retries").toInt();
    if (o.contains("filename")) filename = o.value("filename").toString();
    if (o.contains("path")) path = o.value("path").toString();
    if (o.contains("url")) url = o.value("url").toString();
    if (o.contains("needs_credentials")) needsCredentials = o.value("needs_credentials").toBool();
    // An error is sticky in the wrong direction otherwise: a task that failed,
    // was given credentials and resumed would keep showing the old reason.
    if (o.contains("error")) error = o.value("error").toString();
    else if (running()) error.clear();
}

QString TaskInfo::displayName() const {
    if (!filename.isEmpty()) return filename;

    // The path of the URL, minus the query string -- a signed CDN link puts the
    // whole signature after a '?', and QUrl::fileName would otherwise be right
    // but QUrl is worth using precisely so this does not have to be hand-parsed.
    const QString name = QUrl(url).fileName();
    if (!name.isEmpty()) return name;
    return url.isEmpty() ? QString() : url;
}

Category categoryOf(FileCategory category) {
    switch (category) {
        case FileCategory::Compressed: return Category::Compressed;
        case FileCategory::Documents:  return Category::Documents;
        case FileCategory::Music:      return Category::Music;
        case FileCategory::Programs:   return Category::Programs;
        case FileCategory::Video:      return Category::Video;
        case FileCategory::Other:      return Category::All;
    }
    return Category::All;
}

Category TaskInfo::typeCategory(const CategoryRules& rules) const {
    // One table, in core, shared with the engine that files the download into
    // the matching folder -- and one set of overrides on top of it, taken from
    // the daemon that applied them. A copy of either here would drift, and a
    // file listed under Programs but saved in Video/ looks like a bug in
    // neither.
    return categoryOf(rules.category_of(displayName().toStdString()));
}

QString categoryLabel(FileCategory category, const CategoryRules& rules) {
    const QString folder = QString::fromStdString(rules.category_dir(category));
    if (!folder.isEmpty()) return folder;
    // Blanked on purpose: this kind goes to the base directory. It is still a
    // kind and still worth a row, so fall back to the built-in name rather than
    // to nothing.
    return QString::fromStdString(siphon::category_dir(category));
}

QString humanBytes(qint64 n) {
    if (n < 0) return QStringLiteral("—");
    // KiB, not KB. Dividing by 1024 and writing KB is what makes a 3.81 MB file
    // here and a 4.0 MB file in a browser look like two different files, and the
    // CLI already reports the honest units.
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(n);
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    return u == 0 ? QStringLiteral("%1 B").arg(qint64(v))
                  : QStringLiteral("%1 %2").arg(v, 0, 'f', v < 10 ? 2 : 1).arg(units[u]);
}

QString humanRate(double bytesPerSec) {
    if (bytesPerSec <= 0) return QString();
    return humanBytes(qint64(bytesPerSec)) + QStringLiteral("/s");
}

QString humanEta(qint64 seconds) {
    if (seconds < 0) return QStringLiteral("—");
    if (seconds < 60) return QStringLiteral("%1 sec").arg(seconds);
    if (seconds < 3600)
        return QStringLiteral("%1 min %2 sec").arg(seconds / 60).arg(seconds % 60);
    if (seconds < 86400)
        return QStringLiteral("%1 hr %2 min").arg(seconds / 3600).arg((seconds % 3600) / 60);
    return QStringLiteral("%1 d %2 hr").arg(seconds / 86400).arg((seconds % 86400) / 3600);
}

QString stateLabel(const QString& state) {
    if (state == "queued")      return QObject::tr("Queued");
    if (state == "probing")     return QObject::tr("Connecting");
    if (state == "downloading") return QObject::tr("Downloading");
    if (state == "paused")      return QObject::tr("Paused");
    if (state == "completed")   return QObject::tr("Complete");
    if (state == "failed")      return QObject::tr("Error");
    if (state == "cancelled")   return QObject::tr("Cancelled");
    return state;
}

}  // namespace siphon::gui
