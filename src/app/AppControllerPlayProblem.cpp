// Why a Play the viewer asked for could not start: a dialog that names the
// source, the reason and the fix, and the same sentence kept for the title's
// page afterwards, instead of a toast that is gone in two seconds.
#include "AppController.h"

#include "../provider/ProviderIssue.h"
#include "../provider/SourceHub.h"
#include "PlayProblem.h"

namespace Spool {

void AppController::connectPlayProblems()
{
    // A changed note or a restart may be the very fix the problem asked for.
    // Not while the dialog is up: nothing can have been fixed behind it, and
    // a provider often reports the cause just as the failed Play returns.
    connect(m_provider, &SourceHub::homeProvidersChanged, this, [this] {
        if (const auto shown = m_playProblems.find(m_playProblemItem); shown != m_playProblems.end())
            shown->accountIssues
                = m_provider->accountHealth(shown->problem.value(QStringLiteral("accountId")).toString())
                      .value(QStringLiteral("issues"))
                      .toList();
        forgetPlayProblems([this](const QString& accountId, const QVariantList& issues) {
            return m_provider->accountHealth(accountId).value(QStringLiteral("issues")).toList() != issues;
        });
    });
    connect(m_provider, &SourceHub::sourceAvailable, this, [this](const QString& restarted) {
        forgetPlayProblems(
            [&restarted](const QString& accountId, const QVariantList&) { return accountId == restarted; });
    });
}

QVariantMap AppController::playProblem() const
{
    return m_playProblems.value(m_playProblemItem).problem;
}

QVariantMap AppController::playProblems() const
{
    QVariantMap problems;
    for (auto it = m_playProblems.cbegin(); it != m_playProblems.cend(); ++it)
        problems.insert(it.key(), it->problem);
    return problems;
}

void AppController::beginViewerPlay(
    const QString& itemId, bool fromStart, std::function<void()> replay, std::optional<CarriedPosition> carried)
{
    const bool changed = m_viewerPlay.itemId != itemId;
    m_viewerPlay = { itemId, itemId, fromStart, carried, std::move(replay) };
    if (changed)
        emit startingPlayItemIdChanged();
}

void AppController::viewerPlayRuns(const QString& itemId, const QString& playedId)
{
    if (!itemId.isEmpty() && m_viewerPlay.itemId == itemId)
        m_viewerPlay.playedId = playedId;
}

void AppController::endViewerPlay()
{
    if (m_viewerPlay.itemId.isEmpty())
        return;
    m_viewerPlay = {};
    emit startingPlayItemIdChanged();
}

bool AppController::viewerPlayFailed(const QString& playedId, const std::exception_ptr& error)
{
    if (playedId.isEmpty() || m_viewerPlay.playedId != playedId)
        return false;
    const QString code = exceptionMessage(error);
    const ViewerPlay play = m_viewerPlay;
    const QString itemId = play.itemId;
    endViewerPlay();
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
    const QString accountId = m_provider->accountOf(itemId);
    const QVariantMap health = m_provider->accountHealth(accountId);
    PlayProblem::Account account { m_provider->sourceNameOf(itemId), health.value(QStringLiteral("issues")).toList(),
        health.value(QStringLiteral("hasSettings")).toBool() };
    const PlayProblem::Reason reason = PlayProblem::reasonFor(code, answer, account);
    const QVariantMap problem { { QStringLiteral("itemId"), itemId }, { QStringLiteral("accountId"), accountId },
        { QStringLiteral("sourceName"), account.sourceName }, { QStringLiteral("issue"), reason.issue },
        { QStringLiteral("retry"), reason.retry },
        { QStringLiteral("otherSource"), m_provider->otherPlayableSource(itemId) } };
    m_playProblems.insert(itemId, { problem, account.issues, play });
    m_playProblemItem = itemId;
    emit playProblemChanged();
    return true;
}

void AppController::showAccountProblem(const QString& message, bool background, const QString& accountId)
{
    if (background && m_busy && !accountId.isEmpty() && !m_viewerPlay.itemId.isEmpty()
        && m_provider->accountOf(m_viewerPlay.itemId) == accountId)
        return;
    showProblem(message, background);
}

void AppController::playStarted(const QString& playedId)
{
    QString itemId = playedId;
    if (m_viewerPlay.playedId == playedId) {
        itemId = m_viewerPlay.itemId;
        endViewerPlay();
    }
    if (!m_playProblems.remove(itemId))
        return;
    if (m_playProblemItem == itemId)
        m_playProblemItem.clear();
    emit playProblemChanged();
}

void AppController::forgetPlayProblems(
    const std::function<bool(const QString& accountId, const QVariantList& issues)>& stale)
{
    bool changed = false;
    for (auto it = m_playProblems.begin(); it != m_playProblems.end();) {
        if (stale(it->problem.value(QStringLiteral("accountId")).toString(), it->accountIssues)) {
            if (m_playProblemItem == it.key())
                m_playProblemItem.clear();
            it = m_playProblems.erase(it);
            changed = true;
        } else {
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
    m_playProblemItem.clear();
    emit playProblemChanged();
}

void AppController::retryPlay(const QString& requested)
{
    const QString itemId = requested.isEmpty() ? m_playProblemItem : requested;
    if (itemId.isEmpty())
        return;
    // Exactly the request that failed: its row, position or history account.
    const std::function<void()> replay = m_playProblems.value(itemId).play.replay;
    dismissPlayProblem();
    if (replay)
        replay();
    else
        playItemId(itemId);
}

void AppController::playOtherSource(const QString& requested)
{
    const QString itemId = requested.isEmpty() ? m_playProblemItem : requested;
    const QString other = m_provider->otherPlayableSource(itemId).value(QStringLiteral("itemId")).toString();
    if (other.isEmpty())
        return;
    // Restart stays a restart and a carried position stays where it was.
    const ViewerPlay play = m_playProblems.value(itemId).play;
    dismissPlayProblem();
    if (play.carried)
        playItemIdFrom(other, play.carried->positionTicks, play.carried->runtimeTicks);
    else
        playItemId(other, play.fromStart);
}

} // namespace Spool
