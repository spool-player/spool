#include "LinuxMprisMediaSession.h"
#include "common/MediaKeys.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDBusAbstractAdaptor>
#include <QDBusMessage>
#include <QDir>
#include <QUrl>

#include <cmath>
#include <limits>

namespace Spool {
namespace {
    constexpr auto objectPath = "/org/mpris/MediaPlayer2";
    constexpr auto playerInterface = "org.mpris.MediaPlayer2.Player";

    qint64 clampPosition(qint64 position, qint64 duration)
    {
        return qBound<qint64>(0, position, duration > 0 ? duration : std::numeric_limits<qint64>::max());
    }

    QString safeArtworkUrl(const QString& value)
    {
        const QUrl url(value, QUrl::StrictMode);
        // Only locally exported artwork is public. Even a remote URL without
        // query parameters may carry credentials in its path or require headers.
        if (!url.isValid() || !url.isLocalFile() || !url.host().isEmpty() || !url.userInfo().isEmpty() || url.hasQuery()
            || url.hasFragment() || !QDir::isAbsolutePath(url.toLocalFile()))
            return {};
        return url.toString(QUrl::FullyEncoded);
    }
}

class MprisRootAdaptor final : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2")
    Q_PROPERTY(bool CanQuit READ canQuit CONSTANT)
    Q_PROPERTY(bool CanRaise READ canRaise CONSTANT)
    Q_PROPERTY(bool HasTrackList READ hasTrackList CONSTANT)
    Q_PROPERTY(QString Identity READ identity CONSTANT)
    Q_PROPERTY(QString DesktopEntry READ desktopEntry CONSTANT)
    Q_PROPERTY(QStringList SupportedUriSchemes READ supportedUriSchemes CONSTANT)
    Q_PROPERTY(QStringList SupportedMimeTypes READ supportedMimeTypes CONSTANT)

public:
    explicit MprisRootAdaptor(LinuxMprisMediaSession *session)
        : QDBusAbstractAdaptor(session)
        , m_session(session)
    {
    }
    bool canQuit() const
    {
        return true;
    }
    bool canRaise() const
    {
        return true;
    }
    bool hasTrackList() const
    {
        return false;
    }
    QString identity() const
    {
        return QStringLiteral("Spool");
    }
    QString desktopEntry() const
    {
        return QStringLiteral("com.sachk.spool");
    }
    // Spool opens media through its own UI, not the optional MPRIS OpenUri.
    QStringList supportedUriSchemes() const
    {
        return {};
    }
    QStringList supportedMimeTypes() const
    {
        return {};
    }

public slots:
    void Raise()
    {
        emit m_session->raiseRequested();
    }
    void Quit()
    {
        emit m_session->quitRequested();
    }

private:
    LinuxMprisMediaSession *m_session;
};

class MprisPlayerAdaptor final : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(QString LoopStatus READ loopStatus WRITE setLoopStatus)
    Q_PROPERTY(double Rate READ rate WRITE setRate)
    Q_PROPERTY(bool Shuffle READ shuffle WRITE setShuffle)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume WRITE setVolume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(double MinimumRate READ minimumRate CONSTANT)
    Q_PROPERTY(double MaximumRate READ maximumRate CONSTANT)
    Q_PROPERTY(bool CanGoNext READ canGoNext)
    Q_PROPERTY(bool CanGoPrevious READ canGoPrevious)
    Q_PROPERTY(bool CanPlay READ canPlay)
    Q_PROPERTY(bool CanPause READ canPause)
    Q_PROPERTY(bool CanSeek READ canSeek)
    Q_PROPERTY(bool CanControl READ canControl CONSTANT)

public:
    explicit MprisPlayerAdaptor(LinuxMprisMediaSession *session)
        : QDBusAbstractAdaptor(session)
        , m_session(session)
    {
        setAutoRelaySignals(false);
        connect(session, &LinuxMprisMediaSession::seeked, this, &MprisPlayerAdaptor::Seeked);
    }
    QString playbackStatus() const
    {
        return property("PlaybackStatus").toString();
    }
    QString loopStatus() const
    {
        return property("LoopStatus").toString();
    }
    double rate() const
    {
        return property("Rate").toDouble();
    }
    bool shuffle() const
    {
        return property("Shuffle").toBool();
    }
    QVariantMap metadata() const
    {
        return property("Metadata").toMap();
    }
    double volume() const
    {
        return property("Volume").toDouble();
    }
    qlonglong position() const
    {
        return m_session->position();
    }
    double minimumRate() const
    {
        return 0.25;
    }
    double maximumRate() const
    {
        return 4.0;
    }
    bool canGoNext() const
    {
        return property("CanGoNext").toBool();
    }
    bool canGoPrevious() const
    {
        return property("CanGoPrevious").toBool();
    }
    bool canPlay() const
    {
        return property("CanPlay").toBool();
    }
    bool canPause() const
    {
        return property("CanPause").toBool();
    }
    bool canSeek() const
    {
        return property("CanSeek").toBool();
    }
    bool canControl() const
    {
        return true;
    }
    void setRate(double value)
    {
        m_session->setRate(value);
    }
    void setVolume(double value)
    {
        m_session->setVolume(value);
    }
    void setLoopStatus(const QString& value)
    {
        m_session->setLoopStatus(value);
    }
    void setShuffle(bool value)
    {
        m_session->setShuffle(value);
    }

