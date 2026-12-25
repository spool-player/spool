#pragma once

#include <QString>

#include <optional>

namespace Spool {

class UpNextPolicy {
public:
    enum class Choice { WatchCredits, Dismiss };

    struct Playback {
        QString nextEpisodeId;
        bool enabled = false;
        bool playing = false;
        bool seeking = false;
        double positionSeconds = 0;
        double durationSeconds = 0;
        double speed = 1;
        std::optional<double> creditsStartSeconds;
    };

    struct Countdown {
        int remainingSeconds = 0;
        double progress = 0;
        bool hasCredits = false;
        bool advance = false;
    };

    Countdown update(const Playback& playback);
    void choose(Choice choice);
    bool allowsEpisodeAdvanceAtEnd() const;

private:
    QString m_nextEpisodeId;
    std::optional<Choice> m_choice;
    std::optional<double> m_countdownStart;
    std::optional<double> m_creditsDeadline;
    bool m_advanced = false;
};

} // namespace Spool
