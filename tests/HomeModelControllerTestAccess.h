#pragma once

#include "app/HomeModelController.h"

namespace Spool {
// Wait for the disk read itself rather than for an unrelated query after it.
struct HomeModelControllerTestAccess {
    static QCoro::Task<void> loadCachedPayload(HomeModelController& home)
    {
        return home.loadCachedPayloadAsync();
    }

    static void clearLatest(HomeModelController& home)
    {
        home.updateLatestLibraryRows({});
        emit home.latestLibraryRowsChanged();
    }

    static void setLatest(HomeModelController& home, LibraryItem library, std::vector<MovieItem> items)
    {
        home.updateLatestLibraryRows({ { 0, std::move(library), std::move(items) } });
        emit home.latestLibraryRowsChanged();
    }

    static void setSettled(HomeModelController& home, bool settled)
    {
        home.m_settled = settled;
        emit home.loadingChanged();
    }

    static void setFailedRows(HomeModelController& home, const QVariantMap& rows)
    {
        home.m_failedRows = rows;
        emit home.latestLibraryRowsChanged();
    }
};
}