public slots:
    void Play()
    {
        m_session->play();
    }
    void Pause()
    {
        m_session->pause();
    }
    void PlayPause()
    {
        m_session->playPause();
    }
    void Stop()
    {
        m_session->stop();
    }
    void Next()
    {
        m_session->next();
    }
    void Previous()
    {
        m_session->previous();
    }
    void Seek(qlonglong offset)
    {
        m_session->seek(offset);
    }
    void SetPosition(const QDBusObjectPath& trackId, qlonglong position)
    {
        m_session->setPosition(trackId, position);
    }

signals:
    void Seeked(qlonglong position);

private:
    QVariant property(const char *name) const
    {
        return m_session->properties().value(QString::fromLatin1(name));
    }
    LinuxMprisMediaSession *m_session;
};

LinuxMprisMediaSession::LinuxMprisMediaSession(const QDBusConnection& connection, QObject *parent)
    : QObject(parent)
    , m_connection(connection)
{
    new MprisRootAdaptor(this);
    new MprisPlayerAdaptor(this);
    connect(this, &LinuxMprisMediaSession::propertiesChanged, this, [this](const QVariantMap& changed) {
        if (!registered())
            return;
        auto message = QDBusMessage::createSignal(QString::fromLatin1(objectPath),
            QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("PropertiesChanged"));
        message << QString::fromLatin1(playerInterface) << changed << QStringList {};
        m_connection.send(message);
    });
    if (!m_connection.isConnected())
        return;
    const QString baseName = QStringLiteral("org.mpris.MediaPlayer2.spool");
    QString name = baseName;
    if (!m_connection.registerService(name)) {
        name = baseName + QStringLiteral(".instance%1").arg(QCoreApplication::applicationPid());
        if (!m_connection.registerService(name))
            return;
    }
    if (!m_connection.registerObject(QString::fromLatin1(objectPath), this, QDBusConnection::ExportAdaptors)) {
        m_connection.unregisterService(name);
        return;
    }
    m_serviceName = name;
}

LinuxMprisMediaSession::~LinuxMprisMediaSession()
{
    clear();
    if (registered()) {
        m_connection.unregisterObject(QString::fromLatin1(objectPath));
        m_connection.unregisterService(m_serviceName);
    }
}

bool LinuxMprisMediaSession::registered() const
{
    return !m_serviceName.isEmpty();
}
QString LinuxMprisMediaSession::serviceName() const
{
    return m_serviceName;
}

