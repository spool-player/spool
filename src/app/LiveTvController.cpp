#include "LiveTvController.h"

#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../provider/Catalog.h"
#include "../provider/ItemStateLedger.h"
#include "../provider/LiveTvSource.h"

#include <QPointer>
#include <QRandomGenerator>

namespace Spool {
namespace {

    const QString AiringScope = QStringLiteral("live-tv-airing");
    const QString ProgrammeScope = QStringLiteral("live-tv-programme");
    constexpr auto kLineupScope = "live-tv-lineup";

    int rowOf(const MovieGridModel& model, const QString& id)
    {
        const auto& rows = model.movies();
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const MovieItem& row) { return row.id == id; });
        return it == rows.end() ? -1 : static_cast<int>(it - rows.begin());
    }

} // namespace

LiveTvController::LiveTvController(
    LiveTvSource *source, ItemStateLedger *ledger, Hooks hooks, Catalog *catalog, QObject *parent)
    : QObject(parent)
    , m_source(source)
    , m_ledger(ledger)
    , m_hooks(std::move(hooks))
    , m_catalog(catalog)
    , m_channels(ledger)
    , m_onNow(ledger)
    , m_guide(source)
{
    // Only a change to one row names its roles; a new lineup is shown whole.
    connect(&m_channels, &MovieGridModel::dataChanged, this,
        [this](const QModelIndex& row, const QModelIndex&, const QList<int>& roles) {
            if (m_favoritesOnly && !roles.isEmpty())
                showFavorite(row.row());
        });
    m_airingTimer.setSingleShot(true);
    m_airingTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_airingTimer, &QTimer::timeout, this, &LiveTvController::refreshAiring);
    m_numberTimer.setSingleShot(true);
    m_numberTimer.setInterval(kNumberEntryMs);
    connect(&m_numberTimer, &QTimer::timeout, this, [this] { commitNumber(); });
    m_zapTimer.setSingleShot(true);
    m_zapTimer.setInterval(kZapSettleMs);
    connect(&m_zapTimer, &QTimer::timeout, this, [this] { tune(m_target); });
}

void LiveTvController::setAccountId(const QString& accountId)
{
    if (accountId != m_accountId)
        loadAccount(accountId);
}

void LiveTvController::loadAccount(const QString& accountId)
{
    if (accountId != m_accountId) {
        // The last account's channels are not this one's while it loads, nor
        // when it cannot.
        m_accountId = accountId;
        m_rangeAge.invalidate();
        if (m_guideEndMs != 0) {
            m_guideEndMs = 0;
            emit guideRangeChanged();
        }
        m_channels.setMovies({});
        m_favorites.setMovies({});
        m_guide.setChannels({});
        emit accountChanged();
    }
    loadGuideRange();
    loadLineup();
}

void LiveTvController::dropOnNow(const QString& accountId)
{
    m_onNowGeneration.invalidate();
    std::vector<MovieItem> onNow = m_onNow.movies();
    if (std::erase_if(onNow, [&](const MovieItem& item) { return m_ledger->owns(accountId, item.id); }) > 0)
        m_onNow.setMovies(std::move(onNow));
}

void LiveTvController::dropAccount(const QString& accountId)
{
    dropOnNow(accountId);
    const auto owned = [&](const MovieItem& item) { return m_ledger->owns(accountId, item.id); };
    if (owned(targetChannel()))
        cancelPending();
    if (owned(m_previous))
        setPrevious({});
    if (owned(m_current)) {
        m_current = {};
        emit targetChannelChanged();
    }
    if (m_accountId == accountId)
        loadAccount({});
}

void LiveTvController::setFavoritesOnly(bool favoritesOnly)
{
    if (favoritesOnly == m_favoritesOnly)
        return;
    m_favoritesOnly = favoritesOnly;
    showChannels(m_channels.movies(), true);
    emit queryChanged();
}

void LiveTvController::refresh()
{
    m_accounts = m_hooks.accounts ? m_hooks.accounts() : QVariantList {};
    emit accountsChanged();
    QString chosen = m_accountId;
    bool present = false;
    for (const QVariant& account : std::as_const(m_accounts))
        present = present || account.toMap().value(QStringLiteral("id")).toString() == chosen;
    if (!present)
        chosen
            = m_accounts.isEmpty() ? QString() : m_accounts.constFirst().toMap().value(QStringLiteral("id")).toString();
    loadAccount(chosen);
}

