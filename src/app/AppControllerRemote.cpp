// Remote commands and group playback glue for AppController, kept apart from
// the browsing and queue logic in AppController.cpp.
#include "AppController.h"

#include "../common/AsyncTask.h"
#include "../player/PlayQueueController.h"
#include "../player/PlayerController.h"
#include "../provider/SourceHub.h"
#include "GroupPlaybackController.h"

#include <QCoreApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QHash>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QWindow>

namespace Spool {

void AppController::attachRemoteTargets(RemoteTargetsController *targets)
{
    if (m_remoteTargets)
        disconnect(m_remoteTargets, nullptr, this, nullptr);
    m_remoteTargets = targets;
    m_waitingRemotePlay = {};
    if (!targets)
        return;
    connect(targets, &RemoteTargetsController::selectionChanged, this, &AppController::playbackSourcesChanged);
    connect(targets, &RemoteTargetsController::busyChanged, this, &AppController::sendWaitingRemotePlay,
        Qt::QueuedConnection);
    connect(targets, &RemoteTargetsController::stopRequested, this, [this] {
        if (playbackStarting() && m_attempt->destination && destinationIsCurrent(m_attempt->destination))
            cancelPendingPlaybackRequests();
        else {
            m_press.next();
            m_waitingRemotePlay = {};
        }
    });
}

AppController::PlayDestination AppController::userPlayDestination() const
{
    return m_remoteTargets ? PlayDestination(m_remoteTargets->selection()) : std::nullopt;
}

bool AppController::destinationIsCurrent(const PlayDestination& destination) const
{
    return !destination || (m_remoteTargets && m_remoteTargets->isCurrent(*destination));
}

// Returns true when the operation belongs to a remote (including failure), or
// its captured destination expired. Neither case may fall through to local play.
bool AppController::dispatchRemotePlay(const PlayDestination& destination, std::span<const MovieItem> items,
    int startIndex, bool fromStart, const QString& mode, std::optional<qint64> positionTicks)
{
    const bool startsPlayback = mode == QStringLiteral("now") || mode == QStringLiteral("shuffle");
    if (!destinationIsCurrent(destination)) {
        if (startsPlayback)
            endAttempt();
        return true;
    }
    if (!destination || destination->targetId.isEmpty())
        return false;
    // The remote controller owns command busy/error state, and the other
    // device answers for a play from here on.
    const PlayDestination target = destination;
    if (startsPlayback)
        endAttempt();
    if (startIndex < 0 || startIndex >= static_cast<int>(items.size()) || items[size_t(startIndex)].id.isEmpty()
        || !isPlayableItem(items[size_t(startIndex)])) {
        showErrorToast(tr("This item cannot be queued."));
        return true;
    }
    QStringList ids;
    ids.reserve(static_cast<qsizetype>(items.size()));
    int index = -1;
    for (size_t row = 0; row < items.size(); ++row) {
        const auto& item = items[row];
        if (item.id.isEmpty() || !isPlayableItem(item))
            continue;
        if (row == size_t(startIndex))
            index = ids.size();
        ids.append(item.id);
    }
    qint64 ticks = positionTicks.value_or(0);
    if (!positionTicks && !fromStart)
        ticks = placeOf(items[size_t(startIndex)]);
    const auto selection = *target;
    // What starts here meanwhile is newer than this.
    const auto press = m_press.current();
    const QString title = ids.size() == 1 ? items[size_t(startIndex)].title : QString();
    auto send = [this, selection, ids, index, ticks, mode, startsPlayback, press, title] {
        Async::runScoped(
            this, m_remoteTargets->play(selection, ids, index, QString::number(ticks), mode),
            [this, selection, startsPlayback, press, title, quiet = asking(selection.accountId)](bool accepted) {
                if (!m_remoteTargets || !m_remoteTargets->isCurrent(selection))
                    return;
                if (accepted && startsPlayback && m_press.isCurrent(press))
                    stopPlayback();
                if (!accepted || startsPlayback)
                    return;
                const QString device = m_remoteTargets->selectedTarget().value(QStringLiteral("name")).toString();
                showToast(title.isEmpty() ? tr("Sent to the queue on %1.").arg(device)
                                          : tr("“%1” sent to the queue on %2.").arg(title, device));
            },
            [this, selection](const std::exception_ptr& error) {
                if (!m_remoteTargets || !m_remoteTargets->isCurrent(selection))
                    return;
                showFailure(exceptionMessage(error));
            },
            "outbound remote playback");
    };
    // The device takes one command at a time: the last Play asked for goes
    // out after the one it is busy with.
    if (startsPlayback && m_remoteTargets->commandBusy())
        m_waitingRemotePlay = std::move(send);
    else
        send();
    return true;
}

void AppController::sendWaitingRemotePlay()
{
    if (!m_waitingRemotePlay || !m_remoteTargets || m_remoteTargets->commandBusy())
        return;
    std::exchange(m_waitingRemotePlay, {})();
}

void AppController::transferPlaybackToRemote()
{
    const auto destination = userPlayDestination();
    if (!destination || destination->targetId.isEmpty() || !m_player->sessionActive())
        return;
    std::vector<MovieItem> items;
    items.reserve(size_t(m_playQueue->count()));
    // The cursor identifies a repeated title. If it has moved on to a title
    // that never opened, only a unique match can take the playing position.
    const QString& id = m_player->playbackItemId();
    int playing = -1;
    int matches = 0;
    for (int row = 0; row < m_playQueue->count(); ++row) {
        const auto& item = items.emplace_back(m_playQueue->itemAt(row));
        if (item.id == id) {
            playing = row;
            ++matches;
        }
    }
    if (matches > 1)
        playing = m_playQueue->currentItem().id == id ? m_playQueue->currentIndex() : -1;
    dispatchRemotePlay(
        destination, items, playing, false, QStringLiteral("now"), playbackPositionTicks(m_player->positionSeconds()));
}

bool AppController::inGroup() const
{
    return m_group && m_group->enabled();
}

void AppController::groupOrLocalTogglePause()
{
    if (inGroup())
        m_group->requestTogglePause();
    else
        m_player->togglePause();
}

QString AppController::queueEntryId(int index) const
{
    return m_playQueue->itemAt(index).playlistItemId;
}

int AppController::enqueueItems(Addition addition)
{
    auto& [items, next, title, group] = addition;
    if (!group) {
        const int row = m_playQueue->pick(items, next);
        if (row < 0)
            return 0;
        // Asking for the dismissed next episode after all counts as a new wish.
        if (std::ranges::find(items, m_offeredEpisodeId, &MovieItem::id) != items.end())
            m_offeredEpisodeId.clear();
        if (title)
            confirmQueued(row, title->isEmpty() ? m_playQueue->itemAt(row).title : *title);
        return int(items.size());
    }
    QStringList ids;
    for (const MovieItem& item : items) {
        if (!item.id.isEmpty() && isPlayableItem(item))
            ids.append(item.id);
    }
    if (ids.isEmpty())
        return 0;
    m_group->requestQueueItems(ids, next, [this, title, first = items.front().title] {
        if (title)
            showToast(tr("“%1” added to the group’s queue.").arg(title->isEmpty() ? first : *title));
    });
    return int(items.size());
}

// Commands arrive already translated by the provider into one vocabulary
// (see sdk/provider.d.ts, RemoteCommand), so any server's "play this on that
// device" lands here the same way.
void AppController::handleRemoteCommand(const QString& accountId, const QVariantMap& command)
{
    const QString name = command.value(QStringLiteral("command")).toString();
    const auto seconds
        = [&command] { return command.value(QStringLiteral("positionTicks")).toLongLong() / 10'000'000.0; };
    qInfo() << "remote:" << name;
    if (name == QStringLiteral("play")) {
        playRemoteItems(accountId, command);
    } else if (name == QStringLiteral("pause") || name == QStringLiteral("unpause")) {
        const bool wantPaused = name == QStringLiteral("pause");
        inGroup() ? m_group->requestPause(wantPaused) : m_player->setPaused(wantPaused);
    } else if (name == QStringLiteral("playPause")) {
        groupOrLocalTogglePause();
    } else if (name == QStringLiteral("stop")) {
        m_player->stopWithReason(QStringLiteral("remote-stop"), true);
    } else if (name == QStringLiteral("seek")) {
        inGroup() ? m_group->requestSeek(seconds()) : m_player->seek(seconds());
    } else if (name == QStringLiteral("rewind")) {
        inGroup() ? m_group->requestRelativeSeek(-kSeekStepSeconds) : m_player->seekBack();
    } else if (name == QStringLiteral("fastForward")) {
        inGroup() ? m_group->requestRelativeSeek(kSeekStepSeconds) : m_player->seekForward();
    } else if (name == QStringLiteral("next")) {
        stepPlaybackQueue(1, true, PlayAttempt::Asker::Device);
    } else if (name == QStringLiteral("previous")) {
        stepPlaybackQueue(-1, true, PlayAttempt::Asker::Device);
    } else if (name == QStringLiteral("volume")) {
        m_player->setVolume(command.value(QStringLiteral("value"), m_player->volume()).toInt());
    } else if (name == QStringLiteral("volumeStep")) {
        m_player->adjustVolume(command.value(QStringLiteral("delta")).toInt());
    } else if (name == QStringLiteral("mute")) {
        m_player->setMuted(command.value(QStringLiteral("value"), true).toBool());
    } else if (name == QStringLiteral("toggleMute")) {
        m_player->toggleMuted();
    } else if (name == QStringLiteral("audioTrack")) {
        awaitOrSelectTrack(TrackKind::Audio, command.value(QStringLiteral("index"), -1).toInt());
    } else if (name == QStringLiteral("subtitleTrack")) {
        awaitOrSelectTrack(TrackKind::Subtitle, command.value(QStringLiteral("index"), -1).toInt());
    } else if (name == QStringLiteral("repeat")) {
        const QString mode = command.value(QStringLiteral("mode")).toString();
        if (mode == QStringLiteral("RepeatNone") || mode == QStringLiteral("RepeatAll")
            || mode == QStringLiteral("RepeatOne"))
            setRepeatMode(mode);
    } else if (name == QStringLiteral("shuffle")) {
        if (!m_player->localPlaylist())
            m_playQueue->setShuffled(command.value(QStringLiteral("value")).toBool());
    } else if (name == QStringLiteral("quality")) {
        selectStreamingQuality(
            command.value(QStringLiteral("bitrate")).toLongLong(), command.value(QStringLiteral("height")).toInt());
    } else if (name == QStringLiteral("stats")) {
        m_player->toggleDebugOsd();
    } else if (name == QStringLiteral("channelUp") || name == QStringLiteral("channelDown")) {
        // Only a channel playing can be changed; anything else keeps playing.
        if (m_player->live() || reconnectingLive() || m_changingChannel)
            name == QStringLiteral("channelUp") ? m_liveTv->channelUp() : m_liveTv->channelDown();
    } else if (name == QStringLiteral("navigate")) {
        // home, search, settings, guide, osd, menu or fullscreen: the shell's to do.
        emit remoteUiActionRequested(command.value(QStringLiteral("to")).toString());
    } else if (name == QStringLiteral("show")) {
        const QString itemId = command.value(QStringLiteral("itemId")).toString();
        if (!itemId.isEmpty())
            emit remoteContentRequested(m_provider->scoped(accountId, itemId),
                command.value(QStringLiteral("itemType")).toString(),
                command.value(QStringLiteral("title")).toString());
    } else if (name == QStringLiteral("message")) {
        const QString text = command.value(QStringLiteral("text")).toString().trimmed();
        if (!text.isEmpty())
            emit remoteMessageRequested(text);
    } else if (name == QStringLiteral("text")) {
        const QString text = command.value(QStringLiteral("value")).toString();
        if (QObject *focus = QGuiApplication::focusObject(); focus && !text.isEmpty()) {
            QInputMethodEvent input;
            input.setCommitString(text);
            QCoreApplication::sendEvent(focus, &input);
        }
    } else if (name == QStringLiteral("key")) {
        static const QHash<QString, int> keys { { QStringLiteral("up"), Qt::Key_Up },
            { QStringLiteral("down"), Qt::Key_Down }, { QStringLiteral("left"), Qt::Key_Left },
            { QStringLiteral("right"), Qt::Key_Right }, { QStringLiteral("pageUp"), Qt::Key_PageUp },
            { QStringLiteral("pageDown"), Qt::Key_PageDown }, { QStringLiteral("select"), Qt::Key_Return },
            { QStringLiteral("back"), Qt::Key_Back }, { QStringLiteral("home"), Qt::Key_Home },
            { QStringLiteral("end"), Qt::Key_End }, { QStringLiteral("space"), Qt::Key_Space } };
        const auto key = keys.constFind(command.value(QStringLiteral("name")).toString());
        if (key != keys.cend() && QGuiApplication::focusWindow()) {
            QKeyEvent press(QEvent::KeyPress, *key, Qt::NoModifier);
            QKeyEvent release(QEvent::KeyRelease, *key, Qt::NoModifier);
            QCoreApplication::sendEvent(QGuiApplication::focusWindow(), &press);
            QCoreApplication::sendEvent(QGuiApplication::focusWindow(), &release);
        }
    }
}

bool AppController::handleLocalControl(const QVariantMap& command)
{
    const QString name = command.value(QStringLiteral("command")).toString();
    if (name == QStringLiteral("play")) {
        const QString id = command.value(QStringLiteral("itemId")).toString();
        if (m_provider->accountOf(id).isEmpty() || SourceHub::rawId(id).isEmpty())
            return false;
        const bool muted = command.value(QStringLiteral("muted")).toBool();
        if (muted && inGroup())
            return false;
        playLocalItemId(id, command.value(QStringLiteral("fromStart")).toBool(), muted);
        return true;
    }
    if (name == QStringLiteral("click")) {
        const double seconds = command.value(QStringLiteral("positionTicks")).toLongLong() / 10'000'000.0;
        inGroup() ? m_group->requestSeek(seconds) : m_player->seekTimeline(seconds);
        return true;
    }
    if (name != QStringLiteral("pause") && name != QStringLiteral("unpause") && name != QStringLiteral("stop")
        && name != QStringLiteral("seek") && name != QStringLiteral("navigate") && name != QStringLiteral("key"))
        return false;
    handleRemoteCommand({}, command);
    return true;
}

namespace {

