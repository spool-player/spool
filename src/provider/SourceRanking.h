#pragma once

#include "../media/MediaTypes.h"

#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

namespace Spool {

// One copy of a title on one account, as the source menu offers it. The
// quality facts describe the file that account would play; zero or empty means unknown, never "none".
struct SourceCandidate {
    QString itemId; // Scoped.
    int order = 0; // Position in search ranking; the last tie-breaker.
    bool detailsKnown = false;
    int height = 0;
    QString hdr;
    QString videoCodec; // Normalised: "hevc", "h264", "av1", ...
    qint64 sizeBytes = 0;
    qint64 bitrate = 0; // bits/s
    qint64 runtimeTicks = 0; // Editions and PAL copies run longer or shorter.
    // Facts about the account and this device rather than the file.
    bool reachable = true;
    qint64 linkBitrate = 0; // The account's measured ceiling in bits/s; 0 unknown.
    bool decodable = true;
    bool buffering = false; // Stalled heavily earlier in this session.
    bool onDevice = false; // A download: never offline, never buffers.
    bool lookupOnly = false; // The source describes the title but has nothing to play.
};

struct RankedSource {
    SourceCandidate candidate;
    QString quality; // "4K · Dolby Vision · HEVC · 58 GB", empty when unknown.
    QString problem; // Why it ranks low, empty when it should play.
};

namespace SourceRanking {
    // Fills the file facts of `candidate` from an item's details.
    void applyDetails(SourceCandidate& candidate, const MovieItem& details, int index = 0);
    struct Limits {
        QStringList codecs;
        bool restrictCodecs = false;
        qint64 bitrate = 0;
        int maxHeight = 0;
        // What decides the language that is heard, besides the file itself.
        SubtitlePreferences tracks;
        std::optional<SeriesTrackPreference> audio;
    };
    // The files to try, best first, as indices into the original list. Without
    // a pick the first file leads unless it is known to need converting and
    // another plays as it is, in the same language. Only the same cut and
    // edition follows.
    QList<int> versions(const MovieItem& item, const Limits& limits, int picked = -1);
    int matchingEdition(const MovieItem& item, const QString& saved);
    QString edition(const MovieItem& item, int index);
    QString normalizedCodec(const QString& codec);
    // `codecs` is the device's decoder list; it only applies when `restrict`.
    bool decodable(const QString& codec, const QStringList& codecs, bool restrict);
    QString qualityLabel(const SourceCandidate& candidate);
    QString problem(const SourceCandidate& candidate);
    // Sources that should play come first, best quality first; the rest
    // follow, each with a short reason.
    std::vector<RankedSource> rank(std::vector<SourceCandidate> candidates);
    // Within about 2%, or unknown on either side: the same cut of the film.
    bool sameRuntime(qint64 a, qint64 b);
    // Where `positionTicks` into one copy falls in another: scaled when the
    // runtimes differ, and never so near the end that it plays out at once.
    qint64 mapPosition(qint64 positionTicks, qint64 fromRuntimeTicks, qint64 toRuntimeTicks);
    // The copy to offer instead of `currentId` after heavy buffering: the
    // best one that should play, and only if it is the same cut.
    std::optional<size_t> betterCopy(const std::vector<RankedSource>& ranked, const QString& currentId);
} // namespace SourceRanking

} // namespace Spool