bool LiveTvController::offers(const QString& scopedId) const
{
    const QString account = m_hooks.accountOf ? m_hooks.accountOf(scopedId) : QString();
    if (account.isEmpty() || !m_hooks.accounts)
        return false;
    for (const QVariant& offering : m_hooks.accounts()) {
        if (offering.toMap().value(QStringLiteral("id")).toString() == account)
            return true;
    }
    return false;
}

void LiveTvController::refreshGuideRangeIfStale()
{
    if (!m_rangeAge.isValid() || m_rangeAge.hasExpired(5 * 60 * 1000))
        loadGuideRange();
}

void LiveTvController::loadGuideRange()
{
    const auto generation = m_rangeGeneration.next();
    if (m_accountId.isEmpty())
        return;
    m_rangeAge.start();
    Async::runLatest(
        this, m_source->fetchGuideRange(m_accountId), m_rangeGeneration, generation,
        [this](LiveGuideRange range) {
            const qint64 end = range.endMs > range.startMs ? range.endMs : 0;
            if (end != m_guideEndMs) {
                m_guideEndMs = end;
                emit guideRangeChanged();
            }
        },
        [](const std::exception_ptr&) {}, "live tv guide range");
}

QCoro::Task<bool> LiveTvController::readLineup(RequestGeneration::Token generation)
{
    const QPointer<LiveTvController> guard(this);
    const ItemStateRead read(m_ledger);
    const QString account = m_accountId;
    const int maximum = m_hooks.maximumChannels;
    // The pages of a first reading show as they come. Read again, the lineup
    // on screen stays until the new one is complete.
    const bool fresh = m_channels.count() == 0;
    std::vector<MovieItem> lineup;
    LiveTvChannelQuery query;
    int offset = 0;
    int batch = 1;
    int empty = 0;
    bool first = true;
    bool more = true;
    bool truncated = false;
    while (more) {
        // Cursors are opaque. Only a seekable source can be asked for a
        // few consecutive offsets together. Publish them in lineup order.
        std::vector<QCoro::Task<PagedMovieItems>> pages;
        for (int i = 0; i < batch; ++i) {
            const int start = offset + i * kPageSize;
            pages.push_back(m_source->fetchChannels(
                account, start, std::min(kPageSize, maximum - start), query, QString::fromLatin1(kLineupScope)));
        }
        for (auto& request : pages) {
            auto page = co_await request;
            if (!guard || !m_lineupGeneration.isCurrent(generation))
                co_return false;
            const int received = static_cast<int>(page.items.size());
            if (received > maximum - offset)
                page.items.resize(static_cast<size_t>(maximum - offset));
            offset += received;
            std::erase_if(page.items, [](const MovieItem& item) {
                return item.id.isEmpty() || item.itemType != QStringLiteral("TvChannel");
            });
            if (fresh) {
                for (auto& item : page.items)
                    m_ledger->overlay(item, &read);
                publishChannels(page.items, first);
                first = false;
                takeWaitingKeys();
                if (!guard || !m_lineupGeneration.isCurrent(generation))
                    co_return false;
            } else {
                lineup.insert(lineup.end(), std::make_move_iterator(page.items.begin()),
                    std::make_move_iterator(page.items.end()));
            }
            truncated = offset > maximum || (offset == maximum && !page.exhausted);
            more = !truncated && !page.exhausted;
            if (!more)
                break;
            empty = received ? 0 : empty + 1;
            if (empty > 8 || (!received && (!page.nextCursor || page.nextCursor == query.cursor)))
                throw std::runtime_error("invalid_pagination");
            const int remaining = std::min(maximum, page.totalRecordCount) - offset;
            if (!page.seekable || received != kPageSize || remaining <= 0) {
                query.cursor = page.nextCursor;
                batch = 1;
                break;
            }
            query.cursor.reset();
            batch = std::min(3, (remaining + kPageSize - 1) / kPageSize);
        }
    }
    if (!fresh) {
        for (auto& item : lineup)
            m_ledger->overlay(item, &read);
        publishChannels(lineup, true);
    }
    co_return truncated;
}

