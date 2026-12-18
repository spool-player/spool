#pragma once
#include "media/MediaTypes.h"
#include <QCoroTask>

namespace Spool {
class ProviderRegistry;
class TlsTrustController;

struct SubtitleFetch {
    QString accountId, itemId, variantId, candidateId;
    MediaStreamInfo track;
};

class SubtitleFetcher {
public:
    static QCoro::Task<QString> fetch(ProviderRegistry *registry, TlsTrustController *trust, SubtitleFetch request,
        QString scope, QString root = {}, int budgetMs = 15000);
};
}
