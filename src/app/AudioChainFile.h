#pragma once

#include "../player/AudioFilters.h"

#include <QByteArray>
#include <QStringList>
#include <QUrl>

#include <optional>

// One shareable chain in the public catalog's file format. Spool's pre-submit
// checks and the catalog's CI (tools/chain-check) both use this code, so the
// catalog can never accept a file that Spool would reject.
namespace Spool::AudioChainFile {

inline constexpr int Format = 1;
inline constexpr auto Licence = "CC0-1.0";
inline constexpr qsizetype MaximumBytes = 16 * 1024;
inline constexpr auto SubmitPage = "https://spool-player.github.io/spool-audio-chains/submit/";

struct ChainFile {
    QString slug;
    QString use;
    AudioFilters::Filter filter;
};

const QStringList& uses();
bool validSlug(const QString& slug);
// Lowercase ASCII words joined by hyphens; empty when the name has none.
QString slugFor(const QString& name);
// Names that read the same to a person fold to the same text.
QString foldName(const QString& name);

std::optional<ChainFile> parse(const QByteArray& json, QString& error);
// The only accepted spelling of a file: sorted keys, indented, final newline.
QByteArray canonical(const ChainFile& file);
// Filter names a chain needs from libavfilter, sorted and unique.
QStringList requiredFilters(const AudioFilters::Filter& filter);
qsizetype stepCount(const AudioFilters::Filter& filter);
// The graph Spool would run for this chain alone on an output of this layout.
QString graph(const AudioFilters::Filter& filter, const QString& outputLayout = {});

// The submission page opens GitHub's new-file form from this fragment.
// The fragment carries the canonical file as base64url of a zlib stream and is
// never sent to a server.
QUrl submitUrl(const ChainFile& file);

} // namespace Spool::AudioChainFile