void LiveTvController::publishChannels(const std::vector<MovieItem>& page, bool first)
{
    if (first)
        m_channels.setMovies(page);
    else
        m_channels.appendMovies(page);
    for (const auto& channel : page) {
        if (channel.id == m_previous.id)
            setPrevious(channel);
        if (channel.id != m_current.id && channel.id != m_target.id)
            continue;
        MovieItem complete = channel;
        // A guide answer can beat the channel's page back.
        if (channel.id == m_target.id && m_target.airingEndMs > QDateTime::currentMSecsSinceEpoch()
            && channel.airingEndMs <= QDateTime::currentMSecsSinceEpoch()) {
            complete.airingId = m_target.airingId;
            complete.airingTitle = m_target.airingTitle;
            complete.airingStartMs = m_target.airingStartMs;
            complete.airingEndMs = m_target.airingEndMs;
        }
        if (channel.id == m_current.id)
            m_current = complete;
        if (channel.id == m_target.id) {
            setTarget(complete);
            if (complete.airingEndMs > QDateTime::currentMSecsSinceEpoch())
                scheduleAiring(complete.airingEndMs);
        } else if (m_target.id.isEmpty())
            emit targetChannelChanged();
    }
    showChannels(page, first);
}

void LiveTvController::showChannels(const std::vector<MovieItem>& page, bool first)
{
    QStringList ids;
    std::vector<MovieItem> favorites;
    for (const auto& channel : page) {
        if (m_favoritesOnly) {
            if (!channel.favorite)
                continue;
            favorites.push_back(channel);
        }
        ids.append(channel.id);
    }
    if (first) {
        m_favorites.setMovies(std::move(favorites));
        m_guide.setChannels(std::move(ids));
    } else {
        m_favorites.appendMovies(favorites);
        m_guide.appendChannels(std::move(ids));
    }
}

void LiveTvController::showFavorite(int row)
{
    const MovieItem channel = m_channels.movieAt(row);
    const int shown = rowOf(m_favorites, channel.id);
    if (shown >= 0 && channel.favorite) {
        m_favorites.replaceMovie(shown, channel);
    } else if (shown >= 0) {
        m_favorites.removeMovie(shown);
        m_guide.removeChannel(shown);
    } else if (channel.favorite) {
        const auto& rows = m_channels.movies();
        const auto at = static_cast<int>(
            std::count_if(rows.begin(), rows.begin() + row, [](const MovieItem& above) { return above.favorite; }));
        m_favorites.insertMovie(at, channel);
        m_guide.insertChannel(at, channel.id);
    }
}

void LiveTvController::ensureLineup()
{
    if (m_loading)
        return;
    if (m_accountId.isEmpty())
        refresh();
    else if (!m_channels.count() || m_incomplete)
        loadLineup();
}

void LiveTvController::loadLineup()
{
    const RequestGeneration::Token generation = m_lineupGeneration.next();
    m_source->cancelLiveTvRequests(QString::fromLatin1(kLineupScope));
    clearLoadError();
    if (m_accountId.isEmpty()) {
        m_channels.setMovies({});
        m_favorites.setMovies({});
        m_guide.setChannels({});
        m_incomplete = false;
        setLoading(false);
        return;
    }
    if (!m_channels.count())
        m_incomplete = true;
    setLoading(true);
    Async::runLatest(
        this, readLineup(generation), m_lineupGeneration, generation,
        [this](bool truncated) {
            m_incomplete = false;
            setLoading(false);
            if (truncated)
                emit loadErrorToast(tr("Only the first %1 channels are shown.").arg(m_hooks.maximumChannels));
            if (m_pendingZap)
                takePendingZap();
            dropPendingZap();
            updateWaiting();
            if (!m_pendingNumber.isEmpty() && (!m_numberTimer.isActive() || uniqueNumber()))
                commitNumber();
        },
        [this](const std::exception_ptr& error) {
            const bool asked = m_waitingForChannels;
            const bool overPlayer = asked && (m_pendingZap || !m_focusOnly);
            setLoading(false);
            QString detail;
            try {
                if (error)
                    std::rethrow_exception(error);
            } catch (const std::exception& exception) {
                detail = QString::fromUtf8(exception.what());
            } catch (...) {
                detail = QStringLiteral("unknown_error");
            }
            const QString formatted = UserErrorFormatter::format(detail);
            const QString message
                = formatted.isEmpty() ? tr("Spool could not complete this action. Try again.") : formatted;
            if (channels()->count() == 0)
                setLoadError(message);
            else if (!overPlayer)
                emit loadErrorToast(message);
            if (overPlayer)
                emit keyFailed(message);
            // Digits still being typed can meet a channel that is there.
            if (asked) {
                dropPendingZap();
                cancelNumber();
            }
        },
        "live tv lineup");
}

