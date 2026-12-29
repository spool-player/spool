#pragma once

#include <QString>

#include <optional>

namespace Spool {

struct SeriesTrackScope {
    QString accountId; // Full account ID, supplied by SourceHub.
    QString seriesId; // Opaque scoped series ID, never parsed by the store.

    bool isValid() const
    {
        return !accountId.isEmpty() && !seriesId.isEmpty();
    }
    friend bool operator==(const SeriesTrackScope&, const SeriesTrackScope&) = default;
};

enum class TrackKind { Audio, Subtitle };

struct SeriesTrackPreference {
    // Normalized language, or a title when no language is tagged. Track IDs
    // and stream indexes belong to individual files, not to a series.
    QString key;
    int occurrence = 0; // One-based within the key and forced flag; zero is Subtitle Off.
    bool forced = false;
    QString title;
    enum Role { Commentary = 1, Description = 2, HearingImpaired = 4 };
    int roles = 0;
    friend bool operator==(const SeriesTrackPreference&, const SeriesTrackPreference&) = default;
};

struct SeriesTrackPreferences {
    std::optional<SeriesTrackPreference> audio;
    std::optional<SeriesTrackPreference> subtitle;
};

} // namespace Spool
