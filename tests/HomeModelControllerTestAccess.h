#pragma once

#include "app/HomeModelController.h"

namespace Spool {
// Wait for the disk read itself rather than for an unrelated query after it.
struct HomeModelControllerTestAccess {
    static QCoro::Task<void> loadCachedPayload(HomeModelController& home)
    {
        return home.loadCachedPayloadAsync();
    }

    static void setFailedRows(HomeModelController& home, const QVariantMap& rows)
    {
        home.m_failedRows = rows;
        emit home.latestLibraryRowsChanged();
    }
};
}
