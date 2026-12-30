#include "FilterCatalog.h"

#include "../common/HttpRequest.h"
#include "AudioChainFile.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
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

    // index.meta records the ETag and when the index was fetched. The file
    // time is not used: copies and restores change it.
    struct Meta {
        QByteArray etag;
        qint64 fetchedAt = 0;
    };

    Meta readMeta(const QDir& cache)
    {
        const auto object = QJsonDocument::fromJson(readBounded(cache.filePath(QStringLiteral("index.meta")))).object();
        return { object.value(QStringLiteral("etag")).toString().toLatin1(),
            static_cast<qint64>(object.value(QStringLiteral("fetchedAt")).toDouble()) };
    }

    bool writeMeta(const QDir& cache, const Meta& meta)
    {
        return writeAtomically(cache.filePath(QStringLiteral("index.meta")),
            QJsonDocument(QJsonObject { { QStringLiteral("etag"), QString::fromLatin1(meta.etag) },
                              { QStringLiteral("fetchedAt"), static_cast<double>(meta.fetchedAt) } })
                .toJson(QJsonDocument::Compact));
    }
}

FilterCatalog::FilterCatalog(QString cacheDirectory, QUrl index, QObject *parent)
    : QObject(parent)
    , m_cacheDirectory(std::move(cacheDirectory))
    , m_index(std::move(index))
{
    Http::ConnectionCaches::instance().watch(&m_network);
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
    // A slug names one chain: an index that repeats one is ambiguous about
    // which chain a preview and an add refer to, so every copy is dropped.
    QHash<QString, int> slugs;
    for (const auto& row : entries.toArray())
        ++slugs[row.toObject().value(QStringLiteral("slug")).toString()];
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
        if (!file || slugs.value(file->slug) > 1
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
        error = tr("Skipped %n catalog chains this version of Spool cannot use.", nullptr, static_cast<int>(skipped));
    return chains;
}

void FilterCatalog::finishFromCache(const QString& note)
{
    QString error;
    const auto chains = decode(readBounded(QDir(m_cacheDirectory).filePath(QStringLiteral("index.json"))), error);
    emit finished(chains, note.isEmpty() ? error : note);
}

void FilterCatalog::finishFromCache(const QString& note, qint64 fetchedAt)
{
    finishFromCache(fetchedAt > 0
            ? note.arg(QLocale().toString(QDateTime::fromMSecsSinceEpoch(fetchedAt), QLocale::ShortFormat))
            : note.arg(tr("an earlier visit")));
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
    const auto meta = readMeta(cache);
    // A clock that went backwards makes the copy look as if it came from the
    // future: revalidate rather than trust it forever.
    const qint64 age = QDateTime::currentMSecsSinceEpoch() - meta.fetchedAt;
    if (cached.exists() && meta.fetchedAt > 0 && age >= 0 && age < FreshSeconds * 1000) {
        finishFromCache({});
        return;
    }

    QNetworkRequest request(m_index);
    Http::configure(request, 10000);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Accept", "application/json");
    if (cached.exists() && !meta.etag.isEmpty())
        request.setRawHeader("If-None-Match", meta.etag);
    auto *reply = m_network.get(request);
    m_reply = reply;
    reply->setReadBufferSize(MaximumCatalogBytes + 1);
    Http::abortAfter(reply, 15000);
    connect(reply, &QNetworkReply::readyRead, this, [reply] {
        if (reply->bytesAvailable() > MaximumCatalogBytes)
            reply->abort();
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, cache, cached, meta] {
        reply->deleteLater();
        if (m_reply != reply)
            return;
        m_reply.clear();
        const int status = Http::status(reply);
        if (reply->error() == QNetworkReply::NoError && status == 304 && cached.exists()) {
            writeMeta(cache, { meta.etag, QDateTime::currentMSecsSinceEpoch() });
            finishFromCache({});
            return;
        }
        if (reply->error() != QNetworkReply::NoError || status != 200) {
            if (cached.exists())
                finishFromCache(tr("Could not refresh the catalog. Showing the copy from %1."), meta.fetchedAt);
            else
                emit finished({}, tr("Could not load the audio filter catalog."));
            return;
        }
        const auto body = reply->read(MaximumCatalogBytes + 1);
        QString error;
        const auto chains = decode(body, error);
        // An index with nothing this build can use does not replace a copy
        // that had something; an index that is simply empty does.
        const bool unusable = chains.isEmpty() && !error.isEmpty();
        if (unusable && cached.exists()) {
            finishFromCache(
                tr("The catalog update has no chains this version can use. Showing the copy from %1."), meta.fetchedAt);
            return;
        }
        if (!unusable && writeAtomically(cache.filePath(QStringLiteral("index.json")), body))
            writeMeta(cache, { reply->rawHeader("ETag"), QDateTime::currentMSecsSinceEpoch() });
        emit finished(chains, error);
    });
}

} // namespace Spool
