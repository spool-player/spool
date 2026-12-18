#pragma once
#include "media/MediaTypes.h"
#include <QCoroTask>

namespace Spool {
struct SubtitleQuery {
    QString itemId, variantId;
    QStringList languages;
    QVariantMap prefer;
};

struct SubtitleChoice {
    QString itemId, variantId, candidateId, pending;
};

struct SubtitleResults {
    QVariantList candidates;
    bool incomplete = false;
};

struct SubtitleResult {
    MediaStreamInfo track;
    bool saved = false;
    QString pending;
    int retryAfterMs = 1500;
};

class SubtitleSource {
public:
    virtual ~SubtitleSource() = default;
    virtual QCoro::Task<SubtitleResults> searchSubtitles(SubtitleQuery request, QString scope) = 0;
    virtual QCoro::Task<SubtitleResult> downloadSubtitle(SubtitleChoice request, QString scope) = 0;
};

QString subtitleLanguage(QString code);
SubtitleResults decodeSubtitleResults(const QVariantMap& result);
bool decodeSubtitleFetch(const QVariantMap& stream, MediaStreamInfo& info);
} // namespace Spool
