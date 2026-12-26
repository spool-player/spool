#pragma once

#include <QCoreApplication>
#include <QHash>
#include <QString>

namespace Spool {

// Pure boundary policy: no network, QObject, clock, or logging side effects.
class UserErrorFormatter final {
    Q_DECLARE_TR_FUNCTIONS(UserErrorFormatter)
public:
    enum class Context { General, Playback, Update, Download };
    // What kind of failure a code or message describes, whatever words the
    // server or provider used for it.
    enum class Family {
        Permission,
        SignIn,
        OriginDenied,
        Certificate,
        Timeout,
        Unreachable,
        RateLimited,
        BadRequest,
        Conflict,
        NotFound,
        Unsupported,
        Track,
        Media,
        UpdateCheck,
        Update,
        Other,
    };
    static constexpr int FamilyCount = int(Family::Other) + 1;
    static constexpr qsizetype MaximumLength = 180;
    static QString format(const QString& detail, Context context = Context::General);
    // The family format() chose its sentence by; words it does not recognise
    // fall back on the context: Media, Update or Other.
    static Family classify(const QString& detail, Context context = Context::General);
    // Whether the same request may still succeed later: the server was away, busy
    // or asks for a new sign-in, rather than lacking the item or refusing it. A
    // conflict passes, and an update can bring what is not supported today.
    static bool mayPass(Family family);
    // Stable names, as diagnostics count the families in a report.
    static QString familyName(Family family);
    // A short sentence a person can read as it stands, safe to show.
    static bool readable(const QString& text);
    // Nothing but words, short numbers, times and versions: no host, address,
    // path or token has that form.
    static bool plainWords(const QString& text);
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
