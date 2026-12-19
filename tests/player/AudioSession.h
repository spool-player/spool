#pragma once

#include "TestRequire.h"
#include "media/MediaTypes.h"

#include <QDataStream>
#include <QFile>
#include <QUrl>

namespace SpoolTests {

inline Spool::PlaybackSession audioSession(
    const QString& directory, const QString& id, int seconds, quint16 channels = 1)
{
    const QString path = directory + QLatin1Char('/') + id + QStringLiteral(".wav");
    QFile file(path);
    require(file.open(QIODevice::WriteOnly), "audio fixture opens");
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    constexpr quint32 sampleRate = 8000;
    const quint16 frameBytes = channels * 2;
    const quint32 bytes = sampleRate * seconds * frameBytes;
    stream.writeRawData("RIFF", 4);
    stream << quint32(36 + bytes);
    stream.writeRawData("WAVEfmt ", 8);
    stream << quint32(16) << quint16(1) << channels << sampleRate << quint32(sampleRate * frameBytes) << frameBytes
           << quint16(16);
    stream.writeRawData("data", 4);
    stream << bytes;
    const QByteArray silence(bytes, '\0');
    require(stream.writeRawData(silence.constData(), silence.size()) == silence.size(), "audio fixture writes");
    file.close();
    Spool::PlaybackSession session;
    session.itemId = id;
    session.title = id;
    session.itemType = QStringLiteral("Audio");
    session.url = QUrl::fromLocalFile(path).toString();
    session.runtimeTicks = qint64(seconds) * 10'000'000;
    session.playMethod = QStringLiteral("DirectPlay");
    return session;
}

} // namespace SpoolTests
