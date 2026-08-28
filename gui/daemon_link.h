#pragma once
// The GUI's connection to siphond, as Qt signals.
//
// Wraps siphon::Client rather than reimplementing the protocol, so the GUI gets
// the same version handshake the CLI does. That handshake is the one piece every
// client is tempted to skip and the one piece whose absence turns a version skew
// into an unexplainable bug.
//
// Threading: none. Client's socket is watched with a QSocketNotifier and read
// from the GUI thread, because every frame this application receives is a few
// hundred bytes of JSON and a thread to carry them would cost more in
// synchronisation than it could ever save. request() blocks for its reply, which
// on a unix socket to a local daemon is microseconds.

#include "core/client.h"
#include "gui/task_info.h"

#include <QJsonObject>
#include <QObject>
#include <QVector>
#include <memory>

class QSocketNotifier;
class QTimer;

namespace siphon::gui {

class DaemonLink : public QObject {
    Q_OBJECT

public:
    explicit DaemonLink(QObject* parent = nullptr);
    ~DaemonLink() override;

    bool isConnected() const;
    QString mismatch() const { return m_mismatch; }
    QJsonObject daemonInfo() const { return m_daemonInfo; }
    bool hasFeature(int feature) const;
    // Whether siphond found a usable yt-dlp. Reported by the daemon rather than
    // looked for here: the GUI and the daemon are not necessarily the same
    // machine's PATH, and the daemon is the one that has to run it.
    bool mediaAvailable() const;

    // Blocking request/reply. Returns an empty object and sets `error` on
    // failure; a daemon-level refusal comes back as an object with ok=false.
    QJsonObject request(const QJsonObject& req, QString* error = nullptr);

    // The verbs, so no caller has to know the wire spelling.
    void add(const QString& url, const QString& saveDir, int connections,
             const QString& filename = QString(), bool media = false,
             const QString& format = QString());
    void pause(int id);
    void resume(int id);
    void cancel(int id);
    void remove(int id);
    void setLimits(qint64 bytesPerSec, int maxActive);
    void setSortByType(bool on);

    // The daemon's category rules as of the last `config` exchange. Held here
    // rather than worked out locally because the daemon is the half that creates
    // the folder: a sidebar heading derived from a second opinion would name a
    // directory that does not exist.
    const CategoryRules& categoryRules() const { return m_rules; }
    // Send an override map (either or both of "folders" and "extensions", the
    // same shape `config` takes) and adopt what comes back. Returns the daemon's
    // refusal in `error`, which is a sentence meant for a user.
    bool applyCategoryRules(const QJsonObject& changes, QString* error = nullptr);

public slots:
    // Idempotent. Safe to call repeatedly; it is what the retry timer does.
    void open();
    void refresh();
    // Re-read the daemon's config. Called on connect, and after anything that
    // could have changed it -- including a change made by the CLI, which this
    // window has no other way to hear about.
    void refreshConfig();

signals:
    void connected();
    void disconnected(const QString& why);
    void versionMismatch(const QString& text);
    void failed(const QString& what);           // a verb the daemon refused
    void tasksReloaded(const QVector<TaskInfo>& tasks);
    void taskProgress(const QVector<QJsonObject>& updates);
    void taskStateChanged(int id, const QString& state, const QString& error);
    // Removed by somebody else -- another client's `remove`, or a `clear`.
    void tasksRemoved(const QVector<int>& ids);
    void categoryRulesChanged();

private:
    void onReadable();
    void teardown(const QString& why);
    // Start siphond ourselves when nothing answers. With the systemd units
    // installed the socket is activated and this never runs; in a plain build
    // tree it is the difference between the GUI working and the GUI showing an
    // error nobody can act on.
    bool trySpawnDaemon();

    std::unique_ptr<Client> m_client;
    QSocketNotifier* m_notifier = nullptr;
    QTimer* m_retry = nullptr;
    QJsonObject m_daemonInfo;
    CategoryRules m_rules;
    QString m_mismatch;
    bool m_spawnAttempted = false;
    bool m_inRequest = false;
};

}  // namespace siphon::gui
