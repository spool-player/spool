#pragma once

#include "HomeModelControllerTestAccess.h"
#include "app/SearchController.h"
#include "models/LibraryListModel.h"
#include "models/MovieGridModel.h"
#include "provider/ItemStateLedger.h"

#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QSet>

#include <stdexcept>
#include <utility>

// Home's Live TV hooks. Only libraries whose ID says so belong to an account
// offering it.
class HomeLiveTvFixture final : public QObject {
    Q_OBJECT
    Q_PROPERTY(Spool::MovieGridModel *onNow READ onNow CONSTANT)
    Q_PROPERTY(bool liveTv READ liveTv NOTIFY changed)
    Q_PROPERTY(QString accountId MEMBER m_accountId NOTIFY changed)

public:
    Spool::MovieGridModel *onNow()
    {
        return &m_onNow;
    }
    bool liveTv() const
    {
        return false;
    }
    Q_INVOKABLE void refreshOnNow(int = 24) { }
    Q_INVOKABLE bool offers(const QString& id) const
    {
        return id.endsWith(QStringLiteral(":live"));
    }

signals:
    void changed();

private:
    Spool::MovieGridModel m_onNow { nullptr };
    QString m_accountId;
};

class HomeSearchFixture final : public QObject, public Spool::SearchSource {
    Q_OBJECT
    Q_PROPERTY(QVariantList accounts MEMBER accounts NOTIFY accountsChanged)
    Q_PROPERTY(bool offline MEMBER offline NOTIFY accountsChanged)
    Q_PROPERTY(bool serversUnavailable MEMBER serversUnavailable NOTIFY accountsChanged)
    Q_PROPERTY(bool restored MEMBER restored NOTIFY restoredChanged)
    Q_PROPERTY(bool hasAccounts READ hasAccounts CONSTANT)
    Q_PROPERTY(bool multipleSources READ multipleSources CONSTANT)

public:
    Q_SIGNAL void accountsChanged();
    QVariantList accounts;
    Q_SIGNAL void restoredChanged();
    bool restored = false;
    bool offline = false;
    bool serversUnavailable = false;
    Q_INVOKABLE void tryToConnect()
    {
        offline = false;
        emit accountsChanged();
    }
    Q_INVOKABLE void retryServers()
    {
        serversUnavailable = false;
        emit accountsChanged();
    }
    Q_INVOKABLE void showDownloads()
    {
        Spool::LibraryItem library;
        library.id = Spool::SourceHub::scoped("spool-downloads", "lib");
        library.name = "Downloads";
        library.collectionType = "movies";
        m_libraries.setLibraries({ library });
        Spool::HomeModelControllerTestAccess::setLatest(
            m_home, library, { movie("The Last Train"), movie("Summer Rain"), movie("Midnight Sun") });
    }
    Q_INVOKABLE void startDownload()
    {
        auto item = movie("Summer Rain");
        item.resumeTicks = 300000000;
        item.runtimeTicks = 900000000;
        m_home.resumeItems()->setMovies({ item });
    }
    Q_INVOKABLE void setResume(const QStringList& ids)
    {
        std::vector<Spool::MovieItem> items;
        for (const QString& id : ids)
            items.push_back(movie(id));
        m_home.resumeItems()->setMovies(std::move(items));
    }
    Q_INVOKABLE void clearDownloads()
    {
        offline = serversUnavailable = false;
        m_home.resumeItems()->clear();
        m_libraries.clear();
        Spool::HomeModelControllerTestAccess::clearLatest(m_home);
        emit accountsChanged();
    }
    bool hasAccounts() const
    {
        return true;
    }
    bool multipleSources() const
    {
        return false;
    }
    Q_INVOKABLE QVariantMap originOf(const QString&) const
    {
        return {};
    }
    Q_INVOKABLE QString accountOf(const QString& id) const
    {
        return id.section(QLatin1Char(':'), 0, 0);
    }
    Q_INVOKABLE QStringList alternatesOf(const QString&) const
    {
        return {};
    }

