#pragma once

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QLocalServer>
#include <QObject>
#include <QSet>
#include <QTcpServer>
#include <QTimer>
#include <functional>
#include <memory>

class QIODevice;

namespace Spool {
class InstanceLock;
class AppController;
class DownloadManager;
class SourceHub;
class NativeAppWindow;
class OpenRequests;
class RouterController;

class LocalCommandServer final : public QObject {
public:
    LocalCommandServer(AppController *app, RouterController *router, NativeAppWindow *window,
        DownloadManager *downloads, SourceHub *sources, OpenRequests *openRequests);
    ~LocalCommandServer() override;
    bool start(const QString& instance, QString *error);
    // Explicit opt-in only. Publishes the same private capability descriptor;
    // binds IPv4 loopback, including when port zero requests an ephemeral port.
    bool startTcp(const QString& instance, quint16 port, QString *error);
    void stop();

private:
    bool startInternal(const QString& instance, int tcpPort, QString *error);
    void acceptSocket(QIODevice *socket);
    void acceptConnections();
    void dispatch(QIODevice *socket, const QJsonObject& request);
    void finish(QIODevice *socket, const QString& id, const QJsonObject& result);
    void reject(QIODevice *socket, const QString& id, const QString& code, const QString& message);
    QJsonObject state() const;
    QJsonObject focusState() const;
    QJsonObject idleState() const;
    void deliverPointer(const QString& action, const QPointF& local);
#ifdef Q_OS_IOS
    // How one input went through UIKit's keyboard: whether it did, how long
    // the field took to get the keyboard, and how long the insertText: call
    // held the GUI thread, including any first-responder change it made.
    struct IOSTyping {
        bool keyboard = false;
        qint64 attachMs = 0;
        qint64 typeMs = 0;
        void addTo(QJsonObject& result) const;
    };
    void typeOnIOS(QIODevice *socket, const QString& id, const QString& text, std::function<void(IOSTyping)> typed);
#endif
    QJsonObject items(const QJsonObject& args) const;
    void screenshot(QIODevice *socket, const QString& id, const QString& path);
    QString startCapture(const QJsonObject& args);
    void captureFrame();
    void stopCapture(const QString& reason);
    QJsonObject captureStatus() const;

    AppController *m_app;
    RouterController *m_router;
    NativeAppWindow *m_window;
    DownloadManager *m_downloads;
    SourceHub *m_sources;
    OpenRequests *m_openRequests;
    QLocalServer m_server;
    QTcpServer m_tcpServer;
    QSet<QIODevice *> m_connections;
    std::unique_ptr<InstanceLock> m_lock;
    bool m_generatedName = false;
    QString m_descriptorPath;
    QString m_instance;
    QString m_token;
    bool m_settingPending = false;
    Qt::MouseButtons m_pointerButtons = Qt::NoButton;
    QElapsedTimer m_inputClock;

    // Frame capture for load diagnostics: every rendered frame that differs
    // from the last is saved until the screen holds still or a deadline.
    struct Capture {
        bool running = false;
        QString directory;
        QString stopReason;
        int rendered = 0;
        int saved = 0;
        QByteArray lastDigest;
        QElapsedTimer clock;
        QTimer settle;
        QTimer deadline;
        QMetaObject::Connection frames;
        QJsonArray index;
    } m_capture;
};
}
