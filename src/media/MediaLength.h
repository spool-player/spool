#pragma once

#include <QtGlobal>

#include <algorithm>

class QIODevice;

namespace Spool {

// How long a finished file is, read from its own times. A conversion that broke
// off leaves a file that opens and plays; only its last time tells.
struct MediaLength {
    // Where its last block or fragment begins, or -1 if the file does not say:
    // a few seconds before its end.
    qint64 reachedMs = -1;
    // The length its header promises, or -1.
    qint64 promisedMs = -1;
    // A part of it is missing for sure: something in it reaches past its end, or
    // it holds no media at all. A read error never says so.
    bool broken = false;
};

// Knows Matroska and MP4, the containers of converted downloads. Reads little,
// but from a drive: not for the GUI thread.
MediaLength mediaLength(QIODevice& device);

// Whether a file that ends there clearly lacks the end of something this long.
// The last block or fragment can begin up to 15 seconds before the end.
constexpr bool clearlyShorter(qint64 reachedMs, qint64 wantedMs)
{
    const qint64 missing = wantedMs - reachedMs;
    const qint64 allowed = std::max(std::min<qint64>(2 * 60'000, 15'000 + wantedMs / 10), wantedMs * 3 / 100);
    return reachedMs >= 0 && missing > allowed;
}

} // namespace Spool
