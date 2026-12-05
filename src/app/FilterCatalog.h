#pragma once

#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QVariantList>

class QNetworkReply;

namespace Spool {

class FilterCatalog : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;
    virtual void browse(const QUrl& url) = 0;

signals:
    void finished(const QVariantList& definitions, const QString& error);
};

class StaticFilterCatalog final : public FilterCatalog {
public:
    using FilterCatalog::FilterCatalog;
    void browse(const QUrl& url) override;
    static QVariantList decode(const QByteArray& json, QString& error);

private:
    QNetworkAccessManager m_network;
    QPointer<QNetworkReply> m_reply;
};

} // namespace Spool
