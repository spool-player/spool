#pragma once

#include "app/ArtworkImageProvider.h"
#include "app/ArtworkService.h"
#include "app/BrowseSessionController.h"
#include "common/HomeNetwork.h"
#include "models/LibraryListModel.h"
#include "models/MovieGridModel.h"
#include "provider/ArtworkSource.h"
#include "provider/ItemStateLedger.h"
#include <QBuffer>
#include <QImage>
#include <QQmlContext>
#include <QQmlEngine>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrlQuery>

#include <algorithm>
#include <memory>
#include <vector>

class ArtworkIntegration final : public QObject, public Spool::ArtworkSource {
    Q_OBJECT
    Q_PROPERTY(QStringList requestedItems MEMBER requestedItems NOTIFY requestsChanged)
    Q_PROPERTY(bool multipleSources READ multipleSources CONSTANT)
public:
    bool multipleSources() const
    {
        return false;
    }

    ArtworkIntegration()
        : artwork(directory.path(), 32 * 1024 * 1024, 16 * 1024 * 1024, 1, nullptr)
    {
        QImage image(32, 18, QImage::Format_RGB32);
        image.fill(QColor(30, 180, 70));
        QBuffer encoded(&png);
        if (!encoded.open(QIODevice::WriteOnly) || !image.save(&encoded, "PNG"))
            qFatal("Artwork fixture could not encode its image");
        if (!server.listen(QHostAddress::LocalHost))
            qFatal("Artwork fixture could not listen");
        Spool::HomeNetwork::setApprovedServers({ QUrl(QStringLiteral("http://127.0.0.1")) });
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (auto *socket = server.nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::readyRead, socket, [this, socket] {
                    if (socket->property("answered").toBool())
                        return;
                    const QByteArray request = socket->property("request").toByteArray() + socket->readAll();
                    if (!request.contains("\r\n\r\n")) {
                        socket->setProperty("request", request);
                        return;
                    }
                    socket->setProperty("answered", true);
                    const auto target = QUrl(QString::fromUtf8(request.split(' ').value(1)));
                    requestedItems.push_back(QUrlQuery(target).queryItemValue("owner"));
                    emit requestsChanged();
                    QByteArray body = png;
                    if (requestedItems.last().startsWith("playback-"))
                        body.append(QByteArray(1024 * 1024, '\0'));
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: "
                        + QByteArray::number(body.size())
                        + "\r\nCache-Control: public, max-age=3600\r\nConnection: close\r\n\r\n" + body);
                    socket->disconnectFromHost();
                });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            }
        });
        Spool::MovieItem item;
        item.id = "01234567:movie";
        item.title = "Example movie";
        item.itemType = "Movie";
        item.posterTag = "poster";
        item.thumbTag = "thumb";
        item.thumbItemId = "01234567:owner";
        item.backdropTag = "backdrop";
        item.backdropItemId = "01234567:backdrop-owner";
        item.seriesId = "01234567:series";
        item.seriesPrimaryImageTag = "series-poster";
        Spool::PersonItem person;
        person.id = "01234567:person";
        person.name = "Elena Rostova";
        person.type = "Actor";
        person.role = "Commander";
        person.imageTag = "portrait";
        item.people = { person };
        model.setMovies({ item });
        artwork.setLowMemory(true);
        artwork.setSource(this);
        qmlRegisterSingletonInstance("Spool", 1, 0, "Art", &artwork);
    }
    Q_INVOKABLE void setOffline(bool offline)
    {
        artwork.setOffline(offline);
    }
    Q_INVOKABLE QString playbackPoster(int index) const
    {
        return QStringLiteral("image://artwork/")
            + QString::fromLatin1(QUrl::toPercentEncoding(
                QStringLiteral("http://127.0.0.1:%1/green.png?owner=playback-%2").arg(server.serverPort()).arg(index)));
    }
    QString imageUrl(const ImageRequest& request) const override
    {
        // As a source with artwork headers has it: no address Qt can load.
        if (request.itemId.startsWith("01234567:protected-") && !request.tag.isEmpty())
            return QStringLiteral("spool-artwork://account-01234567/image/") + request.itemId.mid(9);
        if ((request.imageType == "Primary" && request.itemId == "01234567:movie" && request.tag == "poster")
            || (request.imageType == "Thumb" && request.itemId == "01234567:owner" && request.tag == "thumb")
            || (request.imageType == "Backdrop" && request.itemId == "01234567:backdrop-owner"
                && request.tag == "backdrop")
            || (request.imageType == "Primary" && request.itemId == "01234567:series" && request.tag == "series-poster")
            || (request.imageType == "Primary" && request.itemId == "01234567:person" && request.tag == "portrait")
            || (request.imageType == "Primary" && request.itemId.startsWith("01234567:library-"))
            || (request.itemId.startsWith("01234567:detail-") && !request.tag.isEmpty()))
            return QStringLiteral("http://127.0.0.1:%1/green.png?kind=%2&owner=%3&w=%4&q=%5")
                .arg(server.serverPort())
                .arg(request.imageType, request.itemId)
                .arg(request.maxWidth)
                .arg(request.quality);
        return {};
    }
    ImageResource resolveImage(const QUrl& url) const override
    {
        return { QUrl(QStringLiteral("http://127.0.0.1:%1/green.png?owner=%2")
                         .arg(server.serverPort())
                         .arg(url.path().section(QLatin1Char('/'), -1))),
            "Authorization: fixture\n", true };
    }
    static std::vector<Spool::MovieItem> libraryItems(int count)
    {
        std::vector<Spool::MovieItem> items;
        for (int i = 0; i < count; ++i) {
            Spool::MovieItem item;
            item.id = QStringLiteral("01234567:library-%1").arg(i);
            item.title = QStringLiteral("Movie %1").arg(i);
            item.itemType = "Movie";
            item.posterTag = "poster";
            items.push_back(std::move(item));
        }
        return items;
    }
    Q_INVOKABLE void prepareLibrary(QObject *window, QObject *settings)
    {
        dense = std::make_unique<Spool::BrowseSessionController>(&ledger, nullptr);
        const Spool::LibraryItem library { "01234567:dense", "Movies", "movies", {} };
        dense->enterLibrary(library, QStringLiteral("test-artwork"));
        replaceLibrary(300);
        exposeBrowse(dense.get(), window, settings);
    }
    // The dense library's one page becomes its first `count` titles.
    Q_INVOKABLE void replaceLibrary(int count)
    {
        dense->setPage({ libraryItems(count), count, 0, count }, QStringLiteral("dense"), false);
    }
    // A row model of the first `count` library titles, of which the first
    // `resumable` are part watched, replacing what it held.
    Q_INVOKABLE QObject *fillRowModel(int count, int resumable)
    {
        auto items = libraryItems(count);
        for (int i = 0; i < resumable; ++i) {
            items[static_cast<size_t>(i)].runtimeTicks = 600'000'000;
            items[static_cast<size_t>(i)].resumeTicks = 280'000'000;
        }
        QQmlEngine::setObjectOwnership(&rowModel, QQmlEngine::CppOwnership);
        rowModel.setMovies(std::move(items));
        return &rowModel;
    }
    // Continue Watching drops what is no longer resumable this way.
    Q_INVOKABLE void removeUnresumableRows()
    {
        rowModel.removeUnresumable();
    }
    // A name-sorted library of `rows` titles behind a server that answers
    // each block `latencyMs` later, through the real browse controller: the
    // sparse model, block scheduling, letter index and seek the page uses.
    Q_INVOKABLE QObject *prepareSparseLibrary(
        QObject *sources, QObject *window, QObject *settings, int rows, int latencyMs)
    {
        sparseTitles.clear();
        for (int i = 0; i < rows; ++i) {
            // Skewed like a real library: lots of S, T and M, few Q and X.
            static const char *const starts[] = { "S", "S", "T", "M", "B", "A", "C", "D", "H", "L", "P", "R", "W", "F",
                "G", "N", "K", "J", "E", "I", "O", "V", "Y", "Z", "U", "1" };
            const QString title = QString::fromLatin1(starts[(i * 7919) % 26])
                + QStringLiteral("ample %1").arg((i * 104729) % 1000003, 7, 10, QLatin1Char('0'));
            sparseTitles.push_back(title);
        }
        std::sort(sparseTitles.begin(), sparseTitles.end(),
            [](const QString& a, const QString& b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
        sparse = std::make_unique<Spool::BrowseSessionController>(&ledger, nullptr);
        blockRequests = 0;
        QObject::connect(
            sparse.get(), &Spool::BrowseSessionController::blockRequested, this, [this, latencyMs](int start) {
                ++blockRequests;
                QTimer::singleShot(latencyMs, this,
                    [this, start] { sparse->applyBlock(start, sparsePage(start), sparse->cacheKey()); });
            });
        QObject::connect(sparse.get(), &Spool::BrowseSessionController::indexRequested, this, [this, latencyMs] {
            QTimer::singleShot(latencyMs, this, [this] { sparse->setExactIndex({}, sparse->cacheKey()); });
        });
        Spool::LibraryItem library;
        library.id = QStringLiteral("01234567:library");
        library.name = QStringLiteral("Films");
        library.collectionType = QStringLiteral("movies");
        sparseLibraries.setLibraries({ library });
        sparse->enterLibrary(
            library, QStringLiteral("test-artwork"), { { QStringLiteral("sortBy"), QStringLiteral("SortName") } });
        sparse->setPage(sparsePage(0), QStringLiteral("profile:library"), false);
        QQmlEngine::setObjectOwnership(sparse.get(), QQmlEngine::CppOwnership);
        QQmlEngine::setObjectOwnership(sparse->items(), QQmlEngine::CppOwnership);
        requestedItems.clear();
        engine->rootContext()->setContextProperty("Browse", sparse.get());
        engine->rootContext()->setContextProperty("Libraries", &sparseLibraries);
        engine->rootContext()->setContextProperty("Sources", sources);
        engine->rootContext()->setContextProperty("NativeWindow", window);
        engine->rootContext()->setContextProperty("Settings", settings);
        return sparse.get();
    }
    // Stands `object` in for the app's singleton of that name.
    Q_INVOKABLE void install(const QString& name, QObject *object)
    {
        engine->rootContext()->setContextProperty(name, object);
    }
    // A playlist of `rows` titles read 50 at a time from a cursor: a listing
    // with no way to jump ahead. answerPagedList() delivers each page.
    Q_INVOKABLE QObject *preparePagedList(QObject *window, QObject *settings, int rows)
    {
        paged = std::make_unique<Spool::BrowseSessionController>(&ledger, nullptr);
        pagedRows = rows;
        QObject::connect(paged.get(), &Spool::BrowseSessionController::moreItemsRequested, this, [this] {
            paged->setLoadingMore(true);
            pagedRequest = paged->nextStartIndex();
        });
        Spool::MovieItem playlist;
        playlist.id = QStringLiteral("01234567:list");
        playlist.title = QStringLiteral("Road trip");
        playlist.itemType = QStringLiteral("Playlist");
        paged->enterItem(playlist);
        exposeBrowse(paged.get(), window, settings);
        reloadPagedList(false);
        return paged.get();
    }
    // Every film a search finds, from servers that answer when told to:
    // answerSearch() is all there is so far.
    Q_INVOKABLE QObject *prepareSearch(QObject *window, QObject *settings)
    {
        paged = std::make_unique<Spool::BrowseSessionController>(&ledger, nullptr);
        openSearch();
        exposeBrowse(paged.get(), window, settings);
        return paged.get();
    }
    Q_INVOKABLE void openSearch()
    {
        paged->enterSearch(&searchSource, QStringLiteral("film"), QStringLiteral("movies"), QStringLiteral("Movies"));
    }
    Q_INVOKABLE void answerSearch(const QStringList& ids)
    {
        Spool::SearchSource::Results results;
        results.answered = results.partial = true;
        for (const QString& id : ids) {
            Spool::MovieItem item;
            item.id = item.title = id;
            item.itemType = QStringLiteral("Movie");
            results.value.push_back(item);
        }
        searchSource.update(results);
    }
    // Another list, whose first page may still be known.
    Q_INVOKABLE void openPagedList(const QString& id, int rows, bool known)
    {
        Spool::MovieItem playlist;
        playlist.id = id;
        playlist.title = id;
        playlist.itemType = QStringLiteral("Playlist");
        paged->enterItem(playlist);
        pagedRows = rows;
        if (known) {
            paged->resetPaging(QStringLiteral("list"));
            Spool::PagedMovieItems page;
            page.items = libraryItems(rows);
            page.limit = rows;
            page.exhausted = true;
            paged->setPage(page, QStringLiteral("list"), false);
        } else {
            reloadPagedList(false);
        }
    }
    // A listing told apart from the last one by nothing it shows.
    Q_INVOKABLE void openTwin(const QString& kind, const QString& id)
    {
        if (kind == QLatin1String("genre")) {
            paged->enterNamedCollection(kind, QStringLiteral("Drama"), QStringLiteral("movies"), id);
        } else {
            Spool::MovieItem folder;
            folder.id = id;
            folder.title = QStringLiteral("Disc 1");
            folder.itemType = QStringLiteral("Folder");
            paged->enterItem(folder);
        }
        reloadPagedList(false);
    }
    // As AppController opens the listing again, or refreshes it in place.
    Q_INVOKABLE void reloadPagedList(bool inPlace)
    {
        if (inPlace) {
            paged->beginRefresh();
        } else {
            paged->resetPaging(QStringLiteral("list"));
            paged->clear();
            paged->setLoadingMore(true);
        }
        pagedRequest = 0;
    }
    Q_INVOKABLE bool pagedListWaits() const
    {
        return pagedRequest >= 0;
    }
    // Delivers the page asked for last.
    Q_INVOKABLE void answerPagedList()
    {
        if (pagedRequest < 0)
            return;
        const int start = std::exchange(pagedRequest, -1);
        const auto all = libraryItems(pagedRows);
        const int end = std::min(pagedRows, start + 50);
        Spool::PagedMovieItems page;
        page.items.assign(all.begin() + start, all.begin() + end);
        page.startIndex = start;
        page.limit = 50;
        page.exhausted = end >= pagedRows;
        if (!page.exhausted)
            page.nextCursor = QString::number(end);
        paged->setPage(page, QStringLiteral("list"), start > 0);
    }
    Q_INVOKABLE void setPagedRows(int rows)
    {
        pagedRows = rows;
    }
    Q_INVOKABLE void setSparsePlayed(const QString& itemId, bool played)
    {
        sparse->items()->applyUserState(itemId, { .played = played });
    }
    Q_INVOKABLE int sparseBlockRequests() const
    {
        return blockRequests;
    }
    Q_INVOKABLE void switchSparseLibrary(const QString& id, const QString& name)
    {
        if (!sparse)
            return;
        Spool::LibraryItem library;
        library.id = id;
        library.name = name;
        library.collectionType = QStringLiteral("movies");
        sparse->enterLibrary(
            library, QStringLiteral("test-artwork"), { { QStringLiteral("sortBy"), QStringLiteral("SortName") } });
        sparse->setPage(sparsePage(0), QStringLiteral("profile:") + id, false);
    }
    Q_INVOKABLE void clearSparseItems()
    {
        if (sparse)
            sparse->clear();
    }
    Q_INVOKABLE void setSparseMediaInfo(int row, bool hasMedia)
    {
        if (!sparse || row < 0 || row >= sparse->rowCount())
            return;
        Spool::MovieItem item = sparse->itemAt(row);
        if (hasMedia) {
            item.runtimeTicks = 5400LL * 10000000LL;
            item.premiereDate = QStringLiteral("2025-06-15T00:00:00Z");
            Spool::MediaStreamInfo video;
            video.type = QStringLiteral("Video");
            video.codec = QStringLiteral("hevc");
            video.width = 3840;
            video.height = 2160;
            Spool::MediaSourceInfo source;
            source.streams = { video };
            item.mediaSources = { source };
        } else {
            item.runtimeTicks = 0;
            item.premiereDate.clear();
            item.mediaSources.clear();
        }
        sparse->items()->replaceMovie(row, item);
    }
    Q_INVOKABLE bool sparseRowLoaded(int row) const
    {
        return sparse && sparse->items()->isLoaded(row);
    }
    Spool::PagedMovieItems sparsePage(int start) const
    {
        Spool::PagedMovieItems page;
        page.startIndex = start;
        page.limit = 100;
        page.totalRecordCount = static_cast<int>(sparseTitles.size());
        page.seekable = true;
        const int end = std::min(page.totalRecordCount, start + 100);
        for (int row = start; row < end; ++row) {
            Spool::MovieItem item;
            item.id = QStringLiteral("01234567:library-%1").arg(row);
            item.title = sparseTitles[static_cast<size_t>(row)];
            item.itemType = QStringLiteral("Movie");
            item.posterTag = QStringLiteral("poster");
            page.items.push_back(std::move(item));
        }
        page.exhausted = end >= page.totalRecordCount;
        if (!page.exhausted)
            page.nextCursor = QString::number(end);
        return page;
    }
    void expose(QQmlEngine *engine)
    {
        engine->rootContext()->setContextProperty("ArtworkModel", &model);
        this->engine = engine;
        engine->rootContext()->setContextProperty("ArtworkFixture", this);
        engine->addImageProvider("artwork", new Spool::ArtworkImageProvider(&artwork));
    }
signals:
    void requestsChanged();

public:
    struct LateSearch final : Spool::SearchSource {
        bool signedIn() const override
        {
            return true;
        }
        QCoro::Task<std::vector<Spool::MovieItem>> searchItems(QString, int) override
        {
            co_return {};
        }
        QCoro::Task<std::vector<Spool::MovieItem>> fetchSearchSuggestions(int) override
        {
            co_return {};
        }
        QCoro::Task<void> searchProgressively(QString, int, SearchUpdate next, bool, QString) override
        {
            update = std::move(next);
            co_return;
        }
        SearchUpdate update;
    };

    void exposeBrowse(Spool::BrowseSessionController *browse, QObject *window, QObject *settings)
    {
        QQmlEngine::setObjectOwnership(browse, QQmlEngine::CppOwnership);
        QQmlEngine::setObjectOwnership(browse->items(), QQmlEngine::CppOwnership);
        requestedItems.clear();
        engine->rootContext()->setContextProperty("Browse", browse);
        engine->rootContext()->setContextProperty("Libraries", &libraries);
        engine->rootContext()->setContextProperty("Sources", this);
        engine->rootContext()->setContextProperty("NativeWindow", window);
        engine->rootContext()->setContextProperty("Settings", settings);
    }

    Spool::LibraryListModel libraries;
    Spool::ItemStateLedger ledger;
    LateSearch searchSource;
    std::unique_ptr<Spool::BrowseSessionController> dense;
    QQmlEngine *engine = nullptr;
    QStringList requestedItems;
    QTemporaryDir directory;
    Spool::MovieGridModel model { nullptr };
    Spool::MovieGridModel rowModel { nullptr };
    Spool::ArtworkService artwork;
    QTcpServer server;
    QByteArray png;
    std::vector<QString> sparseTitles;
    Spool::LibraryListModel sparseLibraries;
    std::unique_ptr<Spool::BrowseSessionController> sparse;
    int blockRequests = 0;
    std::unique_ptr<Spool::BrowseSessionController> paged;
    int pagedRows = 0;
    int pagedRequest = -1;
};
