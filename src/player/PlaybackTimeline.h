#pragma once

#include "../media/MediaTypes.h"

#include <QString>

namespace Spool {

class PlaybackTimeline final {
public:
    void setSession(const PlaybackSession& session);
    void clear();
    double sourceSeconds(double streamSeconds) const;
    double streamSeconds(double sourceSeconds) const;
    double sourceDuration(double streamDuration) const;
    bool containsPosition(double sourceSeconds) const;

private:
    double m_originSeconds = 0.0;
    double m_sourceDuration = 0.0;
};

} // namespace Spool
