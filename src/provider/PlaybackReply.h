#pragma once

#include <QVariantMap>
#include <QtTypes>

#include <optional>

namespace Spool {

// What a source says it holds for one item, in a report's answer or a
// `changed` event. An absent field says nothing.
struct UserState {
    std::optional<bool> played {};
    std::optional<bool> favorite {};
    std::optional<qint64> resumeTicks {};
    // -1 keeps a container's count unknown without inventing one from childCount.
    std::optional<int> unplayedCount {};
};

// A source's answer to a playback report. A source with nothing to say
// answers with an empty one.
struct PlaybackReply {
    // The source ended this play: a ProviderIssue saying why.
    std::optional<QVariantMap> ended;
    std::optional<UserState> userState;
};

// Nothing when the value is not an object, when a field Spool reads has the
// wrong type, or when it holds none of them.
std::optional<UserState> decodeUserState(const QVariant& value);
PlaybackReply decodePlaybackReply(const QVariantMap& reply);

} // namespace Spool
