#include "FilterCatalog.h"

#include "../common/HttpRequest.h"
#include "../player/AudioFilters.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkReply>

#include <utility>

namespace Spool {
namespace {
    constexpr qsizetype MaximumCatalogBytes = 256 * 1024;
    constexpr qsizetype MaximumCatalogFilters = 200;
}

QVariantList StaticFilterCatalog::decode(const QByteArray& json, QString& error)
{
    if (json.size() > MaximumCatalogBytes) {
        error = tr("The audio filter catalog exceeds its size limit.");
        return {};
    }
    const auto root = QJsonDocument::fromJson(json).object();
    const auto entries = root.value(QStringLiteral("filters"));
    if (root.value(QStringLiteral("format")) != QJsonValue(1) || !entries.isArray()
        || entries.toArray().size() > MaximumCatalogFilters) {
        error = tr("Invalid or unsupported audio filter catalog.");
        return {};
    }
    QVariantList filters;
    qsizetype skipped = 0;
    for (const auto& row : entries.toArray()) {
        QString invalid;
        if (const auto filter = AudioFilters::Filter::fromDefinition(row.toObject(), invalid))
            filters.append(filter->definition().toVariantMap());
        else
            ++skipped;
    }
    error
        = skipped ? tr("Skipped %n invalid filter(s) in the catalog.", nullptr, static_cast<int>(skipped)) : QString();
    return filters;
}

void StaticFilterCatalog::browse(const QUrl& url)
{
    if (m_reply) {
        auto reply = std::exchange(m_reply, {});
        reply->abort();
    }
    if (!Http::validUrl(url) || url.scheme() != QLatin1String("https") || !url.userInfo().isEmpty() || url.hasFragment()
        || url.toEncoded().size() > 2048) {
        emit finished({}, tr("Enter an HTTPS URL for a static audio filter catalog."));
        return;
    }

    QNetworkRequest request(url);
    Http::configure(request, 10000);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", "application/json");
    auto *reply = m_network.get(request);
    m_reply = reply;
    reply->setReadBufferSize(MaximumCatalogBytes + 1);
    Http::abortAfter(reply, 15000);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > MaximumCatalogBytes)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        reply->deleteLater();
        if (m_reply != reply)
            return;
        m_reply.clear();
        if (reply->error() != QNetworkReply::NoError || Http::status(reply) != 200) {
            emit finished({}, tr("Could not load the audio filter catalog."));
            return;
        }
        QString error;
        const auto filters = decode(reply->read(MaximumCatalogBytes + 1), error);
        emit finished(filters, error);
    });
}

} // namespace Spool