    void expose(QQmlEngine *engine)
    {
        auto *context = engine->rootContext();
        context->setContextProperty("HomeSearchFixture", this);
        context->setContextProperty("Home", &m_home);
        context->setContextProperty("Search", &m_search);
        context->setContextProperty("Libraries", &m_libraries);
        context->setContextProperty("Providers", this);
        context->setContextProperty("Sources", this);
        context->setContextProperty("LiveTv", &m_liveTv);
        context->setContextProperty("ProviderCapabilities", &m_liveTv);
    }

    Q_INVOKABLE void setLoading(bool loading)
    {
        m_home.setLibrariesLoading(loading);
    }

    Q_INVOKABLE void setSettled(bool settled)
    {
        Spool::HomeModelControllerTestAccess::setSettled(m_home, settled);
    }

    Q_INVOKABLE void setFailedRows(const QVariantMap& rows)
    {
        Spool::HomeModelControllerTestAccess::setFailedRows(m_home, rows);
    }

    Q_INVOKABLE void prepare(bool populated)
    {
        m_hasSuggestions = populated;
        m_failOnce = true;
        m_search.reset();
        m_search.clear();
        if (!populated) {
            m_libraries.clear();
            return;
        }
        refreshLibraries();
    }

    Q_INVOKABLE void refreshLibraries()
    {
        std::vector<Spool::LibraryItem> libraries(2);
        libraries[0].id = QStringLiteral("fixture:movies");
        libraries[0].name = QStringLiteral("Movies");
        libraries[1].id = QStringLiteral("fixture:series");
        libraries[1].name = QStringLiteral("Series");
        m_libraries.setLibraries(libraries);
    }

    Q_INVOKABLE int objectCount(QObject *root) const
    {
        QSet<QObject *> seen;
        collectObjects(root, seen);
        return seen.size();
    }

private:
    static void collectObjects(QObject *object, QSet<QObject *>& seen)
    {
        if (!object || seen.contains(object))
            return;
        seen.insert(object);
        for (QObject *child : object->children())
            collectObjects(child, seen);
        // A view can visually parent delegates without owning them as QObjects.
        if (auto *item = qobject_cast<QQuickItem *>(object))
            for (QQuickItem *child : item->childItems())
                collectObjects(child, seen);
    }

    bool signedIn() const override
    {
        return true;
    }

    QCoro::Task<std::vector<Spool::MovieItem>> searchItems(QString query, int) override
    {
        if (query == QStringLiteral("retry") && std::exchange(m_failOnce, false))
            throw std::runtime_error("fixture search failure");
        if (query == QStringLiteral("empty"))
            co_return std::vector<Spool::MovieItem> {};
        std::vector<Spool::MovieItem> results { movie(QStringLiteral("one")), movie(QStringLiteral("two")) };
        if (query == QStringLiteral("results")) {
            auto series = movie(QStringLiteral("series"));
            series.itemType = QStringLiteral("Series");
            results.push_back(std::move(series));
        }
        co_return results;
    }

    QCoro::Task<std::vector<Spool::MovieItem>> fetchSearchSuggestions(int) override
    {
        if (!m_hasSuggestions)
            co_return std::vector<Spool::MovieItem> {};
        co_return std::vector<Spool::MovieItem> { movie(QStringLiteral("suggestion")) };
    }

    static Spool::MovieItem movie(const QString& id)
    {
        Spool::MovieItem item;
        item.id = id;
        item.title = id;
        item.itemType = QStringLiteral("Movie");
        return item;
    }

    bool m_hasSuggestions = false;
    bool m_failOnce = true;
    Spool::LibraryListModel m_libraries;
    Spool::ItemStateLedger m_itemStates;
    Spool::HomeModelController m_home { nullptr, nullptr, &m_itemStates, nullptr, m_libraries };
    Spool::SearchController m_search { this, &m_itemStates, nullptr };
    HomeLiveTvFixture m_liveTv;
};
