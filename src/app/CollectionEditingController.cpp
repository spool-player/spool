#include "CollectionEditingController.h"

#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../provider/SourceHub.h"
#include <QPointer>
#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace Spool {
namespace {
    constexpr int MaximumPages = 256;
    constexpr int MaximumEntries = 10000;
    // Edits, apart from the editor's reads: closing it ends those, but a change
    // already sent is seen through, or nobody could tell when the next may go.
    const QString EditScope = QStringLiteral("collection-edit");

    bool isRefusal(const QString& code)
    {
        return UserErrorFormatter::classify(code) == UserErrorFormatter::Family::Permission;
    }

    struct ListInfo {
        bool removable = false;
        bool movable = false;
    };

    // What the provider allows, refusing an answer that is not a plain yes or
    // no: as a QVariant even the text "no" converts to true.
    ListInfo listInfo(const QVariantMap& info)
    {
        const QString mode = info.value(QStringLiteral("moveMode")).toString();
        const QVariant ordered = info.value(QStringLiteral("ordered"));
        const QVariant removable = info.value(QStringLiteral("removable"));
        if ((mode != QStringLiteral("none") && mode != QStringLiteral("index") && mode != QStringLiteral("after"))
            || ordered.metaType().id() != QMetaType::Bool || removable.metaType().id() != QMetaType::Bool)
            throw std::runtime_error("invalid_collection_info");
        return { removable.toBool(), ordered.toBool() && mode != QStringLiteral("none") };
    }
}

void CollectionEditingController::EntryReader::requireRoom() const
{
    if (pages >= MaximumPages || entryIds.size() >= MaximumEntries)
        throw std::runtime_error("response_limit");
}

void CollectionEditingController::EntryReader::accept(const PagedMovieItems& page)
{
    ++pages;
    if (!page.exhausted && (!page.nextCursor || page.nextCursor->isEmpty() || cursors.contains(*page.nextCursor)))
        throw std::runtime_error("invalid_pagination");
    if (entryIds.size() + qsizetype(page.items.size()) > MaximumEntries)
        throw std::runtime_error("response_limit");
    for (const auto& item : page.items) {
        if (item.playlistItemId.isEmpty() || entryIds.contains(item.playlistItemId))
            throw std::runtime_error("invalid_collection_entry");
        entryIds.insert(item.playlistItemId);
    }
    if (!page.exhausted)
        cursors.insert(*page.nextCursor);
    cursor = page.exhausted ? std::nullopt : page.nextCursor;
    exhausted = page.exhausted;
}

CollectionEditingController::CollectionEditingController(SourceHub *sources, QObject *parent)
    : QObject(parent)
    , m_sources(sources)
{
    connect(sources, &SourceHub::capabilitySupportChanged, this, [this](const QString& account) {
        if (!m_containerId.isEmpty() && account == m_accountId) {
            // A permission/offer or source generation change invalidates every
            // loaded occurrence and in-flight result, not just the buttons.
            const auto container = m_containerId;
            const auto title = m_title;
            close();
            if (m_sources->collectionEditingAvailable(container))
                open(container, title);
            else {
                m_problem = tr("Collection editing is unavailable for this account.");
                emit changed();
            }
        }
    });
}

CollectionEditingController::~CollectionEditingController()
{
    if (!m_containerId.isEmpty())
        m_sources->cancelCollection(m_containerId);
}

int CollectionEditingController::indexOf(const QString& entryId) const
{
    for (size_t i = 0; i < m_entries.size(); ++i)
        if (m_entries[i].playlistItemId == entryId)
            return int(i);
    return -1;
}

int CollectionEditingController::selectedIndex() const
{
    return indexOf(m_selected);
}

void CollectionEditingController::clearEntries()
{
    m_entries.clear();
    m_rows.clear();
    m_selected.clear();
    m_reader = { .exhausted = true };
    m_removable = false;
    m_movable = false;
}

