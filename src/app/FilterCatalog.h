#pragma once

#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QUrl>
#include <QVariantList>

class QNetworkReply;

namespace Spool {

// The public audio chain catalog, spool-player/spool-audio-chains, served by
// GitHub Pages. Every entry is validated again here with Spool's own rules and
// checked against its published SHA-256; failures are dropped one by one.
class FilterCatalog : public QObject {
    Q_OBJECT

public:
    // cacheDirectory holds the last good index, its ETag and when it was
    // fetched; index is where it is published, normally indexUrl().
    FilterCatalog(QString cacheDirectory, QUrl index, QObject *parent = nullptr);
    static QUrl indexUrl();
    // The library id a catalog chain gets, so adding it twice replaces it.
    static QString libraryId(const QString& slug);
    static QVariantList decode(const QByteArray& json, QString& error);

    // Uses the cached index when it was fetched less than six hours ago by
    // this clock, otherwise revalidates it. Offline, or when the server's
    // copy has nothing usable, the cached copy is returned with a note.
    void browse();

signals:
    void finished(const QVariantList& chains, const QString& error);

private:
    void finishFromCache(const QString& note);
    void finishFromCache(const QString& note, qint64 fetchedAt);

    QString m_cacheDirectory;
    QUrl m_index;
    QNetworkAccessManager m_network;
    QPointer<QNetworkReply> m_reply;
};

} // namespace Spool
