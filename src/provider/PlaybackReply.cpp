#include "provider/PlaybackReply.h"

#include "provider/ProviderIssue.h"

#include <QCoreApplication>
#include <algorithm>
#include <cmath>
#include <limits>

namespace Spool {
namespace {

    constexpr double kMaximumSafeInteger = 9007199254740991.0;

    std::optional<qint64> ticks(const QVariant& value)
    {
        if (value.metaType().id() == QMetaType::QString) {
            const QString decimal = value.toString();
            bool ok = !decimal.isEmpty() && decimal.size() <= 19
                && std::all_of(decimal.begin(), decimal.end(), [](QChar c) { return c >= u'0' && c <= u'9'; });
            const qint64 result = ok ? decimal.toLongLong(&ok) : 0;
            return ok ? std::optional(result) : std::nullopt;
        }
        const int type = value.metaType().id();
        if (type != QMetaType::Double && type != QMetaType::Int && type != QMetaType::LongLong)
            return std::nullopt;
        const double number = value.toDouble();
        if (!std::isfinite(number) || number < 0 || number > kMaximumSafeInteger || std::trunc(number) != number)
            return std::nullopt;
        return static_cast<qint64>(number);
    }

    // As JavaScript has it, so that `ended: over && {...}` says nothing while
    // the play goes on.
    bool truthy(const QVariant& value)
    {
        switch (value.metaType().id()) {
        case QMetaType::Bool:
            return value.toBool();
        case QMetaType::QString:
            return !value.toString().isEmpty();
        case QMetaType::Double:
        case QMetaType::Int:
        case QMetaType::LongLong:
            return value.toDouble() != 0 && !std::isnan(value.toDouble());
        default:
            return value.isValid() && !value.isNull();
        }
    }

} // namespace

std::optional<UserState> decodeUserState(const QVariant& value)
{
    if (value.metaType().id() != QMetaType::QVariantMap)
        return std::nullopt;
    const QVariantMap map = value.toMap();
    UserState state;
    for (const auto& [name, field] :
        { std::pair { "played", &UserState::played }, std::pair { "favorite", &UserState::favorite } }) {
        const QVariant flag = map.value(QLatin1String(name));
        if (!flag.isValid() || flag.isNull())
            continue;
        if (flag.metaType().id() != QMetaType::Bool)
            return std::nullopt;
        state.*field = flag.toBool();
    }
    if (const QVariant resume = map.value(QStringLiteral("resumeTicks")); resume.isValid() && !resume.isNull()) {
        state.resumeTicks = ticks(resume);
        if (!state.resumeTicks)
            return std::nullopt;
    }
    if (const QVariant count = map.value(QStringLiteral("unplayedCount")); count.isValid() && !count.isNull()) {
        if (count.metaType().id() == QMetaType::QString)
            return std::nullopt;
        const auto parsed = ticks(count);
        if (!parsed || *parsed > std::numeric_limits<int>::max())
            return std::nullopt;
        state.unplayedCount = static_cast<int>(*parsed);
    }
    if (!state.played && !state.favorite && !state.resumeTicks && !state.unplayedCount)
        return std::nullopt;
    return state;
}

PlaybackReply decodePlaybackReply(const QVariantMap& reply)
{
    PlaybackReply decoded;
    decoded.userState = decodeUserState(reply.value(QStringLiteral("userState")));
    if (const QVariant ended = reply.value(QStringLiteral("ended")); truthy(ended)) {
        // The play is over whether or not its reason can be shown.
        decoded.ended = ProviderIssue::decodeIssue(ended);
        if (!decoded.ended)
            decoded.ended = ProviderIssue::make(QStringLiteral("playback_ended"), QStringLiteral("error"),
                QCoreApplication::translate("PlaybackReply", "The server ended this playback."));
    }
    return decoded;
}

} // namespace Spool
