#pragma once

#include <QHash>
#include <QString>

namespace Spool {

// Pure boundary policy: no network, QObject, clock, or logging side effects.
class UserErrorFormatter final {
public:
    enum class Context { General, Playback, Update };
    static constexpr qsizetype MaximumLength = 180;
    static QString format(const QString& detail, Context context = Context::General);
};

// Apply only to background problems. Explicit user actions can retry immediately.
// Callers supply monotonic milliseconds, making expiry deterministic in tests.
class ToastCooldown final {
public:
    static constexpr qint64 DurationMs = 30'000;
    bool shouldShow(const QString& message, qint64 nowMs);

private:
    QHash<QString, qint64> m_shown;
};

} // namespace Spool
