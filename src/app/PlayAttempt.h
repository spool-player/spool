#pragma once

#include "../media/SeriesTrackPreferences.h"
#include "RemoteTargetsController.h"

#include <QString>
#include <QVariantMap>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace Spool {

// One start of playback, from the press (or whatever else asked) until its
// first picture, a failure or a cancel. AppController holds at most one: the
// next start, Stop, Back or leaving the page ends or replaces it, and every
// answer that comes later for an ended one is dropped.
struct PlayAttempt {
    // Who asked decides who answers when it fails; see
    // AppController::startFailed.
    enum class Asker {
        Viewer, // a press of Play, on a page they are looking at
        Queue, // the queue moved on, or a stream that broke is started again
        Channel, // a step to another channel; the next press steps on
        Device, // another device's command, or a launch
        Group, // the group moved to another title
    };
    enum class Stage {
        LookingUp, // the title, its album or its episodes
        Grouping, // the group has been given the title and starts it for all
        Starting, // the server is asked for the stream
        Opening, // the player has it, and shows its own progress
        Playing, // first picture arrived; kept so a broken stream explains itself
        SigningIn, // refused; goes on once its account is signed in again
    };
    // nullopt never leaves this device. A viewer's start keeps even the local
    // selection, so choosing another device meanwhile ends it.
    using Destination = std::optional<RemoteTargetsController::Selection>;
    struct Position {
        qint64 ticks = 0;
        qint64 runtimeTicks = 0;
    };
    struct SourceSwitch {
        QString itemId;
        qint64 positionTicks;
        bool paused;
    };
    // A copy that would not start, and exactly what was asked of it.
    struct Refusal {
        QString itemId; // as the title's page knows the copy
        QString sourceName;
        QVariantMap issue;
        bool retry = false; // asking again may be answered differently
        std::shared_ptr<const PlayAttempt> asked;
    };

    Asker asker = Asker::Viewer;
    QString itemId = {}; // what was asked for: a title, or the album, show or season
    bool container = false;
    bool fromStart = false;
    bool explicitSource = false;
    QString downloadedFrom = {};
    bool local = false; // never sent to a selected device
    bool queueStep = false;
    QString queueEntry = {}; // the row of the queue it asks for, if it is one
    bool remoteList = false; // a new list, not a step sent by the same device
    bool muted = false;
    bool autoAdvance = false; // nobody opened this item; the queue went on to it
    bool afterEnd = false; // and by itself, as the one before it was over
    std::optional<Position> position = {}; // where it resumes, once known
    bool positionAsked = false; // there, whatever place the copy has of its own
    std::optional<SeriesTrackPreferences> tracks = {}; // picked on another copy
    SeriesTrackScope series = {}; // whose remembered tracks count otherwise
    std::vector<Refusal> refusals = {}; // the copies that refused so far
    std::function<void()> run = {}; // the first step; asks for exactly this again, if anything can

    // Set as it goes.
    Stage stage = Stage::LookingUp;
    bool grouped = false; // the group has it, or will; over with the group
    bool rejoining = false; // it had played, and is on its way back
    bool askedAgain = false; // for a stream that the server failed to open
    Destination destination = {};
    std::optional<SourceSwitch> switchingFrom = {};
    QString playedId = {}; // the item that plays for it, usually the same
    std::optional<qint64> startTicks = {}; // `position` within that item

    bool allowsDownload(bool together) const
    {
        return !together && !explicitSource && (!destination || destination->targetId.isEmpty())
            && (asker == Asker::Viewer || asker == Asker::Queue);
    }

    bool starting() const
    {
        return stage != Stage::SigningIn && stage != Stage::Playing;
    }
    // Asked for on this screen, and nothing seen of it yet.
    bool justPressed() const
    {
        return asker == Asker::Viewer && stage != Stage::Playing && !rejoining;
    }
    // What plays now is not yet the item asked for.
    bool lookingUp() const
    {
        return stage == Stage::LookingUp || stage == Stage::Grouping;
    }
    // The viewer presses the same button once more. Steps through a queue and
    // commands from other devices each count.
    bool isRepeatedBy(const PlayAttempt& press) const
    {
        return starting() && asker == Asker::Viewer && press.asker == Asker::Viewer && itemId == press.itemId
            && fromStart == press.fromStart;
    }
    // A viewer's Play that stays here is one from this device's own history,
    // whose position no server or group is told.
    bool fromHistory() const
    {
        return asker == Asker::Viewer && local;
    }
};

} // namespace Spool