void CollectionEditingController::close()
{
    ++m_generation;
    if (!m_containerId.isEmpty())
        m_sources->cancelCollection(m_containerId);
    m_containerId.clear();
    m_accountId.clear();
    m_title.clear();
    m_problem.clear();
    m_busy = false;
    clearEntries();
    emit entriesUpdated(true);
    emit changed();
}

void CollectionEditingController::open(const QString& containerId, const QString& title)
{
    close();
    m_containerId = containerId;
    m_accountId = m_sources->accountOf(containerId);
    m_title = title;
    if (!m_sources->collectionEditingAvailable(containerId)) {
        m_problem = tr("Collection editing is unavailable for this account.");
        emit changed();
        return;
    }
    // With an edit under way the list is read when that ends.
    if (busy())
        emit changed();
    else
        beginLoad(true);
}

void CollectionEditingController::selectEntry(const QString& entryId)
{
    if (m_selected != entryId && indexOf(entryId) >= 0) {
        m_selected = entryId;
        emit changed();
    }
}

void CollectionEditingController::refresh()
{
    beginLoad(true);
}
void CollectionEditingController::requestNextPage()
{
    if (hasMore())
        beginLoad(false);
}

void CollectionEditingController::beginLoad(bool reset)
{
    if (busy() || m_containerId.isEmpty())
        return;
    m_busy = true;
    m_problem.clear();
    const auto generation = ++m_generation;
    const int desired = reset ? std::max(1, int(m_entries.size())) : int(m_entries.size()) + 1;
    emit changed();
    Async::runScoped(
        this, load(generation, reset, desired), [this, generation] { finish(generation); },
        [this, generation](const std::exception_ptr&) { fail(generation, false); }, "collection entries");
}

void CollectionEditingController::finish(quint64 generation)
{
    if (generation != m_generation)
        return;
    m_busy = false;
    emit changed();
}

void CollectionEditingController::fail(quint64 generation, bool mutation)
{
    if (generation != m_generation)
        return;
    // A read leaves the last selection intact. After a mutation even the
    // occurrence IDs may be stale, so discard them until the next refresh.
    if (mutation) {
        clearEntries();
    } else {
        m_removable = false;
        m_movable = false;
        m_reader.exhausted = true;
    }
    m_busy = false;
    m_problem = tr("Could not refresh the collection. Retry before making another change.");
    if (mutation)
        emit entriesUpdated(true);
    emit changed();
}

QCoro::Task<void> CollectionEditingController::load(quint64 generation, bool reset, int desiredCount)
{
    QPointer<CollectionEditingController> guard(this);
    const QString container = m_containerId;
    ListInfo allowed { m_removable, m_movable };
    if (reset) {
        const auto info = co_await m_sources->collectionCall(container, QStringLiteral("collectionInfo"));
        if (!guard || generation != m_generation)
            co_return;
        allowed = listInfo(info);
    }
    EntryReader reader = reset ? EntryReader() : m_reader;
    const size_t baseCount = reset ? 0 : m_entries.size();
    std::vector<MovieItem> entries;
    while (!reader.exhausted && int(baseCount + entries.size()) < desiredCount) {
        reader.requireRoom();
        auto page = co_await m_sources->collectionEntries(container, reader.cursor);
        if (!guard || generation != m_generation)
            co_return;
        reader.accept(page);
        entries.insert(
            entries.end(), std::make_move_iterator(page.items.begin()), std::make_move_iterator(page.items.end()));
    }
    const QString selected = m_selected;
    const int nearest = std::max(0, selectedIndex());
    if (reset) {
        m_entries = std::move(entries);
        m_rows.clear();
    } else {
        m_entries.insert(
            m_entries.end(), std::make_move_iterator(entries.begin()), std::make_move_iterator(entries.end()));
    }
    m_reader = std::move(reader);
    m_removable = allowed.removable;
    m_movable = allowed.movable;
    m_selected = indexOf(selected) >= 0 ? selected
        : m_entries.empty()             ? QString()
                                        : m_entries[std::min(nearest, int(m_entries.size()) - 1)].playlistItemId;
    m_rows.reserve(qsizetype(m_entries.size()));
    for (size_t index = baseCount; index < m_entries.size(); ++index) {
        const auto& item = m_entries[index];
        m_rows.append(
            QVariantMap { { QStringLiteral("entryId"), item.playlistItemId }, { QStringLiteral("itemId"), item.id },
                { QStringLiteral("title"), item.title }, { QStringLiteral("itemType"), item.itemType } });
    }
    emit entriesUpdated(reset);
    emit changed();
}

