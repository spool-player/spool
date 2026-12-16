#pragma once

#include "../media/MediaTypes.h"

#include <QString>
#include <QStringList>

#include <vector>

namespace Spool {

// One copy of a title on one account, as the source menu offers it. The
// quality facts describe the file that account would play (its first
// variant); zero or empty means unknown, never "none".
struct SourceCandidate {
    QString itemId; // Scoped.
    int order = 0; // Position in search ranking; the last tie-breaker.
    bool detailsKnown = false;
    int height = 0;
    QString hdr;
    QString videoCodec; // Normalised: "hevc", "h264", "av1", ...
    qint64 sizeBytes = 0;
    qint64 bitrate = 0; // bits/s
    // Facts about the account and this device rather than the file.
    bool reachable = true;
    qint64 linkBitrate = 0; // The account's measured ceiling in bits/s; 0 unknown.
    bool decodable = true;
    bool buffering = false; // Stalled heavily earlier in this session.
};

struct RankedSource {
    SourceCandidate candidate;
    QString quality; // "4K · Dolby Vision · HEVC · 58 GB", empty when unknown.
    QString problem; // Why it ranks low, empty when it should play.
};

namespace SourceRanking {
    // Fills the file facts of `candidate` from an item's details.
    void applyDetails(SourceCandidate& candidate, const MovieItem& details);
    QString normalizedCodec(const QString& codec);
    // `codecs` is the device's decoder list; it only applies when `restrict`.
    bool decodable(const QString& codec, const QStringList& codecs, bool restrict);
    QString qualityLabel(const SourceCandidate& candidate);
    QString problem(const SourceCandidate& candidate);
    // Sources that should play come first, best quality first; the rest
    // follow, each with a short reason.
    std::vector<RankedSource> rank(std::vector<SourceCandidate> candidates);
} // namespace SourceRanking

} // namespace Spool
