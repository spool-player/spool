#pragma once

#include "../media/MediaTypes.h"

#include <utility>

namespace Spool {

class MediaSegmentTracker final {
public:
    enum class Mode { Prompt, AutoSkip };

    struct Action {
        Mode mode;
        QString type;
        double endSeconds;

        friend bool operator==(const Action&, const Action&) = default;
    };

    void setSegments(std::vector<MediaSegment> segments);
    void reset();
    void setAutoSkip(bool intro, bool credits);
    void noteSeek(double fromSeconds, double toSeconds);
    std::optional<Action> action(double position, double duration, bool allowAutoSkip) const;
    std::optional<double> creditsStartSeconds() const;
    void dismiss(double position, double duration);

private:
    const MediaSegment *activeSegment(double position, double duration) const;

    std::vector<MediaSegment> m_segments;
    std::vector<MediaSegment> m_dismissed;
    std::vector<std::pair<double, double>> m_rewinds;
    bool m_autoSkipIntro = false;
    bool m_autoSkipCredits = false;
};

} // namespace Spool
