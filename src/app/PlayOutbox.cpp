#include "PlayOutbox.h"

#include "../cache/DatabaseManager.h"
#include "../common/AsyncTask.h"
#include "../common/FileLock.h"
#include "../common/UserErrorFormatter.h"
#include "../player/PlaybackReporter.h"
#include "../provider/SourceHub.h"
#include "UserItemStateController.h"

#include <QCoroFuture>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QScopeGuard>
#include <QThread>

#include <algorithm>
#include <utility>

namespace Spool {

namespace {

    constexpr size_t kMaximumPlays = 500;
    constexpr qint64 kKeptMs = qint64(30) * 24 * 60 * 60 * 1000;
    // The start of 2026. A clock that says less was never set.
    constexpr qint64 kEarliestMs = 1'767'225'600'000;
    constexpr int kRetryMs = 15 * 60 * 1000;
    constexpr int kRetryAfterFailureMs = 10'000;
    constexpr QLatin1StringView kMarkFilesLock("/marking.lock");

    bool offline(const std::exception& error)
    {
        using Family = UserErrorFormatter::Family;
        const auto family = UserErrorFormatter::classify(QString::fromUtf8(error.what()));
        return family == Family::Timeout || family == Family::Unreachable
            || QByteArrayView(error.what()).startsWith("http_5");
    }

    // How far a source's position may lag behind the last one it was told.
    constexpr qint64 kLateTicks = 90 * qint64(10'000'000);

    // A mark is a row of its own. Only plays have an itemId.
    using Mark = PlayOutbox::Mark;
    QString idField(Mark mark)
    {
        return mark == Mark::Favorite ? QStringLiteral("favoriteId")
            : mark == Mark::Played    ? QStringLiteral("playedId")
                                      : QStringLiteral("itemId");
    }

    Mark markOf(const QJsonObject& row)
    {
        return row.contains(QStringLiteral("favoriteId")) ? Mark::Favorite
            : row.contains(QStringLiteral("playedId"))    ? Mark::Played
                                                          : Mark::None;
    }

    UserState marked(Mark mark, bool value)
    {
        return mark == Mark::Favorite ? UserState { .favorite = value } : UserState { .played = value };
    }

    PastPlay::Known savedPlace(const QJsonObject& row)
    {
        const auto known = row.value(QStringLiteral("known")).toArray();
        return { known[0].isBool() ? std::optional(known[0].toBool()) : std::nullopt,
            known[1].isDouble() ? std::optional(known[1].toInteger()) : std::nullopt, known[2].toString(),
            known[3].toBool(), known[4].toInteger(), known[5].toInteger() };
    }