void CollectionEditingController::removeEntry(const QString& entryId)
{
    mutate(entryId, 0);
}
void CollectionEditingController::moveEntry(const QString& entryId, int offset)
{
    if (offset && offset > -MaximumEntries && offset < MaximumEntries)
        mutate(entryId, offset);
}
void CollectionEditingController::moveToBottom(const QString& entryId)
{
    mutate(entryId, MaximumEntries);
}

void CollectionEditingController::queueEdit(const QString& containerId, std::function<void()> start)
{
    auto& edits = m_edits[containerId];
    edits.append(start);
    const bool first = edits.size() == 1;
    if (containerId == m_containerId)
        emit changed();
    if (first)
        start();
}

void CollectionEditingController::finishEdit(const QString& containerId, bool reload)
{
    auto edits = m_edits.find(containerId);
    edits->removeFirst();
    if (!edits->isEmpty()) {
        const auto next = edits->constFirst();
        next();
        return;
    }
    m_edits.erase(edits);
    if (!reload || containerId != m_containerId)
        return;
    // Whatever the editor has, or is reading, is the list before the edit.
    ++m_generation;
    m_busy = false;
    beginLoad(true);
}

void CollectionEditingController::removeItem(const QString& containerId, const QString& itemId, const QString& entryId)
{
    queueEdit(containerId, [this, containerId, itemId, entryId] {
        Async::runScoped(
            this, removal(containerId, itemId, entryId),
            [this, containerId] {
                finishEdit(containerId, true);
                emit toastRequested(tr("Entry removed."), false);
            },
            [this, containerId](const std::exception_ptr& error) {
                finishEdit(containerId, true);
                const QString code = exceptionMessage(error);
                emit toastRequested(isRefusal(code) ? tr("This account cannot remove entries from this list.")
                        : code == QStringLiteral("repeated_entry")
                        ? tr("This title is in the list more than once. Use Manage entries to choose which one to "
                             "remove.")
                        : code == QStringLiteral("missing_entry") ? tr("This title is no longer in the list.")
                        : code == QStringLiteral("unconfirmed_removal")
                        ? tr("The removal could not be confirmed. Check the list before trying again.")
                        : tr("The list could not be read, so nothing was removed."),
                    true);
            },
            "collection removal");
    });
}

QCoro::Task<void> CollectionEditingController::removal(QString container, QString itemId, QString entryId)
{
    QPointer<CollectionEditingController> guard(this);
    const auto info = co_await m_sources->collectionCall(container, QStringLiteral("collectionInfo"), {}, EditScope);
    if (!guard)
        co_return;
    if (!listInfo(info).removable)
        throw std::runtime_error("permission_denied");
    if (entryId.isEmpty()) {
        entryId = co_await findEntry(container, itemId);
        if (!guard)
            co_return;
    }
    QVariantMap args { { QStringLiteral("entryId"), entryId } };
    const char *failure = nullptr;
    try {
        co_await m_sources->collectionCall(container, QStringLiteral("collectionRemove"), std::move(args), EditScope);
    } catch (const std::exception& error) {
        failure = isRefusal(QString::fromUtf8(error.what())) ? "permission_denied" : "unconfirmed_removal";
    }
    if (!guard)
        co_return;
    // Without a reply the entry may still be gone, so the listing asks again either way.
    m_sources->collectionChanged(container);
    if (failure)
        throw std::runtime_error(failure);
}

