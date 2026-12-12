#pragma once

#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QVariantList>

class QNetworkReply;

namespace Spool {

// The public audio chain catalog, spool-player/spool-audio-chains, served by
// GitHub Pages. Every entry is validated again here with Spool's own rules and
// checked against its published SHA-256; failures are dropped one by one.
class FilterCatalog : public QObject {
    Q_OBJECT

public:
    // cacheDirectory holds the last good index and its ETag.
    explicit FilterCatalog(QString cacheDirectory, QObject *parent = nullptr);
    static QUrl indexUrl();
    // The library id a catalog chain gets, so adding it twice replaces it.
    static QString libraryId(const QString& slug);
    static QVariantList decode(const QByteArray& json, QString& error);

    // Uses the cached index when it is younger than six hours, otherwise
    // revalidates it; offline, the cached copy is returned with a note.
    void browse();

signals:
    void finished(const QVariantList& chains, const QString& error);

private:
    void finishFromCache(const QString& note);

    QString m_cacheDirectory;
    QNetworkAccessManager m_network;
    QPointer<QNetworkReply> m_reply;
};

} // namespace Spool
