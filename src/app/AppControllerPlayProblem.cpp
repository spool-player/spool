// One start of playback (PlayAttempt), and why a Play the viewer asked for
// could not start: a dialog that names the source, the reason and the fix, and
// the same sentence kept for the title's page afterwards, instead of a toast
// that is gone in two seconds.
#include "AppController.h"

#include "../common/AsyncTask.h"
#include "../diagnostics/Diagnostics.h"
#include "../player/PlayQueueController.h"
#include "../player/PlaybackFailurePolicy.h"
#include "../player/PlayerController.h"
#include "../provider/ItemStateLedger.h"
#include "../provider/ProviderIssue.h"
#include "../provider/SourceHub.h"
#include "ArtworkService.h"
#include "ContentModelController.h"
#include "GroupPlaybackController.h"
#include "PlayProblem.h"

#include <algorithm>

namespace Spool {

void AppController::connectPlayProblems()
{
    if (m_artwork) {
        connect(this, &AppController::playbackStartingChanged, this, [this] {
            if (!playbackStarting())
                m_artwork->setOpeningItem({});
        });
    }
    // A changed note or a restart may be the very fix the problem asked for.
    // Not a note that changes while the dialog is up: nothing can have been
    // fixed behind it, and a provider often reports the cause just as the
    // failed Play returns.
    connect(m_provider, &SourceHub::homeProvidersChanged, this, [this] {
        if (const auto shown = m_playProblems.find(m_playProblemItem); shown != m_playProblems.end())
            shown->accountIssues
                = m_provider->accountHealth(shown->problem.value(QStringLiteral("accountId")).toString())
                      .value(QStringLiteral("issues"))
                      .toList();
        forgetPlayProblems([this](const QString& accountId, const QVariantList& issues) {
            return m_provider->accountHealth(accountId).value(QStringLiteral("issues")).toList() != issues;
        });
        offerOtherSource();
    });
    connect(m_provider, &SourceHub::sourceRanksChanged, this, &AppController::offerOtherSource);
    connect(m_player, &PlayerController::playbackStateChanged, this, &AppController::noteFirstPicture);
    // A session that ended before its first picture has its own answer on the
    // way, or none; either way it is no longer starting.
    connect(m_player, &PlayerController::sessionActiveChanged, this, [this] {
        if (m_player->sessionActive() || !m_attempt
            || (m_attempt->stage != PlayAttempt::Stage::Opening && m_attempt->stage != PlayAttempt::Stage::Playing))
            return;
        QMetaObject::invokeMethod(
            this,
            [this] {
                if (!m_attempt || m_player->sessionActive())
                    return;
                if (m_attempt->stage == PlayAttempt::Stage::Playing)
                    takeAttempt(); // the song ended, but its list may still be coming
                else if (m_attempt->stage == PlayAttempt::Stage::Opening)
                    endAttempt();
            },
            Qt::QueuedConnection);
    });
    m_group->setAsking([this](const QString& accountId) { return asking(accountId); });
    // What the group cannot fetch or queue will not start here.
    connect(m_group, &GroupPlaybackController::queueItemFailed, this,
        [this](const QString& itemId, const std::exception_ptr& error) {
            // A step or a row the group has moved past comes back without one.
            if (playbackStarting()
                && (m_attempt->playedId == itemId
                    || (itemId.isEmpty() && m_attempt->stage == PlayAttempt::Stage::Grouping))) {
                m_group->cancelPendingUnpause();
                startFailed(error);
            } else if (exceptionMessage(error) == QLatin1String("item_not_found")) {
                showErrorToast(tr("The group’s current item isn’t available here."));
            } else if (!m_liveTv->stepping()) {
                // The viewer has stepped to a newer channel while this answer was
                // out: that step's own start is what says so, as startFailed says.
                showFailure(exceptionMessage(error));
            }
        });
    connect(m_group, &GroupPlaybackController::errorText, this, &AppController::showErrorToast);
    // A press that ended before the group was asked. The next one may have
    // ended it, and is there by the time this runs.
    connect(
        this, &AppController::playbackStartingChanged, this,
        [this] {
            if (!playbackStarting() && !m_liveTv->stepping())
                m_group->endPress(false);
        },
        Qt::QueuedConnection);
    connect(m_group, &GroupPlaybackController::queueLoadOvertaken, this, [this] {
        if (m_attempt && m_attempt->stage == PlayAttempt::Stage::Grouping)
            endAttempt();
    });
    // One that is still opening is a Play's own, which goes on with its reply.
    connect(m_group, &GroupPlaybackController::queuePlaysHere, this, [this] {
        if (m_attempt && m_attempt->stage == PlayAttempt::Stage::Grouping && m_player->playbackStarted())
            m_attempt->playedId == m_player->playbackItemId() ? setStage(PlayAttempt::Stage::Playing) : endAttempt();
    });
    connect(m_group, &GroupPlaybackController::groupChanged, this, [this] {
        // What the group was to start does not start without it.
        if (playbackStarting() && m_attempt->grouped && m_attempt->stage != PlayAttempt::Stage::Opening && !inGroup())
            cancelPendingPlaybackRequests();
        offerOtherSource();
    });
    connect(m_player, &PlayerController::tracksChanged, this, [this] {
        if (m_player->sessionActive() && m_player->fileLoaded() && !m_player->playbackItemId().isEmpty())
            m_playedTracks.insert(m_player->playbackItemId(), m_player->selectedTrackPreferences());
    });
}

QVariantMap AppController::playProblem() const
{
    const RememberedProblem shown = m_playProblems.value(m_playProblemItem);
    const std::vector<PlayAttempt::Refusal>& refusals = shown.attempt.refusals;
    QVariantMap problem = shown.problem;
    if (!problem.isEmpty())
        problem.insert(QStringLiteral("next"),
            !inGroup() && m_playQueue->neighbour(rowAskedFor(), 1) >= 0
                && m_playQueue->itemAt(rowAskedFor()).id == shown.attempt.playedId);
    if (refusals.size() < 2)
        return problem;
    QVariantMap issue = problem.value(QStringLiteral("issue")).toMap();
    const bool everyCopy = problem.value(QStringLiteral("otherSource")).toMap().isEmpty();
    if (everyCopy) {
        // One answer for all of them, and no way back to a copy that has
        // already refused.
        QStringList names;
        QStringList reasons;
        for (const PlayAttempt::Refusal& refusal : refusals) {
            if (!names.contains(refusal.sourceName))
                names.append(refusal.sourceName);
            const QString summary = refusal.issue.value(QStringLiteral("summary")).toString();
            reasons.append(summary.contains(refusal.sourceName) ? summary : refusal.sourceName + u": " + summary);
        }
        const QString last = names.takeLast();
        const QString everyone = names.isEmpty() ? last : tr("%1 and %2").arg(names.join(QStringLiteral(", ")), last);
        issue = ProviderIssue::make(QStringLiteral("no_copy_plays"), QStringLiteral("error"),
            tr("%1 couldn’t play this item.").arg(everyone), reasons);
        problem.insert(QStringLiteral("sourceName"), QString());
    }
    // Something the viewer can do outlives the refusals after it: an expired
    // sign-in before a setting.
    if (issue.value(QStringLiteral("action")).toString().isEmpty()) {
        for (const QLatin1String action : { QLatin1String("signIn"), QLatin1String("settings") }) {
            const auto fix = std::find_if(refusals.begin(), refusals.end(), [&](const PlayAttempt::Refusal& refusal) {
                return refusal.issue.value(QStringLiteral("action")).toString() == action;
            });
            if (fix == refusals.end())
                continue;
            issue.insert(QStringLiteral("action"), action);
            issue.insert(QStringLiteral("actionLabel"),
                action == QLatin1String("signIn") ? tr("Sign in to %1 again").arg(fix->sourceName)
                                                  : fix->issue.value(QStringLiteral("actionLabel")).toString());
            problem.insert(QStringLiteral("accountId"), m_provider->accountOf(fix->itemId));
            break;
        }
    }
    if (everyCopy)
        problem.insert(QStringLiteral("retry"),
            issue.value(QStringLiteral("action")).toString().isEmpty()
                || std::any_of(refusals.begin(), refusals.end(),
                    [](const PlayAttempt::Refusal& refusal) { return refusal.retry; }));
    problem.insert(QStringLiteral("issue"), issue);
    return problem;
}

// Which copy the open dialog offers. It stays the one the button names while
// that copy can still play; a copy that refused in this attempt never returns.
void AppController::offerOtherSource()
{
    const auto shown = m_playProblems.find(m_playProblemItem);
    if (m_playProblemItem.isEmpty() || shown == m_playProblems.end())
        return;
    QStringList refused;
    for (const PlayAttempt::Refusal& refusal : shown->attempt.refusals)
        refused.append(refusal.itemId);
    const QString copy = shown->attempt.container ? shown->attempt.playedId : shown->attempt.itemId;
    const QString key = QStringLiteral("otherSource");
    const QVariantMap before = shown->problem.value(key).toMap();
    // A group plays from one account, so no other copy is a way out of it.
    const QVariantMap other = m_provider->otherPlayableSource(
        copy, refused, before.value(QStringLiteral("itemId")).toString(), inGroup() ? m_group->accountId() : QString());
    if (shown->problem.contains(key) && other == before)
        return;
    shown->problem.insert(key, other);
    emit playProblemChanged();
}

QVariantMap AppController::playProblems() const
{
    QVariantMap problems;
    for (auto it = m_playProblems.cbegin(); it != m_playProblems.cend(); ++it)
        problems.insert(it.key(), it->problem);
    return problems;
}

QString AppController::startingPlayItemId() const
{
    // The player shows its own progress once it has the stream.
    return playbackStarting() && m_attempt->asker == PlayAttempt::Asker::Viewer
            && m_attempt->stage != PlayAttempt::Stage::Opening && !m_attempt->rejoining
        ? m_attempt->itemId
        : QString();
}

void AppController::setAttempt(std::optional<PlayAttempt> attempt)
{
    const bool starting = playbackStarting();
    const QString item = startingPlayItemId();
    m_attempt = std::move(attempt);
    if (playbackStarting() != starting || startingPlayItemId() != item)
        emit playbackStartingChanged();
}

void AppController::setStage(PlayAttempt::Stage stage)
{
    const bool starting = playbackStarting();
    const QString item = startingPlayItemId();
    m_attempt->stage = stage;
    if (stage == PlayAttempt::Stage::Opening)
        m_openingReplaced = false;
    else if (stage == PlayAttempt::Stage::Playing) {
        m_attempt->refusals.clear();
        m_attempt->rejoining = m_attempt->askedAgain = false;
        setBusy(false);
        if (m_pending.steps) {
            QMetaObject::invokeMethod(
                this,
                [this, generation = m_playbackLoadGeneration.current()] {
                    if (m_playbackLoadGeneration.isCurrent(generation))
                        takeSteps();
                },
                Qt::QueuedConnection);
        }
    }
    if (playbackStarting() != starting || startingPlayItemId() != item)
        emit playbackStartingChanged();
}

std::optional<PlayAttempt> AppController::takeAttempt()
{
    std::optional<PlayAttempt> attempt;
    if (m_attempt && m_attempt->stage != PlayAttempt::Stage::SigningIn) {
        const bool wasStarting = playbackStarting();
        attempt = std::exchange(m_attempt, {});
        if (wasStarting)
            emit playbackStartingChanged();
    }
    return attempt;
}

bool AppController::beginAttempt(PlayAttempt attempt)
{
    const QPointer<AppController> guard(this);
    if (m_player->sessionActive() && !m_player->playbackStarted())
        m_openingReplaced = true;
    // What another device started goes on for that device.
    if (attempt.afterEnd && m_attempt && m_attempt->asker == PlayAttempt::Asker::Device)
        attempt.asker = PlayAttempt::Asker::Device;
    // From the dialog the same start goes on, with what was chosen for it.
    const StreamChoice chosen = attempt.itemId == m_playProblemItem ? m_player->awaitedTracks() : StreamChoice {};
    // Pages of the list that plays go on arriving, in case it stays.
    if (!attempt.queueStep && attempt.asker != PlayAttempt::Asker::Queue
        && (m_listStarts || !m_player->sessionActive()))
        cancelListPages();
    // A step takes along what waits to be added.
    auto additions = attempt.queueStep ? std::exchange(m_pending.additions, {}) : std::vector<Addition> {};
    const auto generation = cancelPendingPlaybackRequests(false, !attempt.afterEnd);
    if (guard)
        m_pending.additions.insert(m_pending.additions.begin(), std::make_move_iterator(additions.begin()),
            std::make_move_iterator(additions.end()));
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return false;
    m_player->awaitTracks(chosen);
    m_liveTv->dropPending();
    if (attempt.asker != PlayAttempt::Asker::Group)
        m_group->press();
    // The dialog is about one attempt; whatever plays next takes it away.
    dismissPlayProblem();
    if (guard && m_remoteTargets)
        m_remoteTargets->cancelReconnect();
    if (!guard || !m_playbackLoadGeneration.isCurrent(generation))
        return false;
    attempt.stage = PlayAttempt::Stage::LookingUp;
    attempt.grouped = false;
    attempt.rejoining = attempt.askedAgain = false;
    attempt.destination = attempt.local ? std::nullopt : userPlayDestination();
    attempt.playedId = attempt.itemId;
    attempt.startTicks.reset();
    if (m_artwork && attempt.asker == PlayAttempt::Asker::Viewer && !attempt.autoAdvance
        && (!attempt.destination || attempt.destination->targetId.isEmpty()))
        m_artwork->setOpeningItem(attempt.itemId);
    setAttempt(std::move(attempt));
    return guard && m_playbackLoadGeneration.isCurrent(generation);
}

void AppController::startAttempt(PlayAttempt attempt)
{
    if (m_shuttingDown || attempt.itemId.isEmpty())
        return;
    // Once the file is open it may have run dry before its first picture, and
    // a press asks for it anew.
    const bool opened = m_attempt && m_attempt->stage == PlayAttempt::Stage::Opening && m_player->fileLoaded();
    if (m_attempt && !opened && m_attempt->isRepeatedBy(attempt)) {
        // Still newer than a channel change in between.
        m_liveTv->dropPending();
        return;
    }
    const auto run = attempt.run;
    if (beginAttempt(std::move(attempt)))
        run();
}

void AppController::continueAttempt(const QString& busyText)
{
    if (m_attempt && m_attempt->stage == PlayAttempt::Stage::Playing && m_attempt->playedId == m_activePlaybackItem.id)
        m_attempt->rejoining = true;
    else if (!attemptPlays(m_activePlaybackItem.id))
        setAttempt(PlayAttempt { .asker = PlayAttempt::Asker::Queue,
            .itemId = m_activePlaybackItem.id,
            .local = true,
            .playedId = m_activePlaybackItem.id });
    setStage(PlayAttempt::Stage::Starting);
    setBusy(true, busyText);
}

void AppController::prepareRetryAttempt(qint64 positionTicks)
{
    if (!m_attempt || m_attempt->playedId != m_activePlaybackItem.id
        || (m_attempt->stage != PlayAttempt::Stage::Playing && m_attempt->run))
        return;
    const MovieItem item = PlaybackFailurePolicy::retryItem(m_activePlaybackItem, positionTicks);
    const PlayStart start = m_retryStart;
    m_attempt->itemId = item.id;
    m_attempt->container = m_attempt->fromStart = false;
    m_attempt->position = PlayAttempt::Position { positionTicks, item.runtimeTicks };
    m_attempt->positionAsked = positionTicks > 0;
    m_attempt->run = [this, item, start] {
        if (inGroup())
            return rejoinGroup();
        if (m_playQueue->currentItem().id != item.id)
            return fetchPlayItem();
        setStage(PlayAttempt::Stage::Starting);
        setBusy(true, QStringLiteral("Starting…"));
        Async::runScoped(
            this, startPlayback(item, false, false, start), [] {},
            [this](const std::exception_ptr& error) {
                if (attemptGoesOn())
                    startFailed(error);
            },
            "broken stream retry");
    };
}

// The others have gone on meanwhile, and must neither wait nor be pulled back.
void AppController::rejoinGroup()
{
    if (!inGroup())
        return fetchPlayItem();
    waitForGroup(tr("Joining the group…"));
    m_group->rejoin();
}

RequestGeneration::Token AppController::lookUp(const QString& busyText)
{
    setStage(PlayAttempt::Stage::LookingUp);
    const auto generation = m_playbackLoadGeneration.next();
    setBusy(true, busyText);
    return generation;
}

void AppController::waitForGroup(const QString& busyText)
{
    lookUp(busyText);
    setStage(PlayAttempt::Stage::Grouping);
    m_attempt->grouped = true;
}

bool AppController::attemptGoesOn()
{
    if (!playbackStarting())
        return false;
    if (destinationIsCurrent(m_attempt->destination))
        return true;
    endAttempt();
    return false;
}

bool AppController::attemptPlays(const QString& itemId) const
{
    return playbackStarting() && !m_attempt->lookingUp() && m_attempt->playedId == itemId;
}

void AppController::endAttempt()
{
    if (m_attempt && m_attempt->stage == PlayAttempt::Stage::SigningIn)
        return;
    if (!m_attempt && !m_pending.steps)
        return;
    setAttempt({});
    setBusy(false);
    decideQueue(false);
}

bool AppController::cancelPendingPlayback()
{
    if (!playbackStarting() && !m_changingChannel)
        return false;
    // Until the player is given the new title, the one before it plays on.
    if (m_attempt && (replacing() || m_pending.changesQueue()) && m_player->sessionActive())
        cancelPendingPlaybackRequests(true);
    else
        m_player->stopWithReason(QStringLiteral("pending-playback-cancelled"), true);
    return true;
}

void AppController::leavePage()
{
    dismissPlayProblem();
    m_liveTv->dropPending();
    callOffPlay();
}

bool AppController::callOffPlay()
{
    if (std::exchange(m_waitingRemotePlay, {}))
        return true;
    return !startingPlayItemId().isEmpty() && cancelPendingPlayback();
}

std::optional<PlayAttempt::Position> AppController::knownPosition(MovieItem item) const
{
    m_ledger->overlay(item);
    const qint64 place = placeOf(item);
    return place ? std::optional(PlayAttempt::Position { place, item.runtimeTicks }) : std::nullopt;
}

void AppController::noteAttemptItem(const MovieItem& item)
{
    m_attempt->playedId = item.id;
    if (m_artwork && (item.itemType == QStringLiteral("Audio") || item.itemType == QStringLiteral("AudioBook")))
        m_artwork->setOpeningItem({});
    // Without progress of its own a title resumes nowhere, and another copy
    // may still know where the viewer was.
    m_attempt->position = !m_attempt->fromStart && item.resumeTicks > 0
        ? std::optional(PlayAttempt::Position { item.resumeTicks, item.runtimeTicks })
        : std::nullopt;
    if (!m_attempt->series.isValid() && item.itemType == QStringLiteral("Episode"))
        m_attempt->series = { m_provider->accountOf(item.id), item.seriesId };
}

// Who answers a start that failed follows from who asked, here and nowhere
// else, one answer each:
// - What the viewer pressed or watches, the next in the queue and the group's
//   included, whatever step of it failed: the dialog (explain), which keeps
//   what was asked for.
// - What nobody may be there to read a dialog about, such as another device's
//   command, a launch or music behind the pages, and a step to a channel,
//   which must not end the stepping: one toast, with Try again once there is
//   an item to try.
// While it runs, the account's own notice stays quiet (showAccountProblem).
void AppController::startFailed(const std::exception_ptr& error)
{
    auto attempt = takeAttempt();
    const bool channel = m_activePlaybackItem.itemType == QStringLiteral("TvChannel");
    // With nothing left playing, the viewer goes on in the queue they asked for.
    const bool refused = m_player->sessionActive() && m_pending.changesQueue();
    const bool follow = attempt && !attempt->lookingUp() && !m_player->sessionActive();
    decideQueue(follow);
    if (m_liveTv->stepping())
        return clearPlaybackWait();
    if (follow && takeSteps())
        return;
    const bool lookingUp = attempt && attempt->lookingUp();
    const QString code = exceptionMessage(error);
    QString message = Diagnostics::userError(
        code, lookingUp ? UserErrorFormatter::Context::General : UserErrorFormatter::Context::Playback);
    auto problem = error;
    if (code == QStringLiteral("drive_unresponsive")) {
        message = tr("The download drive or folder is not responding.");
        problem = std::make_exception_ptr(ProviderIssue::PlaybackUnavailable(
            ProviderIssue::make(code, QStringLiteral("error"), message, {}, QStringLiteral("retry"))));
    }
    if (!lookingUp && channel && !PlayProblem::cancelled(code)) {
        // A channel step has only a toast. Give it the same reason as a direct press.
        try {
            std::rethrow_exception(error);
        } catch (const ProviderIssue::PlaybackUnavailable& unavailable) {
            message = unavailable.issue().value(QStringLiteral("summary")).toString();
        } catch (...) {
            using Family = UserErrorFormatter::Family;
            const auto family = UserErrorFormatter::classify(code);
            if (family == Family::Timeout || family == Family::Conflict
                || (family == Family::Other && !UserErrorFormatter::readable(code))) {
                message = tr("Couldn’t open the channel. All tuners may be in use, perhaps by a recording.");
                problem = std::make_exception_ptr(
                    ProviderIssue::PlaybackUnavailable(ProviderIssue::make(QStringLiteral("channel_unavailable"),
                        QStringLiteral("error"), message, {}, QStringLiteral("retry"))));
            }
        }
    }
    if (attempt && explain(*attempt, problem)) {
        clearPlaybackWait();
        if (!lookingUp)
            m_player->reportStartFailure(message);
    } else if (refused && attempt && attempt->asker == PlayAttempt::Asker::Queue && attempt->run) {
        // The toast retries the requested row. The active item is the film still playing.
        offerPlaybackRetry(message, std::move(attempt));
    } else if (lookingUp || m_player->localPlaylist()) {
        clearPlaybackWait();
        showErrorToast(message);
    } else {
        showPlaybackFailure(message);
    }
}

// A stream the player could not open, or could not keep open.
void AppController::streamFailed(const QString& detail)
{
    constexpr auto context = UserErrorFormatter::Context::Playback;
    // The viewer has moved on to the next channel.
    if (m_liveTv->stepping()) {
        endAttempt();
        return clearPlaybackWait();
    }
    const bool broken = detail == QLatin1String("stream_broken")
        || detail == QLatin1String(PlaybackFailurePolicy::kBrokenStreamMessage);
    if (attemptPlays(m_activePlaybackItem.id)
        || (broken && m_attempt && m_attempt->stage == PlayAttempt::Stage::Playing
            && m_attempt->playedId == m_activePlaybackItem.id)) {
        const auto attempt = takeAttempt();
        if (takeSteps())
            return;
        const std::string code = broken ? std::string("stream_broken")
            : UserErrorFormatter::classify(detail, context) == UserErrorFormatter::Family::Media
            ? std::string("media_failed")
            : detail.toStdString();
        if (explain(*attempt, std::make_exception_ptr(std::runtime_error(code)))) {
            clearPlaybackWait();
            return;
        }
    }
    offerPlaybackRetry(broken ? QString::fromLatin1(PlaybackFailurePolicy::kBrokenStreamMessage)
                              : Diagnostics::userError(detail, context));
}

bool AppController::explain(const PlayAttempt& failed, const std::exception_ptr& error)
{
    if (!failed.run || failed.asker == PlayAttempt::Asker::Device || failed.asker == PlayAttempt::Asker::Channel
        || (m_playerMinimized && !failed.justPressed()))
        return false;
    const QString code = exceptionMessage(error);
    // A Play the viewer called off, such as by closing the source's own picker,
    // needs no words. One whose account changed under it still toasts.
    if (PlayProblem::cancelled(code))
        return code != QLatin1String("source_changed");
    std::optional<QVariantMap> answer;
    try {
        std::rethrow_exception(error);
    } catch (const ProviderIssue::PlaybackUnavailable& unavailable) {
        answer = unavailable.issue();
    } catch (...) {
    }
    PlayAttempt attempt = failed;
    const QString accountId = m_provider->accountOf(attempt.itemId);
    const QVariantMap health = m_provider->accountHealth(accountId);
    PlayProblem::Account account { m_provider->sourceNameOf(attempt.itemId),
        health.value(QStringLiteral("issues")).toList(), health.value(QStringLiteral("hasSettings")).toBool() };
    const PlayProblem::Reason reason = PlayProblem::reasonFor(code, answer, account);
    if (!attempt.tracks) {
        if (const auto tracks = m_playedTracks.constFind(attempt.playedId); tracks != m_playedTracks.cend())
            attempt.tracks = *tracks;
    }
    std::vector<PlayAttempt::Refusal> refusals = std::exchange(attempt.refusals, {});
    // What the page knows the copy by: the list that was pressed, or the title.
    const PlayAttempt::Refusal refusal { attempt.container ? attempt.playedId : attempt.itemId, account.sourceName,
        reason.issue, reason.retry || reason.issue.value(QStringLiteral("action")).toString() == QLatin1String("retry"),
        std::make_shared<const PlayAttempt>(attempt) };
    const auto earlier = std::find_if(refusals.begin(), refusals.end(),
        [&refusal](const PlayAttempt::Refusal& candidate) { return candidate.itemId == refusal.itemId; });
    if (earlier == refusals.end())
        refusals.push_back(refusal);
    else
        *earlier = refusal;
    attempt.refusals = std::move(refusals);
    const QVariantMap problem { { QStringLiteral("itemId"), attempt.itemId },
        { QStringLiteral("accountId"), accountId }, { QStringLiteral("sourceName"), account.sourceName },
        { QStringLiteral("issue"), reason.issue }, { QStringLiteral("retry"), reason.retry } };
    m_playProblemItem = attempt.itemId;
    m_playProblems.insert(m_playProblemItem, { problem, account.issues, std::move(attempt) });
    offerOtherSource();
    return true;
}

std::shared_ptr<void> AppController::asking(const QString& accountId)
{
    m_askedAccounts.append(accountId);
    return { this, [guard = QPointer(this), accountId](void *) {
                if (guard)
                    guard->m_askedAccounts.removeOne(accountId);
            } };
}

void AppController::showAccountProblem(const QString& message, bool background, const QString& accountId)
{
    // Whatever is asking this account for a stream or a queue gives its own
    // answer about it, or was called off and needs none.
    if (background && !accountId.isEmpty()
        && (m_askedAccounts.contains(accountId)
            || (playbackStarting() && m_provider->accountOf(m_attempt->itemId) == accountId)))
        return;
    showProblem(message, background);
}

void AppController::noteFirstPicture()
{
    if (m_player->playbackStarted())
        m_openingReplaced = false;
    if (!m_attempt || m_attempt->stage != PlayAttempt::Stage::Opening || !m_player->playbackStarted()
        || (!m_attempt->playedId.isEmpty() && m_player->playbackItemId() != m_attempt->playedId))
        return;
    const QString itemId = m_attempt->itemId;
    setStage(PlayAttempt::Stage::Playing);
    if (!m_playProblems.remove(itemId))
        return;
    if (m_playProblemItem == itemId)
        m_playProblemItem.clear();
    emit playProblemChanged();
}

void AppController::forgetPlayProblems(
    const std::function<bool(const QString& accountId, const QVariantList& issues)>& stale, bool leaving)
{
    bool changed = false;
    for (auto it = m_playProblems.begin(); it != m_playProblems.end();) {
        // Only an account problem can be fixed by recovery. Nothing to play
        // also borrows its suggested fix from the account's notes.
        const auto issue = it->problem.value(QStringLiteral("issue")).toMap();
        const QString code = issue.value(QStringLiteral("code")).toString();
        const bool accountProblem = code == QLatin1String("unreachable") || code == QLatin1String("timeout")
            || issue.value(QStringLiteral("action")).toString() == QLatin1String("signIn")
            || code == QLatin1String("nothing_to_play") || it->accountIssues.contains(issue);
        const bool gone = (leaving || accountProblem)
            && stale(it->problem.value(QStringLiteral("accountId")).toString(), it->accountIssues);
        // Never from under a finger on OK: an open dialog closes first.
        if (gone && m_playProblemItem != it.key()) {
            it = m_playProblems.erase(it);
            changed = true;
        } else {
            it->outdated |= gone;
            ++it;
        }
    }
    if (changed)
        emit playProblemChanged();
}

void AppController::dismissPlayProblem()
{
    if (m_playProblemItem.isEmpty())
        return;
    const auto shown = m_playProblems.constFind(std::exchange(m_playProblemItem, {}));
    if (shown != m_playProblems.cend() && shown->outdated)
        m_playProblems.erase(shown);
    emit playProblemChanged();
}

void AppController::retryPlay(const QString& requested)
{
    PlayAttempt again = m_playProblems.value(requested.isEmpty() ? m_playProblemItem : requested).attempt;
    if (!requested.isEmpty()) {
        // From the dialog it goes on with the same copies; from the page anew.
        again.refusals.clear();
    } else if (again.refusals.size() > 1 && playProblem().value(QStringLiteral("otherSource")).toMap().isEmpty()) {
        // With every copy asked, the one that may answer differently now.
        const auto refusals = again.refusals;
        const auto refusal = std::find_if(refusals.crbegin(), refusals.crend(),
            [](const PlayAttempt::Refusal& candidate) { return candidate.retry; });
        if (refusal != refusals.crend()) {
            again = *refusal->asked;
            again.refusals = refusals;
        }
    }
    // Whoever asked before, now it is the viewer.
    if (again.asker != PlayAttempt::Asker::Viewer) {
        again.asker = PlayAttempt::Asker::Viewer;
        again.local = again.afterEnd = false;
    }
    startAttempt(std::move(again));
}

void AppController::playOtherSource()
{
    const RememberedProblem shown = m_playProblems.value(m_playProblemItem);
    // The copy the button names, whatever ranking says by now.
    const QString other
        = shown.problem.value(QStringLiteral("otherSource")).toMap().value(QStringLiteral("itemId")).toString();
    if (!other.isEmpty())
        playCopy(other, shown.attempt);
}

void AppController::playCopy(const QString& itemId, PlayAttempt asked)
{
    asked.itemId = itemId;
    asked.container = false;
    asked.positionAsked = true;
    asked.explicitSource = true;
    asked.run = [this] { fetchPlayItem(); };
    startAttempt(std::move(asked));
}

void AppController::keepPlayForSignIn()
{
    const QString accountId = playProblem().value(QStringLiteral("accountId")).toString();
    auto refusals = m_playProblems.value(m_playProblemItem).attempt.refusals;
    const auto expired = std::find_if(refusals.begin(), refusals.end(), [&](const PlayAttempt::Refusal& refusal) {
        return m_provider->accountOf(refusal.itemId) == accountId
            && refusal.issue.value(QStringLiteral("action")).toString() == QLatin1String("signIn");
    });
    if (expired == refusals.end())
        return;
    PlayAttempt waiting = *expired->asked;
    // This copy will have a new answer to give.
    refusals.erase(expired);
    waiting.refusals = std::move(refusals);
    waiting.stage = PlayAttempt::Stage::SigningIn;
    setAttempt(std::move(waiting));
}

void AppController::playAfterSignIn(const QString& accountId, bool signedIn)
{
    if (!m_attempt || m_attempt->stage != PlayAttempt::Stage::SigningIn)
        return;
    // The first sign-in to end decides, whichever it was.
    PlayAttempt waiting = *m_attempt;
    setAttempt({});
    if (signedIn && m_provider->accountOf(waiting.itemId) == accountId)
        startAttempt(std::move(waiting));
}

} // namespace Spool