    // The items in the order the remote sent their IDs, skipping any that
    // could not be fetched. `index` follows the requested row, or is -1.
    std::vector<MovieItem> inRequestedOrder(
        const QStringList& itemIds, const std::vector<MovieItem>& items, int requestedIndex = -1, int *index = nullptr)
    {
        QHash<QString, const MovieItem *> itemsById;
        itemsById.reserve(static_cast<qsizetype>(items.size()));
        for (const MovieItem& item : items) {
            if (!itemsById.contains(item.id))
                itemsById.insert(item.id, &item);
        }
        std::vector<MovieItem> ordered;
        if (index)
            *index = -1;
        for (qsizetype i = 0; i < itemIds.size(); ++i) {
            const auto found = itemsById.constFind(itemIds.at(i));
            if (found == itemsById.cend())
                continue;
            if (index && i == requestedIndex)
                *index = static_cast<int>(ordered.size());
            ordered.push_back(**found);
        }
        return ordered;
    }

} // namespace

void AppController::playRemoteItems(const QString& accountId, const QVariantMap& command)
{
    QStringList itemIds;
    for (const QVariant& id : command.value(QStringLiteral("itemIds")).toList())
        itemIds.append(m_provider->scoped(accountId, id.toString()));
    // A broken list must not play a wrong subset.
    if (itemIds.isEmpty() || itemIds.contains(QString()))
        return;
    const QString mode = command.value(QStringLiteral("mode"), QStringLiteral("now")).toString();
    if (mode == QStringLiteral("next") || mode == QStringLiteral("last")) {
        queueRemoteItems(itemIds, mode == QStringLiteral("next"));
        return;
    }
    const int requestedIndex = command.value(QStringLiteral("index")).toInt();
    const qint64 startTicks = std::max<qint64>(0, command.value(QStringLiteral("positionTicks")).toLongLong());
    startAttempt({ .asker = PlayAttempt::Asker::Device,
        .itemId = itemIds.value(requestedIndex, itemIds.constFirst()),
        .fromStart = startTicks <= 0,
        .local = true,
        .remoteList = true,
        .run = [this, itemIds, requestedIndex, startTicks, shuffled = mode == QStringLiteral("shuffle")] {
            const auto generation = lookUp(tr("Starting playback…"));
            Async::runLatest(
                this, m_catalog->fetchItemsByIds(itemIds), m_playbackLoadGeneration, generation,
                [this, itemIds, requestedIndex, startTicks, shuffled,
                    quiet = asking(m_provider->accountOf(itemIds.constFirst()))](const std::vector<MovieItem>& items) {
                    if (!attemptGoesOn())
                        return;
                    // Preserve the requested order and the identity of the requested
                    // row even when some items could not be fetched.
                    int index = -1;
                    std::vector<MovieItem> ordered = inRequestedOrder(itemIds, items, requestedIndex, &index);
                    // Sources may fill in zero for both fields on a plain shuffle.
                    if (shuffled && requestedIndex == 0 && startTicks == 0)
                        index = randomPlayableIndex(ordered);
                    if (index < 0 || !isPlayableItem(ordered[size_t(index)])) {
                        endAttempt();
                        showErrorToast(tr("That item isn’t available here."));
                        return;
                    }
                    ordered[size_t(index)].resumeTicks = startTicks;
                    m_attempt->startTicks = startTicks;
                    playQueuedItems(ordered, index, shuffled);
                },
                [this](const std::exception_ptr& error) {
                    if (attemptGoesOn())
                        startFailed(error);
                },
                "remote playback");
        } });
}

// Adding to the queue starts nothing: it retires no play request and none
// retires it, but it answers for its own failures. A provider looks items up for
// one account in order, so an append sent after a remote play still lands in
// that play's queue.
void AppController::queueRemoteItems(const QStringList& itemIds, bool next)
{
    Async::runScoped(
        this, m_catalog->fetchItemsByIds(itemIds),
        [this, itemIds, next, group = inGroup(), quiet = asking(m_provider->accountOf(itemIds.value(0)))](
            const std::vector<MovieItem>& items) {
            const std::vector<MovieItem> ordered = inRequestedOrder(itemIds, items);
            if (ordered.empty())
                return showErrorToast(tr("That item isn’t available here."));
            queueTitles({ ordered, next, {}, group });
        },
        [this](const std::exception_ptr& error) { showFailure(exceptionMessage(error)); }, "remote queue");
}

} // namespace Spool
