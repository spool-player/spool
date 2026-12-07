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

// A protocol fixture, not a substitute provider. The shipped Jellyfin package
// performs all login, mapping, playback negotiation and download operations.
namespace AppJourney {
class JellyfinFixture final {
public:
    explicit JellyfinFixture(QByteArray media);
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
    int offlineSocketRequests = 0;
    int offlineProgressRequests = 0;
    int offlinePreferenceRequests = 0;
    // Each authenticated request refused while new requests are unavailable:
    // method, path with redacted query, and when it arrived. Never headers or credentials.
    QStringList offlineRequests;
    static QString redactedOfflineTarget(const QUrl& url);
    int playbackNegotiations = 0;
    int mediaRequests = 0;
    qint64 mediaBytes = 0;
    QList<QJsonObject> reports;
    QStringList playedItems;
    QStringList unexpected;
    int detailRequests = 0;
    int detailResponses = 0;
    int episodeRequests = 0;
    int episodeDetailRequests = 0;
    int episodeDetailResponses = 0;
    // Held episode details the app closed before release, and how long the
    // oldest request had been held when they were last released.
    int abandonedEpisodeDetails = 0;
    qint64 releasedDetailsHeldMs = -1;
    qint64 episodeDetailsHeldMs() const
    {
        return heldDetailsClock.isValid() ? heldDetailsClock.elapsed() : -1;
    }
    // Held episode details are released by the test or, earlier, by the
    // app's stop report for the episode.
    void setEpisodeDetailsHeld(bool held);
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
    bool sendEvent(const QJsonObject& message);
    void accept();
    bool upgradeWebSocket(QTcpSocket *socket);
    void handle(QTcpSocket *socket, const QByteArray& header, const QByteArray& body);
    void refuseOffline(QTcpSocket *socket, const QByteArray& method, const QUrl& url);
    QTcpServer server;
    QWebSocketServer webSockets;
    QByteArray media;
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
    QList<QPointer<QWebSocket>> eventSockets;
};
}
