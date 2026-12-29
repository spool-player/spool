#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QCryptographicHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <QUuid>

namespace Spool::CredentialStore::Chunks {

// 0xFF cannot appear in valid UTF-8, so legacy and single-chunk entries
// stored as raw UTF-8 can never collide with a chunked header.
constexpr char kChunkHeaderPrefixBytes[] = "\xFF"
                                           "spool-chunks:";
constexpr QByteArrayView kChunkHeaderPrefix(kChunkHeaderPrefixBytes, sizeof(kChunkHeaderPrefixBytes) - 1);
constexpr qsizetype kSha256HexBytes = 64;
constexpr int kMaxChunkCount = 65536;

inline QList<QByteArray> splitPayload(const QByteArray& payload, const QByteArray& generation, qsizetype maxBytes)
{
    if (payload.size() <= maxBytes)
        return { payload };

    const QByteArray digest = QCryptographicHash::hash(payload, QCryptographicHash::Sha256).toHex();
    int chunkCount = 2;
    QByteArray header;
    qsizetype firstCapacity = 0;
    for (;;) {
        header = QByteArray(kChunkHeaderPrefix.data(), kChunkHeaderPrefix.size());
        header.append("2:");
        header.append(generation);
        header.append(':');
        header.append(QByteArray::number(chunkCount));
        header.append(':');
        header.append(digest);
        header.append('\n');
        firstCapacity = maxBytes - header.size();
        if (firstCapacity <= 0)
            return {};
        const qsizetype remaining = payload.size() - firstCapacity;
        const qsizetype extra = (remaining + maxBytes - 1) / maxBytes;
        if (extra >= kMaxChunkCount)
            return {};
        const int needed = 1 + static_cast<int>(extra);
        if (needed == chunkCount)
            break;
        chunkCount = needed;
    }

    QList<QByteArray> chunks;
    chunks.reserve(chunkCount);
    QByteArray first = header;
    first.append(payload.constData(), firstCapacity);
    chunks.append(std::move(first));
    for (qsizetype offset = firstCapacity; offset < payload.size(); offset += maxBytes)
        chunks.append(payload.mid(offset, maxBytes));
    return chunks;
}

inline QString load(auto& store, const QString& name, bool retry = true)
{
    QByteArray first;
    if (!store.read(name, first))
        return {};
    if (!first.startsWith(kChunkHeaderPrefix))
        return QString::fromUtf8(first);

    const qsizetype newline = first.indexOf('\n');
    if (newline < 0)
        return {};
    const auto fields = first.mid(kChunkHeaderPrefix.size(), newline - kChunkHeaderPrefix.size()).split(':');
    QString prefix = name + QStringLiteral("/chunk/");
    if (fields.size() == 4 && fields.front() == "2") {
        const auto generation = QUuid::fromString(QString::fromLatin1(fields.at(1)));
        if (generation.isNull())
            return {};
        prefix += generation.toString(QUuid::WithoutBraces) + QLatin1Char('/');
    } else if (fields.size() != 3 || fields.front() != "1") {
        // Spool 0.12.0 stored continuations directly under chunk/.
        return {};
    }
    bool ok = false;
    const int chunkCount = fields.at(fields.size() - 2).toInt(&ok);
    const QByteArray expectedDigest = fields.last();
    if (!ok || chunkCount < 2 || chunkCount > kMaxChunkCount || expectedDigest.size() != kSha256HexBytes)
        return {};

    QByteArray assembled = first.mid(newline + 1);
    assembled.reserve(static_cast<qsizetype>(chunkCount) * store.maxBytes);
    for (int index = 1; index < chunkCount; ++index) {
        QByteArray chunk;
        // Another window may have published a new head and collected this
        // generation since we read its head. Try the current generation once.
        if (!store.read(prefix + QString::number(index), chunk))
            return retry ? load(store, name, false) : QString();
        assembled.append(chunk);
    }
    if (QCryptographicHash::hash(assembled, QCryptographicHash::Sha256).toHex() != expectedDigest)
        return {};
    return QString::fromUtf8(assembled);
}

inline bool clean(auto& store, const QString& prefix, const QString& keep = {})
{
    QStringList names;
    if (!store.list(prefix, names))
        return false;
    bool ok = true;
    for (const auto& entry : names) {
        if (entry.startsWith(prefix, Qt::CaseInsensitive)
            && (keep.isEmpty() || !entry.startsWith(keep, Qt::CaseInsensitive)))
            ok = store.erase(entry) && ok;
    }
    return ok;
}

inline bool save(auto& store, const QString& name, const QString& accessToken)
{
    const QByteArray generation = QUuid::createUuid().toByteArray(QUuid::WithoutBraces);
    const auto chunks = splitPayload(accessToken.toUtf8(), generation, store.maxBytes);
    if (chunks.isEmpty())
        return false;
    const QString prefix = name + QStringLiteral("/chunk/");
    // Only the head publishes a generation. While the caller holds the
    // credentials lock, no other writer can collect its pending entries.
    const QString pending = prefix + QString::fromLatin1(generation) + QLatin1Char('/');
    for (int index = 1; index < chunks.size(); ++index) {
        if (!store.write(pending + QString::number(index), chunks[index])) {
            clean(store, pending);
            return false;
        }
    }
    if (!store.write(name, chunks.front())) {
        if (chunks.size() > 1)
            clean(store, pending);
        return false;
    }
    // Failure here only leaves unused entries for the next save or removal.
    clean(store, prefix, chunks.size() > 1 ? pending : QString());
    return true;
}

inline bool remove(auto& store, const QString& name)
{
    return store.erase(name) && clean(store, name + QStringLiteral("/chunk/"));
}

} // namespace Spool::CredentialStore::Chunks