QCoro::Task<QString> CollectionEditingController::findEntry(QString container, QString itemId)
{
    QPointer<CollectionEditingController> guard(this);
    QString found;
    EntryReader reader;
    while (!reader.exhausted) {
        reader.requireRoom();
        const auto page = co_await m_sources->collectionEntries(container, reader.cursor, EditScope);
        if (!guard)
            throw std::runtime_error("cancelled");
        reader.accept(page);
        for (const auto& item : page.items) {
            if (item.id != itemId)
                continue;
            if (!found.isEmpty())
                throw std::runtime_error("repeated_entry");
            found = item.playlistItemId;
        }
    }
    if (found.isEmpty())
        throw std::runtime_error("missing_entry");
    co_return found;
}

void CollectionEditingController::mutate(const QString& entryId, int direction)
{
    if (busy() || indexOf(entryId) < 0 || (direction == 0 ? !m_removable : !m_movable))
        return;
    m_selected = entryId;
    m_busy = true;
    m_problem.clear();
    const auto generation = ++m_generation;
    queueEdit(m_containerId, [this, container = m_containerId, generation, entryId, direction] {
        // It reads the list again itself, unless the editor was closed under it.
        Async::runScoped(
            this, mutation(generation, entryId, direction),
            [this, container, generation] {
                finishEdit(container, generation != m_generation);
                finish(generation);
            },
            [this, container, generation](const std::exception_ptr&) {
                finishEdit(container, generation != m_generation);
                fail(generation, true);
            },
            "collection mutation");
    });
}

QCoro::Task<void> CollectionEditingController::mutation(quint64 generation, QString entryId, int direction)
{
    QPointer<CollectionEditingController> guard(this);
    const int from = indexOf(entryId);
    const bool bottom = direction == MaximumEntries;
    int destination = from + direction;
    if (destination >= int(m_entries.size()) && !m_reader.exhausted) {
        // Both provider modes accept a single move. Only read as far as
        // its anchor, or through the last page for Move to bottom.
        co_await load(generation, false, destination + 1);
        if (!guard || generation != m_generation)
            co_return;
    }
    if (bottom) {
        destination = int(m_entries.size()) - 1;
        if (destination == from)
            co_return;
    }
    if (from < 0 || (direction != 0 && (destination < 0 || destination >= int(m_entries.size()))))
        co_return;
    const QString container = m_containerId;
    const int desired = std::max(1, int(m_entries.size()));
    QVariantMap args { { QStringLiteral("entryId"), entryId } };
    if (direction != 0) {
        args.insert(QStringLiteral("index"), destination);
        // Both forms describe the destination AFTER removing the moving row.
        const int predecessor = direction < 0 ? destination - 1 : destination;
        // An invalid QVariant becomes JS undefined; the wire contract requires null.
        args.insert(QStringLiteral("afterEntryId"),
            predecessor < 0 ? QVariant::fromValue(nullptr) : QVariant(m_entries[size_t(predecessor)].playlistItemId));
    }
    bool uncertain = false;
    bool permissionDenied = false;
    try {
        co_await m_sources->collectionCall(container,
            direction == 0 ? QStringLiteral("collectionRemove") : QStringLiteral("collectionMove"), std::move(args),
            EditScope);
    } catch (const std::exception& error) {
        uncertain = true;
        permissionDenied = isRefusal(QString::fromUtf8(error.what()));
    }
    if (!guard)
        co_return;
    m_sources->collectionChanged(container);
    if (!guard || generation != m_generation)
        co_return;
    // Re-read permissions as well as rows after success, 403, disappearance or
    // an uncertain transport error. Never retry a mutation automatically.
    co_await load(generation, true, desired);
    if (!guard || generation != m_generation)
        co_return;
    if (uncertain)
        m_problem = permissionDenied ? tr("This account does not have permission to make that change.")
                                     : tr("Could not confirm the change. The list has been refreshed.");
}

} // namespace Spool
