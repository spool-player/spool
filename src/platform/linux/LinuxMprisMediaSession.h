#pragma once

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QElapsedTimer>
#include <QObject>
#include <QVariantMap>

namespace Spool {

// A snapshot of local playback, independent of the player and any provider.
struct MprisMediaSessionState {
    QString trackId;
    QString title;
    QString artist;
    QString album;
    QString artworkUrl;
    qint64 durationUs = 0;
    qint64 positionUs = 0;
    double rate = 1.0;
    double volume = 1.0;
    QString loopStatus = QStringLiteral("None");
    bool active = false;
    bool paused = false;
    bool advancing = false;
    bool shuffle = false;
    bool canSeek = false;
    bool canGoNext = false;
    bool canGoPrevious = false;
};

class LinuxMprisMediaSession final : public QObject {
    Q_OBJECT

public:
    explicit LinuxMprisMediaSession(
        const QDBusConnection& connection = QDBusConnection::sessionBus(), QObject *parent = nullptr);
    ~LinuxMprisMediaSession() override;

    void update(const MprisMediaSessionState& state, bool discontinuity = false);
    void clear();
    bool registered() const;
    QString serviceName() const;
    QVariantMap properties() const;
    qint64 position() const;
    QDBusObjectPath trackPath() const;

    void play();
    void pause();
    void playPause();
    void stop();
    void next();
    void previous();
    void seek(qint64 offsetUs);
    void setPosition(const QDBusObjectPath& trackId, qint64 positionUs);
    void setRate(double rate);
    void setVolume(double volume);
    void setLoopStatus(const QString& status);
    void setShuffle(bool shuffle);

signals:
    void raiseRequested();
    void quitRequested();
    void playRequested();
    void pauseRequested();
    void playPauseRequested();
    void stopRequested();
    void nextRequested();
    void previousRequested();
    void seekRequested(qint64 positionUs);
    void rateRequested(double rate);
    void volumeRequested(double volume);
    void loopStatusRequested(const QString& status);
    void shuffleRequested(bool shuffle);
    // Position is deliberately absent from propertiesChanged.
    void propertiesChanged(const QVariantMap& changed);
    void seeked(qint64 positionUs);

private:
    QDBusConnection m_connection;
    QString m_serviceName;
    MprisMediaSessionState m_state;
    QElapsedTimer m_positionClock;
};

} // namespace Spool
