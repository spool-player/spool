#include "PlayOutbox.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../provider/SourceHub.h"
#include "UserItemStateController.h"

#include <QCoroFuture>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>

#include <algorithm>

namespace Spool {

namespace {

    constexpr size_t kMaximumPlays = 500;
    constexpr qint64 kKeptMs = qint64(30) * 24 * 60 * 60 * 1000;
    // The start of 2026. A clock that says less was never set.
    constexpr qint64 kEarliestMs = 1'767'225'600'000;
    // Nothing says when a server that failed is well again.
    constexpr int kRetryMs = 15 * 60 * 1000;

    // How far a source's position may lag behind the last one it was told.
    constexpr qint64 kLateTicks = 90 * qint64(10'000'000);

    PastPlay::Known stateOf(const MovieItem& item)
    {
        return { item.played, normalizedResumeTicks(item.resumeTicks, item.runtimeTicks), item.datePlayed };
    }

    // A play whose time cannot be right counts as older than anything its
    // source holds.
    bool timeKnown(const PastPlay& play)
    {
        return play.deviceAtMs >= kEarliestMs && play.deviceAtMs <= QDateTime::currentMSecsSinceEpoch();
    }

} // namespace

PlayOutbox::PlayOutbox(
    DatabaseManager *database, SourceHub *sources, UserItemStateController *itemState, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_sources(sources)
    , m_itemState(itemState)
{
    m_retry.setInterval(kRetryMs);
    m_retry.start();
    connect(&m_retry, &QTimer::timeout, this, &PlayOutbox::send);
    connect(sources, &SourceHub::sourceAvailable, this, &PlayOutbox::send);
    // A removal has scrubbed the saved copy already.
    connect(sources, &SourceHub::homeOwnersChanged, this, [this](const QSet<QString>& owners) {
        if (std::erase_if(m_entries, [&](const Entry& entry) { return !owners.contains(entry.account); }) > 0)
            save();
    });
    if (m_database) {
        Async::runScoped(
            this, m_database->loadValuesAsync({ PlayOutboxKey }), [this](const QVariantMap& values) { load(values); },
            [](const std::exception_ptr&) {}, "plays to report");
    }
}

void PlayOutbox::begin(const QStringList& itemIds)
{
    m_before.clear();
    if (itemIds.isEmpty())
        return;
    Async::runScoped(
        this, m_sources->fetchSourceItems(itemIds),
        [this](const std::vector<MovieItem>& items) {
            for (const MovieItem& item : items)
                m_before.insert(item.id, stateOf(item));
        },
        [](const std::exception_ptr&) {}, "state before a download");
}

std::vector<PlayOutbox::Entry>::iterator PlayOutbox::entryOf(const QString& itemId)
{
    return std::ranges::find(m_entries, itemId, [](const Entry& entry) { return entry.play.itemId; });
}

void PlayOutbox::add(PastPlay play, quint64 reportId)
{
    const QString account = m_sources->ownerOf(play.itemId);
    if (account.isEmpty() || !play.deviceAtMs
        || (!play.played && !normalizedResumeTicks(play.positionTicks, play.runtimeTicks)))
        return;
    if (!play.known.resumeTicks)
        play.known = m_before.value(play.itemId);
    if (const auto earlier = entryOf(play.itemId); earlier != m_entries.end()) {
        if (!play.known.resumeTicks)
            play.known = earlier->play.known;
        m_entries.erase(earlier);
    }
    m_entries.push_back({ account, play, reportId });
    save();
}

void PlayOutbox::remove(const QString& itemId)
{
    if (const auto entry = entryOf(itemId); entry != m_entries.end()) {
        m_entries.erase(entry);
        save();
    }
}

void PlayOutbox::setHeld(bool held)
{
    if (std::exchange(m_held, held) && !held)
        send();
}

void PlayOutbox::load(const QVariantMap& values)
{
    // Empty when the read failed: this session then leaves the saved plays alone.
    if (values.isEmpty())
        return;
    m_loaded = true;
    const auto saved = QJsonDocument::fromJson(values.value(PlayOutboxKey).toString().toUtf8()).object();
    std::vector<Entry> entries;
    for (auto account = saved.begin(); account != saved.end(); ++account) {
        for (const auto& value : account.value().toArray()) {
            const auto row = value.toObject();
            const auto known = row.value(QStringLiteral("known")).toArray();
            const PastPlay play { SourceHub::scoped(account.key(), row.value(QStringLiteral("itemId")).toString()),
                row.value(QStringLiteral("deviceAt")).toInteger(),
                row.value(QStringLiteral("positionTicks")).toInteger(),
                row.value(QStringLiteral("runtimeTicks")).toInteger(), row.value(QStringLiteral("played")).toBool(),
                { known[0].isBool() ? std::optional(known[0].toBool()) : std::nullopt,
                    known[1].isDouble() ? std::optional(known[1].toInteger()) : std::nullopt, known[2].toString(),
                    known[3].toBool() } };
            // What was played since the start is newer.
            if (!play.itemId.isEmpty() && entryOf(play.itemId) == m_entries.end())
                entries.push_back({ account.key(), play });
        }
    }
    const bool changed = !m_entries.empty();
    m_entries.insert(m_entries.begin(), entries.begin(), entries.end());
    if (changed)
        save();
    else
        prune();
    send();
}

void PlayOutbox::prune()
{
    const qint64 oldest = QDateTime::currentMSecsSinceEpoch() - kKeptMs;
    std::erase_if(m_entries,
        [&](const Entry& entry) { return entry.play.deviceAtMs >= kEarliestMs && entry.play.deviceAtMs < oldest; });
    while (m_entries.size() > kMaximumPlays) {
        m_entries.erase(
            std::ranges::min_element(m_entries, {}, [](const Entry& entry) { return entry.play.deviceAtMs; }));
    }
}

void PlayOutbox::save()
{
    prune();
    if (!m_loaded)
        return;
    QHash<QString, QJsonArray> plays;
    for (const Entry& entry : m_entries) {
        const auto& known = entry.play.known;
        plays[entry.account].append(QJsonObject { { QStringLiteral("itemId"), SourceHub::rawId(entry.play.itemId) },
            { QStringLiteral("deviceAt"), entry.play.deviceAtMs },
            { QStringLiteral("positionTicks"), entry.play.positionTicks },
            { QStringLiteral("runtimeTicks"), entry.play.runtimeTicks },
            { QStringLiteral("played"), entry.play.played },
            { QStringLiteral("known"),
                QJsonArray { known.played ? QJsonValue(*known.played) : QJsonValue(),
                    known.resumeTicks ? QJsonValue(*known.resumeTicks) : QJsonValue(), known.datePlayed,
                    known.stopped } } });
    }
    // By account, so that DatabaseManager can take an account's plays out as it
    // commits its removal.
    QJsonObject accounts;
    for (auto account = plays.cbegin(); account != plays.cend(); ++account)
        accounts.insert(account.key(), account.value());
    m_database->saveSetting(PlayOutboxKey, QString::fromUtf8(QJsonDocument(accounts).toJson(QJsonDocument::Compact)));
}

void PlayOutbox::send()
{
    // A source that answers again meanwhile may have been passed over.
    m_sendAgain = m_sending;
    if (m_held || std::exchange(m_sending, true))
        return;
    prune();
    const auto done = [this] {
        m_sending = false;
        if (m_sendAgain)
            send();
    };
    Async::runScoped(this, sendAll(), done, [done](const std::exception_ptr&) { done(); }, "plays to report");
}

QCoro::Task<void> PlayOutbox::sendAll()
{
    const QPointer<PlayOutbox> guard(this);
    const auto entries = m_entries;
    QSet<QString> away;
    for (const auto& [account, play, reportId] : entries) {
        const Provider *source = m_sources->source(account);
        if (!source || !source->ready() || !m_sources->accountEnabled(account) || m_sources->signInExpired(account)
            || away.contains(account))
            continue;
        try {
            co_await tell(play);
        } catch (const std::exception& error) {
            if (!guard)
                co_return;
            const QString detail = QString::fromUtf8(error.what());
            if (!UserErrorFormatter::mayPass(detail))
                settle(play);
            // One item's own trouble does not hold up the rest.
            else if (UserErrorFormatter::classify(detail) != UserErrorFormatter::Family::Other)
                away.insert(account);
        }
        if (!guard)
            co_return;
    }
}

QCoro::Task<void> PlayOutbox::tell(PastPlay play)
{
    if (!mayTell(play))
        co_return;
    const QPointer<PlayOutbox> guard(this);
    const QStringList ids { play.itemId };
    const auto held = co_await m_sources->fetchSourceItems(ids);
    if (!guard || !mayTell(play))
        co_return;
    if (!held.empty() && leadsOver(play, held.front())) {
        const QFuture<void> told = m_itemState->writePlay(play);
        co_await qCoro(told).waitForFinished();
        if (told.isCanceled())
            co_return;
    }
    if (guard)
        settle(play);
}

bool PlayOutbox::mayTell(const PastPlay& play) const
{
    return !m_held && m_itemState->mayWritePlay(play.itemId) && std::ranges::any_of(m_entries, [&](const Entry& entry) {
        return entry.play.itemId == play.itemId && entry.play.deviceAtMs == play.deviceAtMs;
    });
}

bool PlayOutbox::leadsOver(const PastPlay& play, const MovieItem& item) const
{
    const auto held = stateOf(item);
    const qint64 position = *held.resumeTicks;
    const auto& known = play.known;
    if (play.played ? item.played : isSamePosition(position, play.positionTicks))
        return false;
    // Played since, here or elsewhere. A mark or a cleared position leaves the date.
    if (!held.datePlayed.isEmpty() && held.datePlayed != known.datePlayed) {
        const auto at = QDateTime::fromString(held.datePlayed, Qt::ISODateWithMs);
        // The server's clock is known by the whole second, rounded down.
        const qint64 played = play.deviceAtMs + m_sources->serverClockOffset(m_sources->ownerOf(play.itemId)) + 1000;
        return timeKnown(play) && at.isValid() && at.toMSecsSinceEpoch() < played;
    }
    if (!known.resumeTicks)
        return position == 0 && !item.played;
    // Its own reports count as known: the last one, after which `played` is not
    // known, one somewhat older, or the stop, which clears the position in the credits.
    return known.played.value_or(item.played) == item.played
        && (isSamePosition(position, *known.resumeTicks)
            || (known.stopped && (position == 0 || isSamePosition(position, play.positionTicks)))
            || (!known.played && position > 0 && position < *known.resumeTicks
                && *known.resumeTicks - position <= kLateTicks));
}

void PlayOutbox::settle(const PastPlay& play)
{
    const auto entry = entryOf(play.itemId);
    if (entry == m_entries.end() || entry->play.deviceAtMs != play.deviceAtMs)
        return;
    const quint64 reportId = entry->reportId;
    m_entries.erase(entry);
    save();
    emit settled(play.itemId, reportId);
}

} // namespace Spool
