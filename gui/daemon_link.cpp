#include "gui/daemon_link.h"

#include "proto/siphon_proto.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>

namespace P = siphon::proto;

namespace siphon::gui {
namespace {

// nlohmann::json and QJsonObject both parse and print the same JSON, and the
// cheapest bridge between them is the text itself. These frames are a few
// hundred bytes; a hand-written converter would be more code and one more place
// for a type to be mapped wrong.
QJsonObject toQt(const nlohmann::json& j) {
    const std::string text = j.dump();
    return QJsonDocument::fromJson(QByteArray::fromRawData(text.data(), int(text.size())))
        .object();
}

nlohmann::json fromQt(const QJsonObject& o) {
    const QByteArray text = QJsonDocument(o).toJson(QJsonDocument::Compact);
    return nlohmann::json::parse(text.constData(), nullptr, false);
}

}  // namespace

DaemonLink::DaemonLink(QObject* parent) : QObject(parent) {
    m_retry = new QTimer(this);
    m_retry->setInterval(2000);
    connect(m_retry, &QTimer::timeout, this, &DaemonLink::open);
}

DaemonLink::~DaemonLink() = default;

bool DaemonLink::isConnected() const { return m_client && m_client->connected(); }

bool DaemonLink::hasFeature(int feature) const {
    return feature < m_daemonInfo.value("features").toInt();
}

bool DaemonLink::mediaAvailable() const {
    // Both halves. The feature bit says this daemon understands media tasks at
    // all; `media` says it found something to run. An old daemon reports
    // neither, and a new one on a machine without yt-dlp reports only the first.
    return hasFeature(int(P::Feature::MediaDownload)) &&
           m_daemonInfo.value("media").toBool();
}

void DaemonLink::open() {
    if (isConnected()) {
        m_retry->stop();
        return;
    }

    auto client = std::make_unique<Client>();
    std::string error;
    if (!client->connect("gui", error)) {
        // One attempt at starting it ourselves, then fall back to retrying --
        // if siphond is genuinely broken, spawning it every two seconds forever
        // is a fork bomb with a progress bar.
        if (!m_spawnAttempted && trySpawnDaemon()) {
            m_spawnAttempted = true;
            m_retry->setInterval(500);
            m_retry->start();
            return;
        }
        m_retry->setInterval(2000);
        m_retry->start();
        return;
    }

    m_client = std::move(client);
    m_daemonInfo = toQt(m_client->daemon_info());
    m_mismatch = QString::fromStdString(m_client->mismatch());
    m_retry->stop();
    m_spawnAttempted = false;

    m_client->on_event([this](const nlohmann::json& message) {
        const QJsonObject o = toQt(message);
        const QString type = o.value("type").toString();
        if (type == QLatin1String(P::msg::kProgress)) {
            QVector<QJsonObject> updates;
            const QJsonArray array = o.value("tasks").toArray();
            updates.reserve(array.size());
            for (const auto& v : array) updates.push_back(v.toObject());
            emit taskProgress(updates);
        } else if (type == QLatin1String(P::msg::kTaskState)) {
            emit taskStateChanged(o.value("id").toInt(), o.value("state").toString(),
                                  o.value("error").toString());
        } else if (type == QLatin1String(P::msg::kTaskGone)) {
            QVector<int> ids;
            const QJsonArray array = o.value("ids").toArray();
            ids.reserve(array.size());
            for (const auto& v : array) ids.push_back(v.toInt());
            if (!ids.isEmpty()) emit tasksRemoved(ids);
        }
    });

    m_notifier = new QSocketNotifier(m_client->handle(), QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &DaemonLink::onReadable);

    QString error_text;
    QJsonObject sub;
    sub["type"] = QLatin1String(P::msg::kSubscribe);
    request(sub, &error_text);

    emit connected();
    if (!m_mismatch.isEmpty()) emit versionMismatch(m_mismatch);
    refreshConfig();
    refresh();
}

void DaemonLink::refreshConfig() {
    if (!m_client) return;
    QJsonObject req;
    req["type"] = QLatin1String(P::msg::kConfig);
    const QJsonObject reply = request(req);
    if (!reply.value("ok").toBool()) return;

    // From scratch rather than merged onto what is here: merging cannot express
    // an override somebody removed, and a stale folder name would then outlive
    // the setting that created it for as long as this window stayed open.
    CategoryRules rules;
    std::string why;
    if (!rules.merge_json(fromQt(reply), why)) {
        // A daemon speaking a shape this build does not understand. The version
        // handshake already said so; carrying on with the built-in table is the
        // graceful half of that, not a second complaint.
        return;
    }
    m_rules = std::move(rules);
    emit categoryRulesChanged();
}

bool DaemonLink::applyCategoryRules(const QJsonObject& changes, QString* error) {
    QJsonObject req = changes;
    req["type"] = QLatin1String(P::msg::kConfig);
    QString transport;
    const QJsonObject reply = request(req, &transport);
    if (!transport.isEmpty()) {
        if (error) *error = transport;
        return false;
    }
    if (!reply.value("ok").toBool()) {
        if (error) *error = reply.value("error").toString();
        return false;
    }
    refreshConfig();
    return true;
}

void DaemonLink::onReadable() {
    // request() drains the socket itself and must not race this. The notifier is
    // disabled across a request, but the guard stays because a future caller
    // spinning the event loop mid-request would otherwise reenter here and read
    // somebody else's reply out from under them.
    if (m_inRequest || !m_client) return;

    std::string error;
    if (!m_client->pump(error)) {
        teardown(QString::fromStdString(error));
    }
}

QJsonObject DaemonLink::request(const QJsonObject& req, QString* error) {
    if (!m_client) {
        if (error) *error = tr("not connected to siphond");
        return {};
    }

    // Events that arrive while waiting are dispatched by Client to the same
    // on_event handler, so a progress push mid-request still reaches the views;
    // it just does not get mistaken for the answer.
    if (m_notifier) m_notifier->setEnabled(false);
    m_inRequest = true;
    std::string err;
    auto reply = m_client->request(fromQt(req), err);
    m_inRequest = false;
    if (m_notifier) m_notifier->setEnabled(true);

    if (!reply) {
        const QString why = QString::fromStdString(err);
        teardown(why);
        if (error) *error = why;
        return {};
    }
    return toQt(*reply);
}

void DaemonLink::teardown(const QString& why) {
    if (!m_client) return;
    delete m_notifier;
    m_notifier = nullptr;
    m_client.reset();
    m_daemonInfo = {};
    m_retry->setInterval(2000);
    m_retry->start();
    emit disconnected(why.isEmpty() ? tr("siphond closed the connection") : why);
}

bool DaemonLink::trySpawnDaemon() {
    // Beside this binary first: in a build tree that is the siphond whose
    // protocol matches, and picking an installed one over it would produce a
    // version mismatch warning about a daemon the developer did not mean to run.
    const QStringList candidates = {
        QCoreApplication::applicationDirPath() + QStringLiteral("/siphond"),
        QDir::homePath() + QStringLiteral("/.local/bin/siphond"),
        QStandardPaths::findExecutable(QStringLiteral("siphond")),
    };
    for (const QString& path : candidates) {
        if (path.isEmpty() || !QFileInfo(path).isExecutable()) continue;
        if (QProcess::startDetached(path, {})) return true;
    }
    return false;
}

void DaemonLink::refresh() {
    if (!m_client) return;
    QJsonObject req;
    req["type"] = QLatin1String(P::msg::kList);
    QString error;
    const QJsonObject reply = request(req, &error);
    if (!reply.value("ok").toBool()) return;

    QVector<TaskInfo> tasks;
    const QJsonArray array = reply.value("tasks").toArray();
    tasks.reserve(array.size());
    for (const auto& v : array) tasks.push_back(TaskInfo::fromJson(v.toObject()));
    emit tasksReloaded(tasks);
}

void DaemonLink::add(const QString& url, const QString& saveDir, int connections,
                     const QString& filename, bool media, const QString& format) {
    QJsonObject req;
    req["type"] = QLatin1String(P::msg::kAdd);
    req["url"] = url;
    if (!saveDir.isEmpty()) req["save_dir"] = saveDir;
    if (!filename.isEmpty()) req["filename"] = filename;
    req["connections"] = connections;
    if (media) {
        req["kind"] = QStringLiteral("media");
        if (!format.isEmpty()) req["format"] = format;
    }

    QString error;
    const QJsonObject reply = request(req, &error);
    if (!error.isEmpty()) {
        emit failed(error);
        return;
    }
    if (!reply.value("ok").toBool()) {
        emit failed(reply.value("error").toString());
        return;
    }
    refresh();
}

void DaemonLink::pause(int id)  {
    QJsonObject r; r["type"] = QLatin1String(P::msg::kPause);  r["task"] = id;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
}

void DaemonLink::resume(int id) {
    QJsonObject r; r["type"] = QLatin1String(P::msg::kResume); r["task"] = id;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
}

void DaemonLink::cancel(int id) {
    QJsonObject r; r["type"] = QLatin1String(P::msg::kCancel); r["task"] = id;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
}

void DaemonLink::remove(int id) {
    QJsonObject r; r["type"] = QLatin1String(P::msg::kRemove); r["task"] = id;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
    else
        refresh();
}

void DaemonLink::setLimits(qint64 bytesPerSec, int maxActive) {
    QJsonObject r;
    r["type"] = QLatin1String(P::msg::kLimit);
    r["bytes_per_sec"] = double(bytesPerSec);
    r["max_active"] = maxActive;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
}

void DaemonLink::setSortByType(bool on) {
    QJsonObject r;
    r["type"] = QLatin1String(P::msg::kConfig);
    r["sort_by_type"] = on;
    const auto reply = request(r);
    if (!reply.value("ok").toBool() && reply.contains("error"))
        emit failed(reply.value("error").toString());
}

}  // namespace siphon::gui

#include "moc_daemon_link.cpp"
