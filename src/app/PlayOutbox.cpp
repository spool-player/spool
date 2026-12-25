#include "PlayOutbox.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../provider/SourceHub.h"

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
    constexpr int kRetryMs = 60'000;
    constexpr int kLongestRetryMs = 3'600'000;

    // A play whose time cannot be right counts as older than anything its
    // source holds.
    bool timeKnown(const PastPlay& play)
    {
        return play.deviceAtMs >= kEarliestMs && play.deviceAtMs <= QDateTime::currentMSecsSinceEpoch();
    }

} // namespace

PlayOutbox::PlayOutbox(DatabaseManager *database, SourceHub *sources, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_sources(sources)
{
    m_retry.setSingleShot(true);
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

void PlayOutbox::add(const PastPlay& play, quint64 reportId)
{
    const QString account = m_sources->ownerOf(play.itemId);
    if (account.isEmpty()
        || (!play.played.value_or(false) && !normalizedResumeTicks(play.positionTicks, play.runtimeTicks)))
        return;
    std::erase_if(m_entries, [&](const Entry& entry) { return entry.play.itemId == play.itemId; });
    m_entries.push_back({ account, play, reportId });
    save();
    scheduleRetry();
}

void PlayOutbox::remove(const QString& itemId)
{
    if (std::erase_if(m_entries, [&](const Entry& entry) { return entry.play.itemId == itemId; }) > 0)
        save();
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
            const PastPlay play { SourceHub::scoped(account.key(), row.value(QStringLiteral("itemId")).toString()),
                row.value(QStringLiteral("deviceAt")).toInteger(),
                row.value(QStringLiteral("positionTicks")).toInteger(),
                row.value(QStringLiteral("runtimeTicks")).toInteger(), row.value(QStringLiteral("played")).toBool() };
            // What was played since the start is newer.
            const bool replaced
                = std::ranges::any_of(m_entries, [&](const Entry& entry) { return entry.play.itemId == play.itemId; });
            if (!play.itemId.isEmpty() && !replaced)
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
        plays[entry.account].append(QJsonObject { { QStringLiteral("itemId"), SourceHub::rawId(entry.play.itemId) },
            { QStringLiteral("deviceAt"), entry.play.deviceAtMs },
            { QStringLiteral("positionTicks"), entry.play.positionTicks },
            { QStringLiteral("runtimeTicks"), entry.play.runtimeTicks },
            { QStringLiteral("played"), entry.play.played.value_or(false) } });
    }
    // By account, so that DatabaseManager can take an account's plays out as it
    // commits its removal.
    QJsonObject accounts;
    for (auto account = plays.cbegin(); account != plays.cend(); ++account)
        accounts.insert(account.key(), account.value());
    m_database->saveSetting(PlayOutboxKey, QString::fromUtf8(QJsonDocument(accounts).toJson(QJsonDocument::Compact)));
}

void PlayOutbox::scheduleRetry()
{
    if (!m_retry.isActive())
        m_retry.start(std::min(kRetryMs << m_failures, kLongestRetryMs));
}

void PlayOutbox::send()
{
    if (m_held)
        return;
    QSet<QString> accounts;
    for (const Entry& entry : m_entries)
        accounts.insert(entry.account);
    for (const QString& account : std::as_const(accounts)) {
        const Provider *source = m_sources->source(account);
        if (!source || !source->ready() || !m_sources->accountEnabled(account) || m_sending.contains(account))
            continue;
        m_sending.insert(account);
        const auto done = [this, account] {
            m_sending.remove(account);
            // A play that came meanwhile waits like one that failed.
            if (std::ranges::none_of(m_entries, [&](const Entry& entry) { return entry.account == account; })) {
                m_failures = 0;
                return;
            }
            scheduleRetry();
            m_failures = std::min(m_failures + 1, 6);
        };
        Async::runScoped(this, sendTo(account), done, [done](const std::exception_ptr&) { done(); }, "plays to report");
    }
}

QCoro::Task<void> PlayOutbox::sendTo(QString account)
{
    const QPointer<PlayOutbox> guard(this);
    // In doubt about its time, a play goes the way that looks first.
    std::vector<PastPlay> single;
    std::vector<PastPlay> batched;
    for (const Entry& entry : m_entries) {
        if (entry.account == account)
            (timeKnown(entry.play) ? batched : single).push_back(entry.play);
    }
    for (size_t next = 0; next < batched.size();) {
        const size_t end = std::min(next + size_t(UserItemStateSink::MaximumPastPlays), batched.size());
        std::vector<PastPlay> plays(batched.begin() + qsizetype(next), batched.begin() + qsizetype(end));
        for (PastPlay& play : plays)
            play.itemId = SourceHub::rawId(play.itemId);
        Provider *source = m_sources->source(account);
        if (!source || !source->itemState())
            throw std::runtime_error("source_unavailable");
        bool supported = true;
        try {
            co_await source->itemState()->recordPastPlays(std::move(plays));
        } catch (const std::exception& error) {
            supported = QByteArray(error.what()) != "unsupported_operation";
            if (supported)
                throw;
        }
        if (!guard)
            co_return;
        if (!supported) {
            single.insert(single.end(), batched.begin() + qsizetype(next), batched.end());
            break;
        }
        // Applied, superseded or rejected: none of them is sent again.
        for (; next < end; ++next) {
            settle(batched[next]);
            if (!guard)
                co_return;
        }
    }
    for (const PastPlay& play : single) {
        try {
            co_await tellUnlessNewer(account, play);
        } catch (const std::exception& error) {
            if (!guard)
                co_return;
            const QString detail = QString::fromUtf8(error.what());
            if (UserErrorFormatter::mayPass(detail)) {
                // One item's own trouble does not hold up the rest.
                if (UserErrorFormatter::classify(detail) == UserErrorFormatter::Family::Other)
                    continue;
                throw;
            }
        }
        if (!guard)
            co_return;
        settle(play);
        if (!guard)
            co_return;
    }
}

QCoro::Task<void> PlayOutbox::tellUnlessNewer(QString account, PastPlay play)
{
    const QPointer<PlayOutbox> guard(this);
    SourceHub *sources = m_sources;
    const QStringList ids { play.itemId };
    const auto items = co_await sources->fetchSourceItems(ids);
    // Something newer may have come from here as well.
    if (!guard || items.empty() || !holds(play))
        co_return;
    if (const QString& datePlayed = items.front().datePlayed; !datePlayed.isEmpty()) {
        const auto held = QDateTime::fromString(datePlayed, Qt::ISODateWithMs);
        const qint64 at = play.deviceAtMs + sources->serverClockOffset(account).value_or(0);
        if (!timeKnown(play) || !held.isValid() || held.toMSecsSinceEpoch() >= at)
            co_return;
    }
    if (play.played.value_or(false))
        co_await sources->setItemPlayed(play.itemId, true);
    else
        co_await sources->setItemPlaybackPosition(play.itemId, play.positionTicks);
}

bool PlayOutbox::holds(const PastPlay& play) const
{
    return std::ranges::any_of(m_entries, [&](const Entry& entry) {
        return entry.play.itemId == play.itemId && entry.play.deviceAtMs == play.deviceAtMs;
    });
}

void PlayOutbox::settle(const PastPlay& play)
{
    const auto entry = std::ranges::find_if(m_entries, [&](const Entry& candidate) {
        return candidate.play.itemId == play.itemId && candidate.play.deviceAtMs == play.deviceAtMs;
    });
    if (entry == m_entries.end())
        return;
    const quint64 reportId = entry->reportId;
    m_entries.erase(entry);
    save();
    emit settled(play.itemId, reportId);
}

} // namespace Spool