void LiveTvController::requestProgramme(const QString& itemId)
{
    if (!m_catalog || itemId.isEmpty()) {
        emit programmeDetailsReady({}, true);
        return;
    }
    const auto token = m_programmeGeneration.next();
    Async::runLatest(
        this, m_catalog->fetchItemDetails(itemId, ProgrammeScope), m_programmeGeneration, token,
        [this, itemId](const MovieItem& item) {
            if (item.id == itemId)
                emit programmeDetailsReady(item, false);
            else
                emit programmeDetailsReady({}, true);
        },
        [this](const std::exception_ptr&) { emit programmeDetailsReady({}, true); }, "live tv programme");
}

void LiveTvController::cancelProgramme()
{
    m_programmeGeneration.invalidate();
    if (m_catalog)
        m_catalog->cancelRequests(ProgrammeScope);
}

MovieItem LiveTvController::channelForProgramme(const MovieItem& programme) const
{
    const int row = rowOf(m_channels, programme.channelId);
    if (row >= 0)
        return m_channels.movieAt(row);
    MovieItem channel = liveChannelItem(programme);
    m_ledger->overlay(channel);
    return channel;
}

void LiveTvController::refreshOnNow(int limit)
{
    const RequestGeneration::Token generation = m_onNowGeneration.next();
    Async::runLatest(
        this, m_source->fetchOnNow(limit), m_onNowGeneration, generation,
        [this](std::vector<MovieItem> items) { m_onNow.setMovies(std::move(items)); }, [](const std::exception_ptr&) {},
        "live tv on now");
}

int LiveTvController::rowOfChannel(const QString& channelId) const
{
    return rowOf(m_favoritesOnly ? m_favorites : m_channels, channelId);
}

bool LiveTvController::hiddenByFilter(const QString& channelId) const
{
    return m_favoritesOnly && rowOf(m_favorites, channelId) < 0 && rowOf(m_channels, channelId) >= 0;
}

void LiveTvController::playChannel(int row)
{
    if (row < 0 || row >= channels()->count())
        return;
    tune(channels()->movieAt(row), true);
}

void LiveTvController::playChannelId(const QString& channelId)
{
    const int row = rowOfChannel(channelId);
    if (row >= 0)
        playChannel(row);
}

void LiveTvController::tune(const MovieItem& channel, bool pressed)
{
    m_zapTimer.stop();
    m_stepHeld = false;
    if (channel.id.isEmpty() || !m_hooks.play)
        return;
    setTarget(channel);
    refreshAiring();
    m_hooks.play(channel, pressed);
}

void LiveTvController::setTarget(const MovieItem& channel)
{
    if (channel == m_target)
        return;
    if (channel.id != m_target.id)
        stopAiring();
    m_target = channel;
    emit targetChannelChanged();
}

void LiveTvController::stopAiring()
{
    m_airingTimer.stop();
    m_airingGeneration.invalidate();
    if (!m_airingChannel.isEmpty()) {
        m_airingChannel.clear();
        m_source->cancelLiveTvRequests(AiringScope);
    }
}

void LiveTvController::refreshAiring()
{
    const QString id = m_target.id;
    if (id.isEmpty())
        return;
    m_airingChannel = id;
    const auto generation = m_airingGeneration.next();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    Async::runLatest(
        this, m_source->fetchGuide({ id }, now, now + kAiringAheadMs, AiringScope), m_airingGeneration, generation,
        [this, id](const std::vector<LiveProgramme>& programmes) {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            qint64 next = 0;
            for (const auto& programme : programmes) {
                if (programme.channelId != id || programme.endMs <= now)
                    continue;
                if (programme.startMs > now) {
                    next = next ? std::min(next, programme.startMs) : programme.startMs;
                    continue;
                }
                MovieItem channel = m_target;
                channel.airingId = programme.id;
                channel.airingTitle = programme.title;
                channel.airingStartMs = programme.startMs;
                channel.airingEndMs = programme.endMs;
                if (m_current.id == id)
                    m_current = channel;
                setTarget(channel);
                next = programme.endMs;
                break;
            }
            scheduleAiring(next ? next : now + kAiringEmptyMs);
        },
        [this](const std::exception_ptr&) {
            const auto now = QDateTime::currentMSecsSinceEpoch();
            const auto end = m_target.airingEndMs;
            scheduleAiring(end > now ? std::min(end, now + kAiringRetryMs) : now + kAiringRetryMs);
        },
        "live tv channel programme");
}

