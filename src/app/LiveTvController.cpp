#include "LiveTvController.h"

#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../provider/Catalog.h"
#include "../provider/ItemStateLedger.h"
#include "../provider/LiveTvSource.h"

#include <QPointer>

namespace Spool {
namespace {

    const QString ProgrammeScope = QStringLiteral("live-tv-programme");
    constexpr auto kLineupScope = "live-tv-lineup";

    QCoro::Task<std::vector<MovieItem>> lineup(QPointer<QObject> guard, LiveTvSource *source, ItemStateLedger *ledger,
        QString accountId, LiveTvChannelQuery query)
    {
        // A channel can change once its page has arrived.
        const ItemStateRead read(ledger);
        std::vector<MovieItem> channels;
        // Paged until the source says it is done: a total is optional, and
        // one made up from the rows so far would end the lineup early.
        for (int offset = 0; offset < LiveTvController::kMaximumChannels;) {
            PagedMovieItems page = co_await source->fetchChannels(
                accountId, offset, LiveTvController::kPageSize, query, QString::fromLatin1(kLineupScope));
            if (!guard)
                co_return {};
            const int received = static_cast<int>(page.items.size());
            for (MovieItem& item : page.items) {
                if (!item.id.isEmpty() && item.itemType == QStringLiteral("TvChannel"))
                    channels.push_back(std::move(item));
            }
            offset += received;
            if (page.exhausted || received == 0)
                break;
            query.cursor = page.nextCursor;
        }
        for (MovieItem& channel : channels)
            ledger->overlay(channel, &read);
        co_return channels;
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
        m_channels.setMovies({});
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
        m_previous = {};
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
    emit queryChanged();
    loadLineup();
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

void LiveTvController::loadGuideRange()
{
    const RequestGeneration::Token generation = m_rangeGeneration.next();
    if (m_guideEndMs != 0) {
        m_guideEndMs = 0;
        emit guideRangeChanged();
    }
    if (m_accountId.isEmpty())
        return;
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

void LiveTvController::loadLineup()
{
    const RequestGeneration::Token generation = m_lineupGeneration.next();
    m_source->cancelLiveTvRequests(QString::fromLatin1(kLineupScope));
    clearLoadError();
    if (m_accountId.isEmpty()) {
        m_channels.setMovies({});
        m_guide.setChannels({});
        setLoading(false);
        return;
    }
    setLoading(true);
    LiveTvChannelQuery query;
    query.favoritesOnly = m_favoritesOnly;
    Async::runLatest(
        this, lineup(QPointer<QObject>(this), m_source, m_ledger, m_accountId, query), m_lineupGeneration, generation,
        [this](std::vector<MovieItem> channels) {
            QStringList ids;
            ids.reserve(static_cast<qsizetype>(channels.size()));
            for (const MovieItem& channel : channels)
                ids.append(channel.id);
            clearLoadError();
            m_channels.setMovies(std::move(channels));
            m_guide.setChannels(std::move(ids));
            setLoading(false);
            if (const int step = std::exchange(m_pendingZap, 0))
                zap(step);
        },
        [this](const std::exception_ptr& error) {
            m_pendingZap = 0;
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
                = formatted.isEmpty() ? QStringLiteral("Spool could not complete this action. Try again.") : formatted;
            if (m_channels.count() == 0)
                setLoadError(message);
            else
                emit loadErrorToast(message);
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
    const std::vector<MovieItem>& channels = m_channels.movies();
    for (size_t row = 0; row < channels.size(); ++row) {
        if (channels[row].id == channelId)
            return static_cast<int>(row);
    }
    return -1;
}

void LiveTvController::playChannel(int row)
{
    if (row < 0 || row >= m_channels.count())
        return;
    tune(m_channels.movieAt(row), true);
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
    if (channel.id.isEmpty() || !m_hooks.play)
        return;
    setTarget(channel);
    m_hooks.play(channel, pressed);
}

void LiveTvController::setTarget(const MovieItem& channel)
{
    if (channel.id == m_target.id)
        return;
    m_target = channel;
    emit targetChannelChanged();
}

void LiveTvController::notePlaying(const MovieItem& item)
{
    if (item.itemType != QStringLiteral("TvChannel"))
        return;
    // Presses still gathering name a newer channel than this one. Otherwise
    // the channel playing is the one to step from, even when it is the same
    // channel again after a zap that never got there.
    if (!m_zapTimer.isActive())
        setTarget(item);
    if (item.id == m_current.id)
        return;
    if (!m_current.id.isEmpty())
        m_previous = m_current;
    m_current = item;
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
    m_zapTimer.stop();
    cancelNumber();
    m_pendingZap = 0;
    if (!m_target.id.isEmpty()) {
        m_target = {};
        emit targetChannelChanged();
    }
}

void LiveTvController::dropPending()
{
    if (stepping() || m_numberTimer.isActive() || m_pendingZap != 0)
        cancelPending();
}

bool LiveTvController::zap(int step)
{
    // Each press steps from the channel last asked for, which may still be
    // tuning, not from the one playing.
    const QString from = targetChannel().id;
    if (from.isEmpty())
        return false;
    const int count = m_channels.count();
    const int row = rowOfChannel(from);
    if (row < 0 || count == 0) {
        if (!m_loading)
            return false;
        m_pendingZap += step;
        return true;
    }
    setTarget(m_channels.movieAt(((row + step) % count + count) % count));
    m_zapTimer.start();
    if (m_hooks.stepped)
        m_hooks.stepped(from);
    return true;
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
}

void LiveTvController::enterDigit(int digit, bool focusOnly)
{
    if (focusOnly != m_focusOnly)
        cancelNumber();
    m_focusOnly = focusOnly;
    if (digit < 0 || digit > 9 || m_pendingNumber.size() - m_pendingNumber.count(u'.') >= 5)
        return;
    m_pendingNumber.append(QChar(u'0' + digit));
    emit pendingNumberChanged();
    // Commit at once when no longer number starts with these digits.
    int matches = 0;
    bool exact = false;
    for (const MovieItem& channel : m_channels.movies()) {
        if (channel.channelNumber.startsWith(m_pendingNumber)) {
            ++matches;
            exact = exact || channel.channelNumber == m_pendingNumber;
        }
    }
    if (matches == 1 && exact)
        commitNumber();
    else
        m_numberTimer.start();
}

void LiveTvController::enterSeparator()
{
    if (m_pendingNumber.isEmpty() || m_pendingNumber.contains(u'.') || m_pendingNumber.size() >= 5)
        return;
    m_pendingNumber.append(u'.');
    emit pendingNumberChanged();
    m_numberTimer.start();
}

bool LiveTvController::commitNumber()
{
    m_numberTimer.stop();
    const QString number = std::exchange(m_pendingNumber, QString());
    if (number.isEmpty())
        return false;
    emit pendingNumberChanged();
    for (int row = 0; row < m_channels.count(); ++row) {
        const MovieItem& channel = m_channels.movies()[row];
        if (channel.channelNumber == number) {
            if (m_focusOnly)
                emit channelSelected(row);
            else
                tune(channel);
            return true;
        }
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