QDBusObjectPath LinuxMprisMediaSession::trackPath() const
{
    if (!m_state.active)
        return QDBusObjectPath(QStringLiteral("/org/mpris/MediaPlayer2/TrackList/NoTrack"));
    const QByteArray hash = QCryptographicHash::hash(m_state.trackId.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDBusObjectPath(QStringLiteral("/com/sachk/spool/track/t") + QString::fromLatin1(hash));
}

QVariantMap LinuxMprisMediaSession::properties() const
{
    QVariantMap metadata;
    if (m_state.active) {
        metadata.insert(QStringLiteral("mpris:trackid"), QVariant::fromValue(trackPath()));
        if (m_state.durationUs > 0)
            metadata.insert(QStringLiteral("mpris:length"), m_state.durationUs);
        metadata.insert(QStringLiteral("xesam:title"), m_state.title);
        metadata.insert(QStringLiteral("xesam:artist"), QStringList { m_state.artist });
        metadata.insert(QStringLiteral("xesam:album"), m_state.album);
        const QString artwork = safeArtworkUrl(m_state.artworkUrl);
        if (!artwork.isEmpty())
            metadata.insert(QStringLiteral("mpris:artUrl"), artwork);
    }
    return { { QStringLiteral("PlaybackStatus"),
                 m_state.active ? (m_state.paused ? QStringLiteral("Paused") : QStringLiteral("Playing"))
                                : QStringLiteral("Stopped") },
        { QStringLiteral("LoopStatus"), m_state.loopStatus }, { QStringLiteral("Rate"), m_state.rate },
        { QStringLiteral("Shuffle"), m_state.shuffle }, { QStringLiteral("Metadata"), metadata },
        { QStringLiteral("Volume"), m_state.volume },
        { QStringLiteral("CanGoNext"), m_state.active && m_state.canGoNext },
        { QStringLiteral("CanGoPrevious"), m_state.active && m_state.canGoPrevious },
        { QStringLiteral("CanPlay"), m_state.active }, { QStringLiteral("CanPause"), m_state.active },
        { QStringLiteral("CanSeek"), m_state.active && m_state.canSeek } };
}

qint64 LinuxMprisMediaSession::position() const
{
    if (!m_state.active)
        return 0;
    long double position = m_state.positionUs;
    if (m_state.advancing && !m_state.paused && m_positionClock.isValid())
        position += static_cast<long double>(m_positionClock.nsecsElapsed()) / 1000.0L * m_state.rate;
    const auto maximum = std::numeric_limits<qint64>::max();
    return clampPosition(static_cast<qint64>(qMin(position, static_cast<long double>(maximum))), m_state.durationUs);
}

void LinuxMprisMediaSession::update(const MprisMediaSessionState& state, bool discontinuity)
{
    const QVariantMap before = properties();
    const bool sameTrack = m_state.active && state.active && m_state.trackId == state.trackId;
    m_state = state.active ? state : MprisMediaSessionState {};
    m_state.durationUs = qMax<qint64>(0, m_state.durationUs);
    m_state.positionUs = clampPosition(m_state.positionUs, m_state.durationUs);
    if (!std::isfinite(m_state.rate) || m_state.rate <= 0)
        m_state.rate = 1.0;
    m_state.volume = std::isfinite(m_state.volume) ? qBound(0.0, m_state.volume, 1.0) : 1.0;
    m_positionClock.start();
    QVariantMap changed;
    const QVariantMap after = properties();
    for (auto it = after.cbegin(); it != after.cend(); ++it)
        if (before.value(it.key()) != it.value())
            changed.insert(it.key(), it.value());
    if (!changed.isEmpty())
        emit propertiesChanged(changed);
    if (sameTrack && discontinuity)
        emit seeked(m_state.positionUs);
}

void LinuxMprisMediaSession::clear()
{
    update({});
}
void LinuxMprisMediaSession::play()
{
    if (m_state.active && acceptMediaKey(Qt::Key_MediaPlay))
        emit playRequested();
}
void LinuxMprisMediaSession::pause()
{
    if (m_state.active && acceptMediaKey(Qt::Key_MediaPause))
        emit pauseRequested();
}
void LinuxMprisMediaSession::playPause()
{
    if (m_state.active && acceptMediaKey(Qt::Key_MediaTogglePlayPause))
        emit playPauseRequested();
}
void LinuxMprisMediaSession::stop()
{
    if (m_state.active && acceptMediaKey(Qt::Key_MediaStop)) {
        emit stopRequested();
        clear();
    }
}
void LinuxMprisMediaSession::next()
{
    if (m_state.active && m_state.canGoNext)
        emit nextRequested();
}
void LinuxMprisMediaSession::previous()
{
    if (m_state.active && m_state.canGoPrevious)
        emit previousRequested();
}

void LinuxMprisMediaSession::seek(qint64 offsetUs)
{
    if (!m_state.active || !m_state.canSeek)
        return;
    if (offsetUs && !acceptMediaKey(offsetUs < 0 ? Qt::Key_AudioRewind : Qt::Key_AudioForward))
        return;
    const qint64 current = position();
    const qint64 maximum = std::numeric_limits<qint64>::max();
    const qint64 target = offsetUs > maximum - current ? maximum : current + offsetUs;
    emit seekRequested(clampPosition(target, m_state.durationUs));
}

void LinuxMprisMediaSession::setPosition(const QDBusObjectPath& trackId, qint64 positionUs)
{
    if (!m_state.active || !m_state.canSeek || trackId.path() != trackPath().path() || positionUs < 0)
        return;
    emit seekRequested(clampPosition(positionUs, m_state.durationUs));
}

void LinuxMprisMediaSession::setRate(double rate)
{
    if (!m_state.active || !std::isfinite(rate))
        return;
    if (rate == 0)
        pause();
    else if (rate >= 0.25 && rate <= 4.0)
        emit rateRequested(rate);
}

void LinuxMprisMediaSession::setVolume(double volume)
{
    if (std::isfinite(volume))
        emit volumeRequested(qBound(0.0, volume, 1.0));
}

void LinuxMprisMediaSession::setLoopStatus(const QString& status)
{
    if (status == QLatin1String("None") || status == QLatin1String("Track") || status == QLatin1String("Playlist"))
        emit loopStatusRequested(status);
}

void LinuxMprisMediaSession::setShuffle(bool shuffle)
{
    emit shuffleRequested(shuffle);
}

} // namespace Spool

#include "LinuxMprisMediaSession.moc"
