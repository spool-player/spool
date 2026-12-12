#include "FilterCatalog.h"

#include "../common/HttpRequest.h"
#include "AudioChainFile.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkReply>
#include <QSaveFile>
#include <QUuid>

#include <utility>

namespace Spool {
namespace {
    constexpr qsizetype MaximumCatalogBytes = 1024 * 1024;
    constexpr qsizetype MaximumCatalogChains = 1000;
    constexpr qint64 FreshSeconds = 6 * 60 * 60;
    constexpr auto IndexUrl = "https://spool-player.github.io/spool-audio-chains/index.json";

    QByteArray readBounded(const QString& path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly) || file.size() > MaximumCatalogBytes)
            return {};
        return file.readAll();
    }

    bool writeAtomically(const QString& path, const QByteArray& data)
    {
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
    }
}

FilterCatalog::FilterCatalog(QString cacheDirectory, QObject *parent)
    : QObject(parent)
    , m_cacheDirectory(std::move(cacheDirectory))
{
}

QUrl FilterCatalog::indexUrl()
{
    return QUrl(QString::fromLatin1(IndexUrl));
}

QString FilterCatalog::libraryId(const QString& slug)
{
    static const QUuid ns(QStringLiteral("5b3a7a4e-0c39-4d0b-8c6f-3f9a1a2f6d10"));
    return QUuid::createUuidV5(ns, slug).toString(QUuid::WithoutBraces);
}

QVariantList FilterCatalog::decode(const QByteArray& json, QString& error)
{
    error.clear();
    if (json.size() > MaximumCatalogBytes) {
        error = tr("The audio filter catalog exceeds its size limit.");
        return {};
    }
    const auto root = QJsonDocument::fromJson(json).object();
    const auto entries = root.value(QStringLiteral("chains"));
    if (root.value(QStringLiteral("format")) != QJsonValue(1) || !entries.isArray()
        || entries.toArray().size() > MaximumCatalogChains) {
        error = tr("Invalid or unsupported audio filter catalog.");
        return {};
    }
    QVariantList chains;
    qsizetype skipped = 0;
    for (const auto& row : entries.toArray()) {
        auto object = row.toObject();
        const auto published = object.take(QStringLiteral("sha256")).toString();
        object.remove(QStringLiteral("requires"));
        object.remove(QStringLiteral("steps"));
        QString invalid;
        // A chain this build cannot validate, such as one using a filter it
        // does not allow, is skipped rather than shown.
        const auto file = AudioChainFile::parse(QJsonDocument(object).toJson(QJsonDocument::Compact), invalid);
        const auto canonical = file ? AudioChainFile::canonical(*file) : QByteArray();
        if (!file
            || QString::fromLatin1(QCryptographicHash::hash(canonical, QCryptographicHash::Sha256).toHex())
                != published) {
            ++skipped;
            continue;
        }
        auto entry = file->filter.definition().toVariantMap();
        entry.insert(QStringLiteral("slug"), file->slug);
        entry.insert(QStringLiteral("use"), file->use);
        entry.insert(QStringLiteral("sha256"), published);
        entry.insert(QStringLiteral("libraryId"), libraryId(file->slug));
        entry.insert(QStringLiteral("requires"), AudioChainFile::requiredFilters(file->filter));
        chains.append(entry);
    }
    if (skipped)
        error = tr("Skipped %n catalog chain(s) this version of Spool cannot use.", nullptr, static_cast<int>(skipped));
    return chains;
}

void FilterCatalog::finishFromCache(const QString& note)
{
    QString error;
    const auto chains = decode(readBounded(QDir(m_cacheDirectory).filePath(QStringLiteral("index.json"))), error);
    emit finished(chains, note.isEmpty() ? error : note);
}

void FilterCatalog::browse()
{
    if (m_reply) {
        auto reply = std::exchange(m_reply, {});
        reply->abort();
    }
    QDir().mkpath(m_cacheDirectory);
    const QDir cache(m_cacheDirectory);
    const QFileInfo cached(cache.filePath(QStringLiteral("index.json")));
    if (cached.exists() && cached.lastModified().secsTo(QDateTime::currentDateTime()) < FreshSeconds) {
        finishFromCache({});
        return;
    }

    QNetworkRequest request(indexUrl());
    Http::configure(request, 10000);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", "application/json");
    const auto etag = readBounded(cache.filePath(QStringLiteral("index.etag"))).trimmed();
    if (cached.exists() && !etag.isEmpty())
        request.setRawHeader("If-None-Match", etag);
    auto *reply = m_network.get(request);
    m_reply = reply;
    reply->setReadBufferSize(MaximumCatalogBytes + 1);
    Http::abortAfter(reply, 15000);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > MaximumCatalogBytes)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, cache, cached] {
        reply->deleteLater();
        if (m_reply != reply)
            return;
        m_reply.clear();
        const int status = Http::status(reply);
        if (reply->error() == QNetworkReply::NoError && status == 304 && cached.exists()) {
            QFile(cached.filePath()).setFileTime(QDateTime::currentDateTime(), QFileDevice::FileModificationTime);
            finishFromCache({});
            return;
        }
        if (reply->error() != QNetworkReply::NoError || status != 200) {
            if (cached.exists())
                finishFromCache(tr("Could not refresh the catalog. Showing the copy from %1.")
                        .arg(QLocale().toString(cached.lastModified(), QLocale::ShortFormat)));
            else
                emit finished({}, tr("Could not load the audio filter catalog."));
            return;
        }
        const auto body = reply->read(MaximumCatalogBytes + 1);
        QString error;
        const auto chains = decode(body, error);
        if (!chains.isEmpty() && writeAtomically(cache.filePath(QStringLiteral("index.json")), body))
            writeAtomically(cache.filePath(QStringLiteral("index.etag")), reply->rawHeader("ETag"));
        emit finished(chains, error);
    });
}

} // namespace Spool
