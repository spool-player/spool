#pragma once

#include "../player/AudioFilters.h"

class QUrl;

namespace Spool::AudioFilterSharing {

QByteArray encode(const AudioFilters::Filter& filter);
std::optional<AudioFilters::Filter> decode(const QByteArray& json, QString& error);
QString shareCode(const AudioFilters::Filter& filter);
std::optional<AudioFilters::Filter> fromShareCode(QString text, QString& error);
std::optional<AudioFilters::Filter> readFile(const QUrl& url, QString& error, QStringList *notes = nullptr);
std::optional<AudioFilters::Filter> importEasyEffects(
    const QJsonObject& output, const QString& name, QStringList& notes, QString& error);
QString writeFile(const QUrl& url, const AudioFilters::Filter& filter);

} // namespace Spool::AudioFilterSharing
