#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QMap>
#include <QPointer>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUrl>
#include <QWebSocket>
#include <QWebSocketServer>

#include <utility>

// A protocol fixture, not a substitute provider. The shipped Jellyfin or Emby
// package performs all login, mapping, playback negotiation and download
// operations. The two servers share the MediaBrowser API; the Emby flavour
// serves it under /emby, takes X-Emby-Token, and binds its event socket by the
// api_key in the socket URL alone, as Emby 4.10 does.
namespace AppJourney {
class MediaBrowserFixture final {
public:
    enum class Flavour { Jellyfin, Emby };
    explicit MediaBrowserFixture(QByteArray media, Flavour flavour = Flavour::Jellyfin);
    QString origin() const;
    bool listening() const
    {
        return server.isListening();
    }
    int successfulLogins = 0;
    int rejectedLogins = 0;
    int authenticatedViews = 0;
    int authenticatedBrowse = 0;
    int playedFilterRequests = 0;
    int authenticatedRequests = 0;
    // Requests for nothing, without credentials: the player connecting to
    // the server while a play is being resolved. One play makes one at most.
    int connectionsAhead = 0;
    int offlineSocketRequests = 0;
    // Emby socket handshakes without an api_key: Emby cannot pair them with a session.
    int unboundSockets = 0;
    int offlineProgressRequests = 0;
    int offlinePreferenceRequests = 0;
    // Each authenticated request refused while new requests are unavailable:
    // method, path with redacted query, and when it arrived. Never headers or credentials.
    QStringList offlineRequests;
    static QString redactedOfflineTarget(const QUrl& url);
    int playbackNegotiations = 0;
    // What the next negotiated play is called.
    QString playSessionId { "journey-session" };
    // Serves this file for every title from the next play on.
    void setMedia(QByteArray bytes, const QJsonObject& codec);
    int mediaRequests = 0;
    qint64 mediaBytes = 0;
    QList<QJsonObject> reports;
    QStringList playedItems;
    QList<qint64> savedPositions; // of the movie, told without a play
    QStringList unexpected;
    int detailRequests = 0;
    int detailResponses = 0;
    int episodeRequests = 0;
    int episodeDetailRequests = 0;
    int episodeDetailResponses = 0;
    // Outcomes of the held requests when the fixture receives the stop report.
    int releasedEpisodeDetails = 0;
    int abandonedEpisodeDetails = 0;
    qint64 releasedDetailsHeldMs = -1;
    void holdEpisodeDetails()
    {
        episodeDetailsHeld = true;
    }
    bool sendRemotePlay(qint64 positionTicks);
    void setLibraryBrowseHeld(bool held);
    // While unavailable, every library listing fails as an overloaded server's does.
    void setLibraryListingAvailable(bool available)
    {
        libraryListingAvailable = available;
    }
    bool sendLibraryChanged();
    // Existing idle event transport survives; every new authenticated request is rejected.
    void setNewRequestsAvailable(bool available)
    {
        newRequestsAvailable = available;
        if (available)
            offlineClock.invalidate();
        else
            offlineClock.start();
    }
    qint64 mediaSize() const
    {
        return media.size();
    }

private:
    QJsonObject source() const;
    QJsonObject movie() const;
    QJsonObject episode() const;
    QJsonObject multiEpisode() const;
    QJsonObject multiEpisodeNext() const;
    void releaseEpisodeDetails();
    bool sendEvent(const QJsonObject& message);
    void accept();
    bool upgradeWebSocket(QTcpSocket *socket);
    void handle(QTcpSocket *socket, const QByteArray& header, const QByteArray& body);
    void refuseOffline(QTcpSocket *socket, const QByteArray& method, const QUrl& url);
    bool emby() const
    {
        return flavour == Flavour::Emby;
    }
    Flavour flavour;
    QTcpServer server;
    QWebSocketServer webSockets;
    QByteArray media;
    QJsonObject video { { "Index", 0 }, { "Type", "Video" }, { "Codec", "ffv1" }, { "Width", 640 }, { "Height", 360 },
        { "RealFrameRate", 10 }, { "BitRate", 128000 } };
    QByteArray artwork;
    QMap<QString, QJsonObject> documents;
    bool newRequestsAvailable = true;
    QElapsedTimer offlineClock;
    bool episodeDetailsHeld = false;
    bool libraryBrowseHeld = false;
    bool libraryListingAvailable = true;
    QList<std::pair<QPointer<QTcpSocket>, QByteArray>> pendingBrowse;
    QList<std::pair<QPointer<QTcpSocket>, QByteArray>> pendingDetails;
    QElapsedTimer heldDetailsClock;
    QElapsedTimer episodeStopClock;
    qint64 previousEpisodeTicks = 0;
    qint64 stoppedEpisodeTicks = 0;
    QList<QPointer<QWebSocket>> eventSockets;
};
}
