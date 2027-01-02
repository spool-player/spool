#pragma once

#include "MpvOptionProfile.h"

#include <QUrl>
#include <QVariantList>

extern "C" {
#include <mpv/client.h>
}

namespace Spool::MpvTransport {

int configure(mpv_handle *handle, const PlaybackSession& session, const MpvOptionProfile::StreamingOptions& options,
    const QUrl& origin, const QVariantList& samples, qint64 epoch, uint64_t replyId,
    decltype(&mpv_set_property_async) writeProperty = mpv_set_property_async);

} // namespace Spool::MpvTransport