void LiveTvController::scheduleAiring(qint64 atMs)
{
    // Spread requests just beyond the boundary.
    const qint64 remaining = std::max<qint64>(0, atMs - QDateTime::currentMSecsSinceEpoch());
    if (!m_airingChannel.isEmpty() && remaining < INT_MAX - 2000)
        m_airingTimer.start(static_cast<int>(remaining) + QRandomGenerator::global()->bounded(250, 1750));
}

void LiveTvController::notePlaying(const MovieItem& item)
{
    if (item.itemType != QStringLiteral("TvChannel")) {
        stopAiring();
        return;
    }
    if (!m_current.id.isEmpty() && m_current.id != item.id)
        setPrevious(m_current);
    const int row = rowOf(m_channels, item.id);
    m_current = row >= 0 ? m_channels.movieAt(row) : item;
    // A newer step takes precedence. A tune may already have a fresher
    // guide answer than either the queue item or the lineup.
    if (!stepping()) {
        if (m_airingChannel == item.id)
            m_current = m_target;
        else {
            setTarget(m_current);
            refreshAiring();
        }
    }
    // Zapping walks the playing channel's own lineup.
    const QString account = m_hooks.accountOf ? m_hooks.accountOf(item.id) : QString();
    if (!account.isEmpty() && account != m_accountId) {
        if (m_accounts.isEmpty())
            m_accounts = m_hooks.accounts ? m_hooks.accounts() : QVariantList {};
        setAccountId(account);
    }
}

void LiveTvController::cancelPending()
{
    stopAiring();
    m_zapTimer.stop();
    m_stepHeld = false;
    m_pendingZap = 0;
    cancelNumber();
    if (!m_target.id.isEmpty()) {
        m_target = {};
        emit targetChannelChanged();
    }
}

void LiveTvController::dropPending()
{
    if (stepping() || !m_pendingNumber.isEmpty() || m_pendingZap != 0)
        cancelPending();
}

bool LiveTvController::zap(int step)
{
    // Each press steps from the channel last asked for, which may still be
    // tuning, not from the one playing.
    const QString from = targetChannel().id;
    if (from.isEmpty())
        return false;
    cancelNumber();
    m_pendingZap += step;
    const bool moved = takePendingZap();
    if (!moved && !m_loading && !m_incomplete && m_channels.count()) {
        dropPendingZap();
        return false;
    }
    if (m_hooks.stepped)
        m_hooks.stepped(from);
    if (!moved) {
        // The channel in between is only where this press counts from.
        if (m_zapTimer.isActive()) {
            m_zapTimer.stop();
            m_stepHeld = true;
        }
        updateWaiting();
        ensureLineup();
        if (!m_loading)
            dropPendingZap();
        updateWaiting();
    }
    return true;
}

// Steps as far as the presses so far go, if the channels that are there say
// where that is. The rest of the lineup is only needed past their ends.
bool LiveTvController::takePendingZap()
{
    const QString from = targetChannel().id;
    const bool favorites = m_favoritesOnly && rowOf(m_favorites, m_current.id) >= 0 && rowOf(m_favorites, from) >= 0;
    const auto& lineup = favorites ? m_favorites : m_channels;
    const int count = lineup.count();
    const int row = rowOf(lineup, from);
    const int to = row + m_pendingZap;
    MovieItem channel = targetChannel();
    if (m_pendingZap) {
        if (row < 0 || (m_incomplete && (to < 0 || to >= count)))
            return false;
        channel = lineup.movieAt((to % count + count) % count);
    }
    m_pendingZap = 0;
    m_stepHeld = false;
    updateWaiting();
    setTarget(channel);
    m_zapTimer.start();
    return true;
}

// The rest of the lineup does not come. The step before still counts.
void LiveTvController::dropPendingZap()
{
    m_pendingZap = 0;
    if (std::exchange(m_stepHeld, false))
        m_zapTimer.start();
}

