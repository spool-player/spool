#pragma once

#include <QHash>
#include <QString>

namespace Spool {

// Pure boundary policy: no network, QObject, clock, or logging side effects.
class UserErrorFormatter final {
public:
    enum class Context { General, Playback, Update, Download };
    // The class of a problem, as diagnostics count it. Names are stable report values.
    enum class Category {
        Timeout,
        Unreachable,
        Tls,
        SignInExpired,
        Permission,
        OriginDenied,
        BadRequest,
        MediaUnavailable,
        Playback,
        UpdateCheck,
        UpdateInstall,
        Other,
    };
    static constexpr int CategoryCount = int(Category::Other) + 1;
    static constexpr qsizetype MaximumLength = 180;
    static QString format(const QString& detail, Context context = Context::General);
    // The class format() chose its sentence by; text it does not recognise
    // falls back on the context: playback, update_install or other.
    static Category category(const QString& detail, Context context = Context::General);
    static QString categoryName(Category category);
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