    PastPlay::Known stateOf(const MovieItem& item)
    {
        return { item.played, placeOf(item), item.datePlayed };
    }

} // namespace

PlayOutbox::PlayOutbox(
    DatabaseManager *database, SourceHub *sources, UserItemStateController *itemState, QObject *parent)
    : QObject(parent)
    , m_database(database)
    , m_sources(sources)
    , m_itemState(itemState)
    , m_wallNow(QDateTime::currentMSecsSinceEpoch)
{
    // Only recovered checkpoints. Current plays and edits already reach every
    // copy through the ledger. The outbox itself reads the unmodified source.
    sources->itemStates()->setPendingResume([box = QPointer(this)](MovieItem& item) {
        if (!box || box->m_entries.empty())
            return false;
        const auto entry = box->entryOf(item.id);
        if (entry == box->m_entries.end() || !entry->checkpoint || entry->reportId
            || box->m_sources->ownerOf(item.id) != entry->account
            || !box->leadsOver(*entry, item, box->m_sources->serverClockOffset(entry->account)))
            return false;
        item.resumeTicks = entry->play.positionTicks;
        return true;
    });
    m_retry.start(kRetryMs);
    connect(&m_retry, &QTimer::timeout, this, &PlayOutbox::send);
    connect(sources, &SourceHub::networkRestored, this, &PlayOutbox::send);
    connect(sources, &SourceHub::sourceAvailable, this, [this](const QString& account) {
        if (const auto pause = m_pauses.find(account); pause != m_pauses.end()) {
            pause->ms = 0;
            pause->until = std::min(pause->until, m_now() + kRetryAfterFailureMs);
        }
        send();
    });
    connect(sources, &SourceHub::catalogueRead, this, [this](const QString& account) {
        if (!m_sending && std::ranges::find(m_entries, account, &Entry::account) != m_entries.end())
            send();
    });
    // Its plays went with the account, and are not told any more.
    connect(sources, &SourceHub::accountRemoved, this, [this](const QString& id) {
        m_pauses.remove(id);
        const auto removed = [&](const Entry& entry) { return entry.account == id; };
        std::erase_if(m_entries, removed);
        std::erase_if(m_saved, removed);
    });
    if (m_database) {
        if (m_itemState)
            m_itemState->setOutbox(this);
        Async::runScoped(
            this, m_database->loadValuesAsync({ PlayOutboxKey }), [this](const QVariantMap& values) { load(values); },
            [](const std::exception_ptr&) {}, "plays to report");
    }
}

void PlayOutbox::begin(const QStringList& itemIds)
{
    m_before.clear();
    if (itemIds.isEmpty() || m_sources->offline())
        return;
    Async::runScoped(
        this, m_sources->glanceAtItems(itemIds),
        [this](const std::vector<MovieItem>& items) {
            for (const MovieItem& item : items)
                m_before.insert(item.id, stateOf(item));
        },
        [](const std::exception_ptr&) {}, "state before a download");
}

std::vector<PlayOutbox::Entry>::iterator PlayOutbox::entryOf(const QString& itemId, Mark mark)
{
    return std::ranges::find_if(
        m_entries, [&](const Entry& entry) { return entry.mark == mark && entry.play.itemId == itemId; });
}

bool PlayOutbox::disconnected(const QString& account) const
{
    return !m_sources->source(account);
}

bool PlayOutbox::hasMark(const QString& itemId) const
{
    return std::ranges::any_of(
        m_entries, [&](const Entry& entry) { return entry.mark != Mark::None && entry.play.itemId == itemId; });
}

std::shared_ptr<FileLock> PlayOutbox::lockMark(const QString& itemId)
{
    // Multiple presses in this window already go in order.
    if (auto held = m_markLocks.value(itemId).lock())
        return held;
    // Startup must not unlink the file between opening it and taking the lock.
    FileLock files(m_database->stateDirectory() + kMarkFilesLock);
    if (files.take() == FileLock::State::Busy)
        return {};
    auto lock = std::make_shared<FileLock>(lockPath(itemId, true));
    if (lock->take() == FileLock::State::Busy)
        return {};
    m_markLocks.removeIf([](const auto& entry) { return entry.value().expired(); });
    m_markLocks.insert(itemId, lock);
    return lock;
}

void PlayOutbox::saveMark(const QString& itemId, Mark mark, bool value, qint64 at)
{
    const QString account = m_sources->ownerOf(itemId);
    if (account.isEmpty())
        return;
    if (const auto old = entryOf(itemId, mark); old != m_entries.end()) {
        if (old->play.deviceAtMs == at && old->value == value) {
            save();
            return;
        }
        m_entries.erase(old);
    }
    m_entries.push_back({ account, { itemId, at }, 0, false, 0, mark, value });
    save();
}

void PlayOutbox::keepMark(const QString& itemId, Mark mark, bool value, qint64 at)
{
    const QString account = m_sources->ownerOf(itemId);
    if (account.isEmpty())
        return;
    if (mark == Mark::Played) {
        if (const auto old = entryOf(itemId); old != m_entries.end())
            m_entries.erase(old);
    }
    saveMark(itemId, mark, value, at);
    m_passedOver.remove(itemId); // Its write has just failed, and gets a pause.
    if (!disconnected(account) && m_retry.remainingTime() > kRetryAfterFailureMs)
        m_retry.start(kRetryAfterFailureMs);
    m_itemState->keep(itemId, marked(mark, value));
    emit markDeferred();
}

void PlayOutbox::clearMark(const QString& itemId, Mark mark)
{
    if (const auto old = entryOf(itemId, mark); old != m_entries.end()) {
        m_entries.erase(old);
        save();
        // The next window must read the acknowledgement before taking its turn.
        if (m_lastSave.isValid())
            m_lastSave.then(this, [lock = m_markLocks.value(itemId).lock()](bool) { });
    }
}

QString PlayOutbox::lockPath(const QString& itemId, bool mark) const
{
    const auto name = QCryptographicHash::hash(itemId.toUtf8(), QCryptographicHash::Sha256).toHex();
    return m_database->stateDirectory() + (mark ? QStringLiteral("/marking-") : QStringLiteral("/playing-"))
        + QString::fromLatin1(name);
}

void PlayOutbox::add(PastPlay play, quint64 reportId, bool checkpoint)
{
    const QString account = m_sources->ownerOf(play.itemId);
    if (account.isEmpty() || !play.deviceAtMs)
        return;
    if (!play.played && !normalizedResumeTicks(play.positionTicks, play.runtimeTicks)) {
        // Back at the start: where this play was before no longer counts.
        if (const auto earlier = entryOf(play.itemId);
            earlier != m_entries.end() && earlier->checkpoint && play.positionTicks < earlier->play.positionTicks)
            remove(play.itemId);
        return;
    }
    if (checkpoint && m_database && m_playing != play.itemId) {
        auto lock = std::make_shared<FileLock>(lockPath(play.itemId));
        if (lock->take() == FileLock::State::Busy)
            return;
        m_playLock = std::move(lock);
        m_playing = play.itemId;
    }
    if (const auto mark = entryOf(play.itemId, Mark::Played); mark != m_entries.end()) {
        if (mark->play.deviceAtMs > play.deviceAtMs)
            return;
        m_entries.erase(mark);
    }
    if (!play.known.resumeTicks)
        play.known = m_before.value(play.itemId);
    if (const auto earlier = entryOf(play.itemId); earlier != m_entries.end()) {
        if (!play.known.resumeTicks)
            play.known = earlier->play.known;
        m_entries.erase(earlier);
    }
    if (play.played && play.known.stopped && play.known.stopAcceptedAtMs)
        play.known.stopServerSecond = (play.known.stopAcceptedAtMs + m_sources->serverClockOffset(account)) / 1000;
    m_entries.push_back({ account, play, reportId, checkpoint });
    prune();
    save();
}

void PlayOutbox::remove(const QString& itemId)
{
    if (const auto entry = entryOf(itemId); entry != m_entries.end()) {
        m_entries.erase(entry);
        save();
    }
}

void PlayOutbox::lookAgain()
{
    bool waits = false;
    m_passedOver.removeIf([&](const QString& itemId) {
        if (!m_itemState->mayWritePlay(itemId))
            return false;
        waits |= std::ranges::any_of(m_entries, [&](const Entry& entry) { return entry.play.itemId == itemId; });
        return true;
    });
    if (waits)
        send();
}

void PlayOutbox::setHeld(bool held)
{
    if (!held) {
        m_playing.clear();
        m_playLock.reset();
    }
    if (std::exchange(m_held, held) && !held)
        send();
}

void PlayOutbox::finishSaving()
{
    if (!m_lastSaveLimit)
        m_lastSaveLimit = QDeadlineTimer(1000);
    while (!m_lastSave.isFinished() && !m_lastSaveLimit->hasExpired())
        QThread::msleep(5);
}

void PlayOutbox::load(const QVariantMap& values)
{
    // Empty when the read failed: this session then leaves the saved plays alone.
    if (values.isEmpty())
        return;
    m_loaded = true;
    // One is left for each title streamed before. A window that takes its lock
    // at this very moment could lose it, and at worst its play is told early.
    const QDir state(m_database->stateDirectory());
    for (const QString& name : state.entryList({ QStringLiteral("playing-*") }, QDir::Files)) {
        const QString path = state.filePath(name);
        if (FileLock(path).take() != FileLock::State::Busy)
            QFile::remove(path);
    }
    // Keep the check and removal together, one title at a time.
    for (const QString& name : state.entryList({ QStringLiteral("marking-*") }, QDir::Files)) {
        FileLock files(m_database->stateDirectory() + kMarkFilesLock);
        if (files.take() != FileLock::State::Mine)
            continue;
        FileLock mark(state.filePath(name));
        if (mark.take() == FileLock::State::Mine)
            mark.remove();
    }
    const auto saved = QJsonDocument::fromJson(values.value(PlayOutboxKey).toString().toUtf8()).object();
    std::vector<Entry> entries;
    for (auto account = saved.begin(); account != saved.end(); ++account) {
        for (const auto& value : account.value().toArray()) {
            const auto row = value.toObject();
            const Mark mark = markOf(row);
            const PastPlay play { SourceHub::scoped(account.key(), row.value(idField(mark)).toString()),
                row.value(QStringLiteral("deviceAt")).toInteger(),
                row.value(QStringLiteral("positionTicks")).toInteger(),
                row.value(QStringLiteral("runtimeTicks")).toInteger(), row.value(QStringLiteral("played")).toBool(),
                savedPlace(row), row.value(QStringLiteral("startReported")).toBool(),
                row.value(QStringLiteral("song")).toBool() };
            if (play.itemId.isEmpty())
                continue;
            const bool checkpoint = row.value(QStringLiteral("checkpoint")).toBool();
            if (checkpoint && FileLock(lockPath(play.itemId)).take() == FileLock::State::Busy)
                continue;
            m_saved.push_back(
                { account.key(), play, 0, checkpoint, row.value(QStringLiteral("futureSince")).toInteger(), mark,
                    row.value(QStringLiteral("value")).toBool() });
            // What was played since the start is newer.
            if (entryOf(play.itemId, mark) == m_entries.end())
                entries.push_back(m_saved.back());
        }
    }
    // Spool can end before a source answers a mark, which counts more than an earlier play.
    const auto overruled = std::erase_if(entries, [this](const Entry& play) {
        return play.mark == Mark::None && std::ranges::any_of(m_saved, [&](const Entry& mark) {
            return mark.mark == Mark::Played && mark.play.itemId == play.play.itemId
                && mark.play.deviceAtMs > play.play.deviceAtMs;
        });
    });
    const bool changed = !m_entries.empty() || overruled;
    m_entries.insert(m_entries.begin(), entries.begin(), entries.end());
    if (prune() || changed)
        save();
    for (const auto& entry : entries) {
        if (entry.mark != Mark::None && m_itemState && m_sources->ownerOf(entry.play.itemId) == entry.account
            && entryOf(entry.play.itemId, entry.mark) != m_entries.end())
            m_itemState->keep(entry.play.itemId, marked(entry.mark, entry.value));
    }
    send();
}

bool PlayOutbox::prune()
{
    const auto before = m_entries.size();
    const qint64 now = m_wallNow();
    bool changed = false;
    // The clock can start behind and catch up later. Count the wait from
    // the first sighting, even across restarts, only while still ahead.
    for (auto& entry : m_entries) {
        if (entry.play.deviceAtMs > now && !entry.futureSince) {
            entry.futureSince = now;
            changed = true;
        }
    }
    const auto ageFrom
        = [now](const Entry& entry) { return entry.play.deviceAtMs > now ? entry.futureSince : entry.play.deviceAtMs; };
    std::erase_if(m_entries, [&](const Entry& entry) {
        return (entry.play.deviceAtMs > now || entry.play.deviceAtMs >= kEarliestMs) && ageFrom(entry) < now - kKeptMs;
    });
    // Songs go first: a film has a place to lose.
    while (m_entries.size() > kMaximumPlays)
        m_entries.erase(std::ranges::min_element(
            m_entries, {}, [&](const Entry& entry) { return std::pair(!entry.play.song, ageFrom(entry)); }));
    return changed || before != m_entries.size();
}

void PlayOutbox::save()
{
    if (!m_loaded)
        return;
    const auto without = [](std::vector<Entry> entries, const std::vector<Entry>& others) {
        std::erase_if(entries, [&](const Entry& entry) {
            return std::ranges::any_of(others, [&](const Entry& other) {
                return entry.mark == other.mark && entry.value == other.value && entry.checkpoint == other.checkpoint
                    && entry.play == other.play;
            });
        });
        return entries;
    };
    // Stamp an existing row in place. Another window may already have settled it.
    std::vector<Entry> deferred;
    for (const auto& entry : m_entries) {
        if (entry.futureSince && std::ranges::any_of(m_saved, [&](const Entry& saved) {
                return !saved.futureSince && entry.mark == saved.mark && entry.play == saved.play;
            }))
            deferred.push_back(entry);
    }
    // Only what changed here: another window saves plays of its own.
    m_lastSave = m_database->updateSetting(PlayOutboxKey,
        [gone = without(m_saved, m_entries), added = without(m_entries, m_saved), deferred = std::move(deferred)](
            const QString& saved) {
            // By account, so that DatabaseManager can take an account's plays
            // out as it commits its removal.
            auto accounts = QJsonDocument::fromJson(saved.toUtf8()).object();
            enum class Change { Remove, Add, Defer };
            const auto change = [&](const Entry& entry, Change action) {
                const auto& play = entry.play;
                const QString id = SourceHub::rawId(play.itemId);
                auto rows = accounts.value(entry.account).toArray();
                const auto field = idField(entry.mark);
                const auto held
                    = std::ranges::find(rows, id, [&](const QJsonValue& row) { return row[field].toString(); });
                if (action == Change::Defer) {
                    if (held == rows.end())
                        return;
                    auto row = (*held).toObject();
                    if (row.value(QStringLiteral("deviceAt")).toInteger() != play.deviceAtMs
                        || row.value(QStringLiteral("futureSince")).toInteger())
                        return;
                    row.insert(QStringLiteral("futureSince"), entry.futureSince);
                    *held = row;
                } else if (held != rows.end()) {
                    // The newer play of an item stays, whichever window saved it.
                    const auto at = (*held).toObject().value(QStringLiteral("deviceAt")).toInteger();
                    if (action == Change::Add ? at > play.deviceAtMs : at != play.deviceAtMs)
                        return;
                    if (action == Change::Remove && entry.mark != Mark::None
                        && (*held).toObject().value(QStringLiteral("value")).toBool() != entry.value)
                        return;
                    rows.erase(held);
                }
                const QJsonArray known { play.known.played ? QJsonValue(*play.known.played) : QJsonValue(),
                    play.known.resumeTicks ? QJsonValue(*play.known.resumeTicks) : QJsonValue(), play.known.datePlayed,
                    play.known.stopped, play.known.stopAcceptedAtMs, play.known.stopServerSecond };
                if (action == Change::Add && entry.mark != Mark::None)
                    rows.append(QJsonObject { { field, id }, { QStringLiteral("deviceAt"), play.deviceAtMs },
                        { QStringLiteral("futureSince"), entry.futureSince }, { QStringLiteral("value"), entry.value },
                        { QStringLiteral("known"), known } });
                else if (action == Change::Add)
                    rows.append(QJsonObject { { QStringLiteral("itemId"), id },
                        { QStringLiteral("deviceAt"), play.deviceAtMs },
                        { QStringLiteral("futureSince"), entry.futureSince },
                        { QStringLiteral("positionTicks"), play.positionTicks },
                        { QStringLiteral("runtimeTicks"), play.runtimeTicks },
                        { QStringLiteral("played"), play.played }, { QStringLiteral("checkpoint"), entry.checkpoint },
                        { QStringLiteral("startReported"), play.startReported }, { QStringLiteral("song"), play.song },
                        { QStringLiteral("known"), known } });
                accounts.insert(entry.account, rows);
                if (rows.isEmpty())
                    accounts.remove(entry.account);
            };
            for (const Entry& entry : gone)
                change(entry, Change::Remove);
            for (const Entry& entry : added)
                change(entry, Change::Add);
            for (const Entry& entry : deferred)
                change(entry, Change::Defer);
            return QString::fromUtf8(QJsonDocument(accounts).toJson(QJsonDocument::Compact));
        });
    m_saved = m_entries;
}

void PlayOutbox::send()
{
    if (m_retry.interval() != kRetryMs)
        m_retry.start(kRetryMs);
    // A source that answers again meanwhile may have been passed over.
    m_sendAgain = m_sending;
    if (m_held || m_sources->offline() || std::exchange(m_sending, true))
        return;
    if (prune())
        save();
    const auto done = [this] {
        m_sending = false;
        if (m_sendAgain)
            send();
    };
    Async::runScoped(this, sendAll(), done, [done](const std::exception_ptr&) { done(); }, "plays to report");
}

QCoro::Task<void> PlayOutbox::sendAll()
{
    if (m_entries.empty() || !m_loaded)
        co_return;
    // A second window may have loaded the same plays. Check what is still
    // waiting under one sender lock and keep it until our removals are saved.
    FileLock lock(m_database->stateDirectory() + QStringLiteral("/play-outbox.lock"));
    if (lock.take() == FileLock::State::Busy) {
        m_retry.start(3000);
        co_return;
    }
    const QPointer<PlayOutbox> guard(this);
    const auto entries = m_entries;
    const auto prior = m_lastSave;
    const QStringList keys { PlayOutboxKey };
    const auto values = co_await m_database->loadValuesAsync(keys);
    if (!guard || values.isEmpty())
        co_return;
    const auto saved = QJsonDocument::fromJson(values.value(PlayOutboxKey).toString().toUtf8()).object();
    QHash<std::pair<QString, Mark>, qint64> waiting;
    for (auto account = saved.begin(); account != saved.end(); ++account) {
        for (const auto& row : account.value().toArray()) {
            const auto mark = markOf(row.toObject());
            waiting.insert({ SourceHub::scoped(account.key(), row[idField(mark)].toString()), mark },
                row[QStringLiteral("deviceAt")].toInteger());
        }
    }
    // Only a successful save lets us infer another window settled or replaced it.
    const bool committed = !prior.resultCount() || prior.result();
    for (const auto& entry : entries) {
        if (committed && waiting.value({ entry.play.itemId, entry.mark }) != entry.play.deviceAtMs)
            settle(entry.play, entry.mark);
        if (!guard)
            co_return;
    }
    QSet<QString> tried;
    for (const auto& entry : entries) {
        const auto& account = entry.account;
        if (m_held || m_sources->offline())
            break;
        if (tried.contains(account))
            continue;
        tried.insert(account);
        const QPointer<Provider> source = m_sources->source(account);
        if (!source || !source->ready() || !m_sources->accountEnabled(account) || m_sources->signInExpired(account))
            continue;
        if (const auto left = m_pauses.value(account).until - m_now(); left > 0) {
            if (left < m_retry.remainingTime())
                m_retry.start(int(left));
            continue;
        }
        try {
            co_await sendAccount(account, entries, source->capabilities().testFlag(Provider::PastPlays));
        } catch (const std::exception&) {
            if (guard && source && source == m_sources->source(account) && !m_sources->offline())
                postpone(account);
        }
        if (!guard)
            co_return;
    }
    const QFuture<void> savedWrites = m_lastSave;
    co_await qCoro(savedWrites).waitForFinished();
}

QCoro::Task<void> PlayOutbox::sendAccount(const QString& account, const std::vector<Entry>& entries, bool dated)
{
    using Family = UserErrorFormatter::Family;
    const QPointer<PlayOutbox> guard(this);
    const QPointer<Provider> source = m_sources->source(account);
    const auto available = [&] {
        return guard && source && source == m_sources->source(account) && !m_held && !m_sources->offline()
            && m_sources->accountEnabled(account) && !m_sources->signInExpired(account);
    };
    std::vector<PastPlay> plays;
    std::vector<const Entry *> missing;
    int consecutive = 0;
    int unresolved = 0;
    for (const auto& entry : entries) {
        if (entry.account != account)
            continue;
        if (!available())
            co_return;
        if (entry.mark != Mark::None) {
            if (!co_await tellMark(entry))
                ++unresolved;
            continue;
        }
        if (dated && !entry.checkpoint) {
            plays.push_back(entry.play);
            continue;
        }
        // A proxy can refuse every request. Only a successful lookup of
        // another title earns an immediate second look at a missing one.
        const Entry *next = &entry;
        while (next) {
            const auto& current = *next;
            const bool confirming = next != &entry;
            next = nullptr;
            const auto result = co_await check(current);
            if (!available())
                co_return;
            if (result == Read::Skipped)
                break;
            if (result == Read::Missing || result == Read::Forbidden) {
                ++consecutive;
                if (confirming && result == Read::Missing) {
                    --unresolved;
                    settle(current.play);
                    if (!available())
                        co_return;
                } else {
                    if (!confirming)
                        ++unresolved;
                    if (result == Read::Missing)
                        missing.push_back(&current);
                    // Reorder only the live queue. This round uses a snapshot.
                    const auto held = entryOf(current.play.itemId);
                    if (held != m_entries.end() && held->play.deviceAtMs == current.play.deviceAtMs)
                        std::rotate(held, held + 1, m_entries.end());
                }
                break;
            }
            consecutive = 0;
            if (confirming)
                --unresolved;
            if (result == Read::Send)
                plays.push_back(current.play);
            else if (!dated)
                m_pauses.remove(account);
            if (!missing.empty()) {
                next = missing.back();
                missing.pop_back();
            }
        }
        if (consecutive >= 3)
            break;
        if (dated) {
            // Deliver checked plays before a third refusal could stall the
            // whole batch. With no refusals batching stays unchanged.
            if (consecutive == 2 && !plays.empty()) {
                co_await tellDated(account, std::exchange(plays, {}));
            }
            continue;
        }
        for (const auto& play : plays) {
            if (!available())
                co_return;
            if (!mayTell(play))
                continue;
            try {
                co_await tell(account, play);
            } catch (const std::exception& error) {
                if (!available())
                    co_return;
                if (offline(error))
                    throw;
                const auto family = UserErrorFormatter::classify(QString::fromUtf8(error.what()));
                if (!UserErrorFormatter::mayPass(family))
                    settle(play);
                else if (family != Family::Other)
                    co_return;
            }
            if (guard && entryOf(play.itemId) == m_entries.end())
                m_pauses.remove(account);
        }
        plays.clear();
    }
    if (!available())
        co_return;
    if (dated && !plays.empty()) {
        co_await tellDated(account, std::move(plays));
        if (!available())
            co_return;
    }
    if (unresolved)
        postpone(account);
}

QCoro::Task<void> PlayOutbox::tellDated(const QString& account, std::vector<PastPlay> plays)
{
    const QPointer<PlayOutbox> guard(this);
    const QPointer<Provider> source = m_sources->source(account);
    const auto available
        = [&] { return guard && source && source == m_sources->source(account) && !m_sources->offline(); };
    std::ranges::stable_sort(plays, {}, &PastPlay::deviceAtMs);
    // Give the plays behind a timeout the first turn, without filling a
    // short last batch from the one that timed out.
    const auto start = std::ranges::find(plays, m_pauses.value(account).resumeAt, &PastPlay::itemId);
    const auto wrap = std::rotate(plays.begin(), start, plays.end());
    bool told = false, later = false;
    for (auto next = plays.begin(); guard && !later && next != plays.end();) {
        QVariantList rows;
        std::vector<PastPlay> batch;
        while (next != plays.end() && batch.size() < 50 && (next != wrap || batch.empty())) {
            const auto& play = *next++;
            if (!mayTell(play))
                continue;
            QVariantMap row { { QStringLiteral("itemId"), SourceHub::rawId(play.itemId) },
                { QStringLiteral("deviceAt"), play.deviceAtMs },
                { QStringLiteral("positionTicks"), QString::number(play.positionTicks) },
                { QStringLiteral("played"), play.played } };
            if (play.runtimeTicks > 0)
                row.insert(QStringLiteral("runtimeTicks"), QString::number(play.runtimeTicks));
            rows.append(row);
            batch.push_back(play);
            m_itemState->holdPlayWrite(play.itemId, true);
        }
        if (batch.empty())
            break;
        const auto release = qScopeGuard([&] {
            for (const auto& play : batch) {
                if (guard)
                    m_itemState->holdPlayWrite(play.itemId, false);
            }
        });
        const QVariantMap args { { QStringLiteral("plays"), rows } };
        QVariantMap reply;
        try {
            reply = co_await m_sources->call(account, QStringLiteral("pastPlays"), args);
        } catch (const std::exception& error) {
            if (!available())
                co_return;
            if (UserErrorFormatter::classify(QString::fromUtf8(error.what())) == UserErrorFormatter::Family::Timeout)
                m_pauses[account].resumeAt = next != plays.end() ? next->itemId : QString();
            if (offline(error))
                throw;
            continue; // Keep this batch. The next may still succeed.
        }
        if (!available())
            co_return;
        const auto results = reply.value(QStringLiteral("results")).toList();
        if (results.size() < rows.size())
            qWarning() << "pastPlays: received" << results.size() << "results for" << rows.size() << "plays";
        told = true;
        qsizetype index = 0;
        for (const auto& play : batch) {
            if (!guard)
                co_return;
            const auto answer = results.value(index++).toString();
            later |= answer == QLatin1String("later");
            if (answer == QLatin1String("rejected"))
                qWarning() << "play outbox: dropped a past play rejected by the source";
            else if (answer != QLatin1String("applied") && answer != QLatin1String("superseded"))
                continue;
            settle(play);
        }
    }
    if (guard && later)
        throw std::runtime_error("later");
    if (guard && told)
        m_pauses.remove(account);
}

QCoro::Task<PlayOutbox::Read> PlayOutbox::check(const Entry& entry)
{
    const auto& play = entry.play;
    if (!mayTell(play))
        co_return Read::Skipped;
    const QPointer<PlayOutbox> guard(this);
    const QPointer<Provider> source = m_sources->source(entry.account);
    const QStringList ids { play.itemId };
    try {
        const auto quiet = m_asking ? m_asking(entry.account) : nullptr;
        const auto held = co_await m_sources->fetchSourceItems(ids);
        if (!guard || !source || source != m_sources->source(entry.account) || !mayTell(play))
            co_return Read::Skipped;
        if (!held.empty() && leadsOver(entry, held.front(), m_sources->serverClockOffset(entry.account)))
            co_return Read::Send;
        settle(play);
        co_return Read::Settled;
    } catch (const std::exception& error) {
        if (!guard || !source || source != m_sources->source(entry.account) || !mayTell(play))
            co_return Read::Skipped;
        using Family = UserErrorFormatter::Family;
        const auto family = UserErrorFormatter::classify(QString::fromUtf8(error.what()));
        // A generic "unavailable" message can also classify as NotFound.
        // Only an explicit missing HTTP status can confirm a deletion.
        const QByteArrayView code(error.what());
        if (code == "http_404" || code == "http_410")
            co_return Read::Missing;
        if (family == Family::Permission || family == Family::NotFound || family == Family::BadRequest)
            co_return Read::Forbidden;
        if (family == Family::Other && !offline(error))
            co_return Read::Skipped;
        throw;
    }
}

QCoro::Task<void> PlayOutbox::tell(const QString& account, const PastPlay& play)
{
    const QPointer<PlayOutbox> guard(this);
    const QPointer<Provider> source = m_sources->source(account);
    const QFuture<void> told = m_itemState->writePlay(play);
    co_await qCoro(told).waitForFinished();
    QFuture<void>(told).waitForFinished();
    if (told.isCanceled())
        co_return;
    if (guard && source && source == m_sources->source(account) && !m_sources->offline())
        settle(play);
}

// A slow Stop can be dated after the press that waits for it. Reports
// carry no server date, so read it back before letting the mark go.
QCoro::Task<void> PlayOutbox::rememberStop(QString itemId, qint64 ticks)
{
    const auto mark = entryOf(itemId, Mark::Played);
    if (mark == m_entries.end())
        co_return;
    const auto at = mark->play.deviceAtMs;
    const auto latest = m_wallNow() + m_sources->serverClockOffset(mark->account) + 1000;
    const QPointer<PlayOutbox> guard(this);
    try {
        const QStringList ids { itemId };
        const auto held = co_await m_sources->glanceAtItems(ids);
        if (!guard || held.empty())
            co_return;
        const auto& item = held.front();
        const auto date = QDateTime::fromString(item.datePlayed, Qt::ISODateWithMs);
        const auto pending = entryOf(itemId, Mark::Played);
        if (pending != m_entries.end() && pending->play.deviceAtMs == at && date.isValid()
            && date.toMSecsSinceEpoch() <= latest
            && (isSamePosition(item.resumeTicks, ticks)
                || (!item.resumeTicks && !normalizedResumeTicks(ticks, item.runtimeTicks)))) {
            pending->play.known = { item.played, item.resumeTicks, item.datePlayed };
            save();
        }
    } catch (const std::exception&) {
        // A missing date must never cause the Stop itself to be retried.
    }
}

QCoro::Task<bool> PlayOutbox::tellMark(const Entry& entry)
{
    const auto& play = entry.play;
    const QPointer<PlayOutbox> guard(this);
    const QPointer<Provider> source = m_sources->source(entry.account);
    const auto current
        = [&] { return guard && source && source == m_sources->source(entry.account) && mayTell(play, entry.mark); };
    if (!current())
        co_return true;
    // Another window can finish a live edit between the batch read and
    // this mark. Check again under the title lock before sending it.
    const auto lock = lockMark(play.itemId);
    if (!lock)
        co_return true;
    const auto prior = m_lastSave;
    const QStringList keys { PlayOutboxKey };
    const auto values = co_await m_database->loadValuesAsync(keys);
    if (!current() || values.empty())
        co_return true;
    const auto saved = QJsonDocument::fromJson(values.value(PlayOutboxKey).toString().toUtf8()).object();
    auto known = play.known;
    if (!prior.resultCount() || prior.result()) {
        const auto rows = saved.value(entry.account).toArray();
        const auto row = std::ranges::find_if(rows, [&](const QJsonValue& value) {
            return value[idField(entry.mark)].toString() == SourceHub::rawId(play.itemId)
                && value[QStringLiteral("deviceAt")].toInteger() == play.deviceAtMs
                && value[QStringLiteral("value")].toBool() == entry.value;
        });
        if (row == rows.end()) {
            settle(play, entry.mark);
            co_return true;
        }
        // The other window may have learned its Stop's date since we opened.
        known = savedPlace((*row).toObject());
    }
    try {
        // A mark made before the clock was set has no date to compare.
        if (entry.mark == Mark::Played && play.deviceAtMs >= kEarliestMs) {
            const QStringList ids { play.itemId };
            const auto held = co_await m_sources->fetchSourceItems(ids);
            if (!current())
                co_return true;
            if (!held.empty()) {
                const auto at = QDateTime::fromString(held.front().datePlayed, Qt::ISODateWithMs);
                const auto& item = held.front();
                const bool ownStop = item.datePlayed == known.datePlayed && item.resumeTicks == known.resumeTicks
                    && item.played == known.played;
                if (!ownStop && at.isValid()
                    && at.toMSecsSinceEpoch() > play.deviceAtMs + m_sources->serverClockOffset(entry.account)) {
                    settle(play, entry.mark);
                    co_return true;
                }
            }
        }
        // An edit made during the write goes next, as for a dated batch.
        m_itemState->holdPlayWrite(play.itemId, true);
        const auto release = qScopeGuard([&] {
            if (guard)
                m_itemState->holdPlayWrite(play.itemId, false);
        });
        if (entry.mark == Mark::Favorite)
            co_await m_sources->setItemFavorite(play.itemId, entry.value);
        else
            co_await m_sources->setItemPlayed(play.itemId, entry.value);
    } catch (const std::exception& error) {
        if (!current())
            co_return true;
        using Family = UserErrorFormatter::Family;
        const QString detail = QString::fromUtf8(error.what());
        const auto family = UserErrorFormatter::classify(detail);
        if (family == Family::Timeout || family == Family::Unreachable || family == Family::SignIn
            || family == Family::RateLimited || detail == u"http_502" || detail == u"http_503")
            throw;
        // This one waits for the next round. It must not hold up the others.
        if (UserErrorFormatter::mayPass(family))
            co_return false;
        emit markRefused(detail);
    }
    if (current())
        settle(play, entry.mark);
    co_return true;
}

bool PlayOutbox::mayTell(const PastPlay& play, Mark mark)
{
    if (m_held || m_sources->offline() || play.deviceAtMs > m_wallNow()
        || std::ranges::none_of(m_entries, [&](const Entry& entry) {
               return entry.mark == mark && entry.play.itemId == play.itemId && entry.play.deviceAtMs == play.deviceAtMs
                   && (!entry.checkpoint || FileLock(lockPath(play.itemId)).take() != FileLock::State::Busy);
           }))
        return false;
    if (m_itemState->mayWritePlay(play.itemId))
        return true;
    m_passedOver.insert(play.itemId);
    return false;
}

QCoro::Task<PlaybackPlace> PlayOutbox::checkPlace(PastPlay play, bool newPause)
{
    const QPointer<PlayOutbox> guard(this);
    const QString account = m_sources->ownerOf(play.itemId);
    // A replacement source can have a different clock, or none yet.
    const QPointer<Provider> source = m_sources->source(account);
    const auto offset = m_sources->serverClockOffset(account);
    const QStringList ids { play.itemId };
    const auto held = co_await m_sources->glanceAtItems(ids, true);
    if (!guard)
        co_return PlaybackPlace {};
    // A missing title need not interrupt an existing session. On a new
    // account there is no place we can safely replace yet.
    if (held.empty())
        co_return PlaybackPlace { play.known, newPause || play.startReported || play.known.resumeTicks.has_value() };
    const auto& item = held.front();
    // A stop in the credits is a place too. The watched mark follows it.
    play.played = false;
    // Some sources only keep the stop, others already have our pause.
    // A session at that very place still needs its heartbeat and stop.
    // A source can date the report but discard a place in the first tenth.
    // Once it has kept that place, a return to zero is a change elsewhere.
    const auto known = play.known.resumeTicks.value_or(0);
    const bool early = !item.played && !item.resumeTicks && play.positionTicks <= play.runtimeTicks / 10
        && (!known || !isSamePosition(known, play.positionTicks));
    // During a pause we know the order even without a date. A change
    // from the place we read or reported can also be a rewind.
    const bool changed
        = item.datePlayed.isEmpty() && play.known.resumeTicks && !isSamePosition(item.resumeTicks, known);
    if (newPause || early
        || (isSamePosition(placeOf(item), play.positionTicks) && (!item.played || play.known.played.value_or(true)))
        || (!changed
            && leadsOver({ account, play }, item,
                source && source == m_sources->source(account) ? m_sources->serverClockOffset(account) : offset)))
        co_return PlaybackPlace { stateOf(item), true };
    // Preserve even a small offset the player would round to the beginning.
    co_return PlaybackPlace { { item.played, item.resumeTicks, item.datePlayed }, false };
}

bool PlayOutbox::leadsOver(const Entry& entry, const MovieItem& item, qint64 offset) const
{
    const auto& play = entry.play;
    if (play.deviceAtMs > m_wallNow())
        return false;
    // Already played is normal for music. Only a later listen supersedes this one.
    if (item.itemType == u"Audio"
        && (play.played
            || !keepsPlace(item.itemType, std::max(item.runtimeTicks, play.runtimeTicks), play.positionTicks))) {
        const auto last = QDateTime::fromString(item.datePlayed, Qt::ISODateWithMs);
        return play.played && (!last.isValid() || last.toMSecsSinceEpoch() < play.deviceAtMs + offset);
    }
    const auto held = stateOf(item);
    const qint64 position = *held.resumeTicks;
    // Both devices advanced from the same place. Without dates neither
    // advance has priority, so keep the farther one.
    if (held.datePlayed.isEmpty() && !item.played && !play.known.played.value_or(false)
        && position > play.known.resumeTicks.value_or(0) && position < play.positionTicks
        && !isSamePosition(position, play.positionTicks))
        return true;
    if (entry.checkpoint) {
        // Some sources leave an item watched while it is watched again.
        if ((item.played && position == 0) || position >= play.positionTicks
            || isSamePosition(position, play.positionTicks))
            return false;
        // The source took a place of this play, after which `played` is not
        // known, or had a date, and has none now: somebody cleared it. A place
        // in the first minutes a source may drop by itself.
        if (position == 0
            && ((!play.known.played && play.known.resumeTicks.value_or(0) > play.runtimeTicks / 10)
                || (held.datePlayed.isEmpty() && !play.known.datePlayed.isEmpty())))
            return false;
        // A smaller, undated place may be a rewind made after the power
        // went out. Only advance the place we actually started from.
        if (held.datePlayed.isEmpty())
            return isSamePosition(position, play.known.resumeTicks.value_or(0))
                && play.known.played.value_or(item.played) == item.played;
        const auto at = QDateTime::fromString(held.datePlayed, Qt::ISODateWithMs);
        return play.deviceAtMs >= kEarliestMs && at.isValid() && at.toMSecsSinceEpoch() <= play.deviceAtMs + offset;
    }
    const auto& known = play.known;
    if (play.played ? item.played : isSamePosition(position, play.positionTicks))
        return false;
    // Played since, here or elsewhere. A mark or a cleared position leaves the date.
    if (!held.datePlayed.isEmpty() && held.datePlayed != known.datePlayed) {
        const auto at = QDateTime::fromString(held.datePlayed, Qt::ISODateWithMs);
        // The server's clock is known by the whole second, rounded down.
        // A slow stop can itself have cleared the position after deviceAt.
        // Only that cleared position gets the acknowledgement window.
        const bool clearedByStop = play.played && known.stopped && position == 0;
        // A delayed Date header on this read can make the server seem
        // further behind. It may have dated the stop before acknowledging it.
        const auto date = clearedByStop ? std::max(play.deviceAtMs, known.stopAcceptedAtMs) : play.deviceAtMs;
        const qint64 played = date + offset + 1000;
        return play.deviceAtMs >= kEarliestMs && at.isValid()
            && (at.toMSecsSinceEpoch() < played
                || (clearedByStop && known.stopServerSecond && at.toSecsSinceEpoch() <= known.stopServerSecond));
    }
    // A download opened offline has no baseline. Without a date either,
    // prefer the farther place, never undo a completion.
    if (!known.resumeTicks)
        return !item.played && (position == 0 || position < play.positionTicks);
    // Its own reports count as known: the last one, after which `played` is not
    // known, one somewhat older, or the stop, which clears the position in the credits.
    return known.played.value_or(item.played) == item.played
        && (isSamePosition(position, *known.resumeTicks)
            || (known.stopped && (position == 0 || isSamePosition(position, play.positionTicks)))
            || (!known.played && position > 0 && position < *known.resumeTicks
                && *known.resumeTicks - position <= kLateTicks));
}

void PlayOutbox::postpone(const QString& account)
{
    auto& pause = m_pauses[account];
    pause.ms = std::clamp(pause.ms * 2, kRetryAfterFailureMs, kRetryMs);
    pause.until = m_now() + pause.ms;
    if (pause.ms < m_retry.remainingTime())
        m_retry.start(pause.ms);
}

void PlayOutbox::settle(const PastPlay& play, Mark mark)
{
    const auto entry = entryOf(play.itemId, mark);
    if (entry == m_entries.end() || entry->play.deviceAtMs != play.deviceAtMs)
        return;
    const quint64 reportId = entry->reportId;
    m_entries.erase(entry);
    save();
    emit settled(play.itemId, reportId);
}

} // namespace Spool