// More of the lineup is in, perhaps with the channel a key waits for.
void LiveTvController::takeWaitingKeys()
{
    if (m_pendingZap)
        takePendingZap();
    else if (m_waitingForChannels)
        commitNumber();
}

void LiveTvController::updateWaiting()
{
    const bool waiting = m_pendingZap || (!m_pendingNumber.isEmpty() && !m_numberTimer.isActive());
    if (waiting == m_waitingForChannels)
        return;
    m_waitingForChannels = waiting;
    emit waitingForChannelsChanged();
}

void LiveTvController::setPrevious(const MovieItem& channel)
{
    if (channel == m_previous)
        return;
    m_previous = channel;
    emit previousChannelChanged();
}

bool LiveTvController::channelUp()
{
    return zap(1);
}

bool LiveTvController::channelDown()
{
    return zap(-1);
}

bool LiveTvController::lastChannel()
{
    if (m_previous.id.isEmpty())
        return false;
    tune(m_previous);
    return true;
}

void LiveTvController::cancelNumber()
{
    m_numberTimer.stop();
    if (!m_pendingNumber.isEmpty()) {
        m_pendingNumber.clear();
        emit pendingNumberChanged();
    }
    updateWaiting();
}

void LiveTvController::enterDigit(int digit, bool focusOnly)
{
    if (focusOnly != m_focusOnly)
        cancelNumber();
    m_focusOnly = focusOnly;
    if (digit < 0 || digit > 9 || m_pendingNumber.size() - m_pendingNumber.count(u'.') >= 5)
        return;
    if (stepping())
        cancelPending();
    m_pendingNumber.append(QChar(u'0' + digit));
    emit pendingNumberChanged();
    m_numberTimer.start();
    updateWaiting();
    ensureLineup();
    if (!m_incomplete && !m_pendingNumber.isEmpty() && uniqueNumber())
        commitNumber();
}

bool LiveTvController::uniqueNumber() const
{
    bool exact = false;
    for (const auto& channel : m_channels.movies()) {
        if (channel.channelNumber == m_pendingNumber)
            exact = true;
        else if (channel.channelNumber.startsWith(m_pendingNumber))
            return false;
    }
    return exact;
}

void LiveTvController::enterSeparator()
{
    if (m_pendingNumber.isEmpty() || m_pendingNumber.contains(u'.') || m_pendingNumber.size() >= 5)
        return;
    m_pendingNumber.append(u'.');
    emit pendingNumberChanged();
    m_numberTimer.start();
    updateWaiting();
}

bool LiveTvController::commitNumber()
{
    m_numberTimer.stop();
    if (m_pendingNumber.isEmpty())
        return false;
    const QString number = m_pendingNumber;
    std::optional<MovieItem> match;
    const QString prefix = number + u'.';
    for (const auto& channel : m_channels.movies()) {
        if (channel.channelNumber == number) {
            match = channel;
            break;
        }
        if (!match && channel.channelNumber.startsWith(prefix))
            match = channel;
    }
    const bool exact = match && match->channelNumber == number;
    const bool recall = !exact && !m_focusOnly && number == QStringLiteral("0") && hasPrevious() && m_channels.count();
    if (!exact && !recall && (m_loading || m_incomplete)) {
        // It may be in the part that is still to come.
        updateWaiting();
        ensureLineup();
        if (m_loading || m_pendingNumber.isEmpty())
            return true;
    }
    m_pendingNumber.clear();
    emit pendingNumberChanged();
    updateWaiting();
    if (recall)
        return lastChannel();
    if (match) {
        const MovieItem& channel = *match;
        if (m_focusOnly) {
            if (m_favoritesOnly && !channel.favorite)
                setFavoritesOnly(false);
            emit channelSelected(rowOfChannel(channel.id));
        } else {
            tune(channel);
        }
        return true;
    }
    emit numberNotFound(number);
    return false;
}

void LiveTvController::setLoading(bool loading)
{
    if (loading == m_loading)
        return;
    m_loading = loading;
    emit loadingChanged();
}

void LiveTvController::setLoadError(const QString& message)
{
    const QString normalized = message.trimmed();
    if (m_loadError == normalized)
        return;
    m_loadError = normalized;
    emit loadErrorChanged();
}

void LiveTvController::clearLoadError()
{
    setLoadError({});
}

} // namespace Spool
