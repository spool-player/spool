#pragma once

#include <QtGlobal>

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
};

// Knows Matroska and MP4, the containers of converted downloads. Reads little,
// but from a drive: not for the GUI thread.
MediaLength mediaLength(QIODevice& file);

// Whether a file that ends there clearly lacks the end of something this long.
constexpr bool clearlyShorter(qint64 reachedMs, qint64 wantedMs)
{
    const qint64 missing = wantedMs - reachedMs;
    return reachedMs >= 0 && missing > 2 * 60 * 1000 && missing > wantedMs * 3 / 100;
}

} // namespace Spool
