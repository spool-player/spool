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

AppController::PlayDestination AppController::userPlayDestination() const
{
    return m_remoteTargets ? PlayDestination(m_remoteTargets->selection()) : std::nullopt;
}

bool AppController::destinationIsCurrent(const PlayDestination& destination) const
{
    return !destination || (m_remoteTargets && m_remoteTargets->isCurrent(*destination));
}

bool AppController::destinationGone(const PlayDestination& destination)
{
    if (destinationIsCurrent(destination))
        return false;
    endViewerPlay();
    return true;
}

// Returns true when the operation belongs to a remote (including failure), or
// its captured destination expired. Neither case may fall through to local play.
bool AppController::dispatchRemotePlay(const PlayDestination& destination, std::span<const MovieItem> items,
    int startIndex, bool fromStart, const QString& mode, std::optional<qint64> positionTicks)
{
    if (destinationGone(destination))
        return true;
    if (!destination || destination->targetId.isEmpty())
        return false;
    // The other device answers for a play from here on.
    if (mode == QStringLiteral("now") || mode == QStringLiteral("shuffle"))
        endViewerPlay();
    if (startIndex < 0 || startIndex >= static_cast<int>(items.size()) || items[size_t(startIndex)].id.isEmpty()
        || !isPlayableItem(items[size_t(startIndex)])) {
        setBusy(false);
        showErrorToast(QStringLiteral("This item cannot be queued."));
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
    if (!positionTicks && !fromStart) {
        const MovieItem& selected = items[size_t(startIndex)];
        MovieItem item;
        item.id = selected.id;
        item.runtimeTicks = selected.runtimeTicks;
        item.resumeTicks = selected.resumeTicks;
        m_catalog->applyLocalPlaybackState(item);
        ticks = isMeaningfulResumePosition(item.resumeTicks, item.runtimeTicks) ? item.resumeTicks : 0;
    }
    const auto selection = *destination;
    const bool startsPlayback = mode == QStringLiteral("now") || mode == QStringLiteral("shuffle");
    // The remote controller owns command busy/error state. Do not leave the
    // local loading indicator behind when a selected target disappears.
    setBusy(false);
    Async::runScoped(
        this, m_remoteTargets->play(selection, ids, index, QString::number(ticks), mode),
        [this, selection, startsPlayback](bool accepted) {
            if (!m_remoteTargets || !m_remoteTargets->isCurrent(selection))
                return;
            if (accepted && startsPlayback)
                stopPlayback();
        },
        [this, selection](const std::exception_ptr& error) {
            if (!m_remoteTargets || !m_remoteTargets->isCurrent(selection))
                return;
            showFailure(exceptionMessage(error));
        },
        "outbound remote playback");
    return true;
}

void AppController::transferPlaybackToRemote()
{
    const auto destination = userPlayDestination();
    if (!destination || destination->targetId.isEmpty() || !m_player->sessionActive())
        return;
    std::vector<MovieItem> items;
    items.reserve(size_t(m_playQueue->count()));
    for (int row = 0; row < m_playQueue->count(); ++row)
        items.push_back(m_playQueue->itemAt(row));
    dispatchRemotePlay(destination, items, m_playQueue->currentIndex(), false, QStringLiteral("now"),
        playbackPositionTicks(m_player->positionSeconds()));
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

bool AppController::enqueueForGroup(const MovieItem& item, bool queueNext)
{
    if (!inGroup())
        return false;
    if (item.id.isEmpty() || !item.isPlayable()) {
        setErrorText(QStringLiteral("This item cannot be queued."));
        return true;
    }
    m_group->requestQueueItems({ item.id }, queueNext);
    return true;
}

bool AppController::enqueueItems(const std::vector<MovieItem>& items, bool next)
{
    if (!inGroup())
        return m_playQueue->addToQueue(items, next);
    QStringList ids;
    for (const MovieItem& item : items) {
        if (!item.id.isEmpty() && isPlayableItem(item))
            ids.append(item.id);
    }
    m_group->requestQueueItems(ids, next);
    return true;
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
        if (inGroup()) {
            if (m_player->paused() != wantPaused)
                m_group->requestTogglePause();
        } else {
            m_player->setPaused(wantPaused);
        }
    } else if (name == QStringLiteral("playPause")) {
        groupOrLocalTogglePause();
    } else if (name == QStringLiteral("stop")) {
        m_player->stopWithReason(QStringLiteral("remote-stop"), true);
    } else if (name == QStringLiteral("seek")) {
        inGroup() ? m_group->requestSeek(seconds()) : m_player->seek(seconds());
    } else if (name == QStringLiteral("rewind")) {
        inGroup() ? m_group->requestRelativeSeek(-10.0) : m_player->seekBack();
    } else if (name == QStringLiteral("fastForward")) {
        inGroup() ? m_group->requestRelativeSeek(10.0) : m_player->seekForward();
    } else if (name == QStringLiteral("next")) {
        playLocalQueueNext(std::nullopt);
    } else if (name == QStringLiteral("previous")) {
        playLocalQueuePrevious(std::nullopt);
    } else if (name == QStringLiteral("volume")) {
        m_player->setVolume(command.value(QStringLiteral("value"), m_player->volume()).toInt());
    } else if (name == QStringLiteral("volumeStep")) {
        m_player->adjustVolume(command.value(QStringLiteral("delta")).toInt());
    } else if (name == QStringLiteral("mute")) {
        m_player->setMuted(command.value(QStringLiteral("value"), true).toBool());
    } else if (name == QStringLiteral("toggleMute")) {
        m_player->toggleMuted();
    } else if (name == QStringLiteral("audioTrack")) {
        m_player->selectAudioStreamIndex(command.value(QStringLiteral("index"), -1).toInt());
    } else if (name == QStringLiteral("subtitleTrack")) {
        m_player->selectSubtitleStreamIndex(command.value(QStringLiteral("index"), -1).toInt());
    } else if (name == QStringLiteral("repeat")) {
        const QString mode = command.value(QStringLiteral("mode")).toString();
        if (mode == QStringLiteral("RepeatNone") || mode == QStringLiteral("RepeatAll")
            || mode == QStringLiteral("RepeatOne"))
            setRepeatMode(mode);
    } else if (name == QStringLiteral("shuffle")) {
        m_playQueue->setShuffled(command.value(QStringLiteral("value")).toBool());
    } else if (name == QStringLiteral("quality")) {
        selectStreamingQuality(
            command.value(QStringLiteral("bitrate")).toLongLong(), command.value(QStringLiteral("height")).toInt());
    } else if (name == QStringLiteral("stats")) {
        m_player->toggleDebugOsd();
    } else if (name == QStringLiteral("channelUp") || name == QStringLiteral("channelDown")) {
        // Only a channel playing can be changed; anything else keeps playing.
        if (m_player->live())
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
    dismissPlayProblem();
    endViewerPlay();
    const int requestedIndex = command.value(QStringLiteral("index")).toInt();
    const qint64 startTicks = std::max<qint64>(0, command.value(QStringLiteral("positionTicks")).toLongLong());
    cancelPendingPlaybackRequests();
    m_playbackLookupPending = true;
    const RequestGeneration::Token generation = m_remotePlaybackRequestGeneration.current();
    setBusy(true, QStringLiteral("Starting playback…"));
    Async::runLatest(
        this, m_catalog->fetchItemsByIds(itemIds), m_remotePlaybackRequestGeneration, generation,
        [this, generation, itemIds, mode, requestedIndex, startTicks](const std::vector<MovieItem>& items) {
            if (!m_remotePlaybackRequestGeneration.isCurrent(generation))
                return;
            m_playbackLookupPending = false;
            setBusy(false);
            // Preserve the requested order and the identity of the requested
            // row even when some items could not be fetched.
            int index = -1;
            std::vector<MovieItem> ordered = inRequestedOrder(itemIds, items, requestedIndex, &index);
            const bool shuffled = mode == QStringLiteral("shuffle");
            if (shuffled)
                index = randomPlayableIndex(ordered);
            if (index < 0) {
                showErrorToast(QStringLiteral("That item isn't available here."));
                return;
            }
            ordered[size_t(index)].resumeTicks = startTicks;
            if (!m_playQueue->playNow(ordered, index))
                return;
            if (shuffled)
                m_playQueue->setShuffled(true);
            startQueuedPlayback(startTicks <= 0, startTicks);
        },
        [this, generation](const std::exception_ptr& error) {
            if (!m_remotePlaybackRequestGeneration.isCurrent(generation))
                return;
            m_playbackLookupPending = false;
            setBusy(false);
            showFailure(exceptionMessage(error));
        },
        "remote playback");
}

// Adding to the queue starts nothing, so an append has a token of its own: it
// retires no play request and none retires it. A provider looks items up for
// one account in order, so an append sent after a remote play still lands in
// that play's queue.
void AppController::queueRemoteItems(const QStringList& itemIds, bool next)
{
    const RequestGeneration::Token generation = m_remoteQueueGeneration.current();
    Async::runScoped(
        this, m_catalog->fetchItemsByIds(itemIds),
        [this, generation, itemIds, next](const std::vector<MovieItem>& items) {
            if (!m_remoteQueueGeneration.isCurrent(generation))
                return;
            const std::vector<MovieItem> ordered = inRequestedOrder(itemIds, items);
            if (ordered.empty()) {
                showErrorToast(QStringLiteral("That item isn't available here."));
                return;
            }
            enqueueItems(ordered, next);
        },
        [this, generation](const std::exception_ptr& error) {
            if (!m_remoteQueueGeneration.isCurrent(generation))
                return;
            showFailure(exceptionMessage(error));
        },
        "remote queue");
}

} // namespace Spool
