#include "UserErrorFormatter.h"

#include <QRegularExpression>

#include <algorithm>
#include <vector>

namespace Spool {
namespace {
    QRegularExpression pattern(const char *expression)
    {
        return QRegularExpression(QString::fromLatin1(expression), QRegularExpression::CaseInsensitiveOption);
    }

    // An HTTP status however a server or library spells it: "HTTP 401",
    // "http_401", "status code: 401".
#define SPOOL_STATUS(code) R"(\b(?:http(?:/[0-9.]+)?[\s_:=-]*|status(?: code)?[\s_:=-]*))" code R"(\b)"

    struct FamilyPattern {
        UserErrorFormatter::Family family;
        QRegularExpression expression;
    };

    // Checked in order: a refused permission is not an expired sign-in, and a
    // TLS timeout is a certificate problem.
    const std::vector<FamilyPattern>& familyPatterns()
    {
        using Family = UserErrorFormatter::Family;
        static const std::vector<FamilyPattern> patterns {
            { Family::Permission,
                pattern(SPOOL_STATUS(
                    "403") R"(|\b403\s+forbidden\b|\b(?:permission_denied|permission denied|forbidden)\b)") },
            { Family::SignIn,
                pattern(SPOOL_STATUS(
                    "401") R"(|\b401\s+unauthorized\b|\b(?:auth_required|invalid_token|invalid_config|unauthorized|authentication failed|sign.in expired|session expired|expired sign.in|expired authentication)\b)") },
            { Family::OriginDenied, pattern(R"(\borigin_denied\b)") },
            { Family::Certificate,
                pattern(R"(\b(?:tls|ssl|tls_error|ssl_error|certificate|cert_verify|handshake)\b)") },
            { Family::Timeout,
                pattern(SPOOL_STATUS(
                    "(?:408|504)") R"(|\b(?:timeout|timed out|timed_out|etimedout|operation_timeout|request_timeout|gateway_timeout)\b)") },
            { Family::Unreachable,
                pattern(
                    R"(\b(?:offline|network_error|network_offline|provider_offline|connection_error|connection_failed|connection_refused|connection_reset|econnrefused|econnreset|server_unreachable|host_not_found|enotfound|eai_again|dns_error|dns_failed|dns_failure|connection refused|connection reset|host not found|network is unreachable|could not resolve|couldn't connect|failed to connect|network request failed|no network|not connected)\b)") },
            { Family::BadRequest,
                pattern(SPOOL_STATUS(
                    "(?:400|422)") R"(|\b(?:400\s+bad request|422\s+unprocessable|bad request|validation failed|validation_error)\b)") },
            { Family::NotFound,
                pattern(SPOOL_STATUS(
                    "404") R"(|\b(?:404\s+not found|media unavailable|media_unavailable|item_not_found|file not found)\b)") },
            { Family::Media,
                pattern(
                    R"(\b(?:decoder|decoder_error|decoding|decode failed|decode_error|render_error|render failure|render failed|rendering failure|rendering failed|video output|audio output|unsupported codec|failed to initialize.*render)\b)") },
            { Family::UpdateCheck,
                pattern(
                    R"(\b(?:update[_ -]check[_ -](?:failed|failure|error)|failed to check for updates|could not check for updates)\b)") },
            { Family::Update,
                pattern(R"(\b(?:update[_ -](?:failed|failure|error)|failed to update|update download failed)\b)") },
        };
        return patterns;
    }
#undef SPOOL_STATUS
} // namespace

// Text a server or provider wrote may name where it lives: an IP address, a
// host, a path, a query or an account at a host. None of it helps a viewer.
bool UserErrorFormatter::namesAddress(const QString& text)
{
    static const QRegularExpression address
        = pattern(R"(://|\b\d{1,3}(?:\.\d{1,3}){3}\b)" // 192.0.2.1
                  R"(|(?:\b[0-9a-f]{1,4}:){3,}|::[0-9a-f])" // 2001:db8::1
                  // media.example.net or nas.local, not "again.Try" or provider.json
                  R"(|\b[\w-]{2,}(?:\.[\w-]{2,})+\.[a-z][a-z-]+\b|\blocalhost\b)"
                  R"(|\b[\w-]{2,}\.(?:local|lan|home|internal|localdomain|arpa|direct|example|invalid|test)\b)"
                  R"(|\b[\w-]{2,}\.(?:com|net|org|io|tv|me|app|dev|cloud|xyz|info|online|site|eu|uk|de|fr|ch|nl)\b)"
                  R"(|\b[a-z][\w-]*:\d{2,5}\b|\w@\w)" // nas:8096, viewer@nas
                  R"re(|(?:^|[\s"'(])(?:~?/|\\\\|[a-z]:\\)[^\s/]|\b[a-z]\w*/\d+\b)re" // /library/4, C:\Media, Items/42
                  R"(|[?&]\w+=|\b\w+=\S+&\w+=)"); // ?key=value
    return address.match(text).hasMatch();
}

bool UserErrorFormatter::readable(const QString& text)
{
    if (text.size() > MaximumLength || !text.contains(QLatin1Char(' ')) || namesAddress(text))
        return false;
    // A response body is untrusted even if it contains a helpful-looking field.
    // Reject the whole body rather than extracting or truncating arbitrary data.
    static const QRegularExpression unsafe = pattern(
        R"([{}\[\]<>\\=:@/|`"&%_]|\b(?:token|password|secret|authorization|bearer|cookie|api.?key|stack|traceback|exception|launch\w*|payload\w*|jellyfin|nginx|apache|kestrel|http|stacktrace|sql|errno|hresult|mpv|system\.|internal server error)\b)");
    if (unsafe.match(text).hasMatch())
        return false;
    for (const QChar ch : text) {
        if (!ch.isLetterOrNumber() && ch != QLatin1Char(' ')
            && !QStringLiteral(".,;!?'-()\u2018\u2019\u201C\u201D\u2013\u2014\u2026").contains(ch))
            return false;
    }
    // Long opaque identifiers and filenames with implementation suffixes
    // are not understandable server explanations.
    static const QRegularExpression opaque
        = pattern(R"(\b[a-z0-9-]{32,}\b|\.(?:cpp|qml|js|mjs|dll|so|exe)\b|\bat\s+\S+\()");
    return !opaque.match(text).hasMatch();
}

UserErrorFormatter::Family UserErrorFormatter::classify(const QString& detail, Context context)
{
    // Bound classification work as well as display length.
    const QString head = detail.trimmed().left(4096);
    for (const FamilyPattern& entry : familyPatterns()) {
        if (entry.expression.match(head).hasMatch())
            return entry.family;
    }
    switch (context) {
    case Context::Playback:
        return Family::Media;
    case Context::Update:
        return Family::Update;
    case Context::General:
        break;
    }
    return Family::Other;
}

QString UserErrorFormatter::format(const QString& detail, Context context)
{
    const QString text = detail.trimmed();
    if (text.isEmpty())
        return {};
    switch (classify(text)) {
    case Family::Permission:
        // Signing in again cannot grant access, and the registry keeps such
        // accounts signed in.
        return QStringLiteral("This account doesn't have permission to do that.");
    case Family::SignIn:
        return QStringLiteral("Your sign-in has expired. Sign in again in Spool.");
    case Family::OriginDenied:
        return QStringLiteral("Spool was not allowed to connect to that server.");
    case Family::Certificate:
        return QStringLiteral("Spool could not verify the server's certificate. Check the server's security settings.");
    case Family::Timeout:
        return QStringLiteral("The server took too long to respond. Check your connection and try again.");
    case Family::Unreachable:
        return QStringLiteral("Spool could not reach the server. Check your connection and try again.");
    case Family::BadRequest:
        return QStringLiteral("The server could not accept this request. Check your choices and try again.");
    case Family::NotFound:
        return QStringLiteral("This media is no longer available. Try another item or refresh your library.");
    case Family::Media:
        return QStringLiteral("Spool could not play this media. Try another quality or open the item again.");
    case Family::UpdateCheck:
        return QStringLiteral("Spool could not check for updates. Try again later.");
    case Family::Update:
        return QStringLiteral("Spool could not complete the update. Try again later.");
    case Family::Other:
        break;
    }
    // Never truncate a raw response into something that could pass the
    // human-readable guard.
    if (readable(text))
        return text;
    switch (context) {
    case Context::Playback:
        return QStringLiteral("Spool could not start playback. Try opening this item again.");
    case Context::Update:
        return QStringLiteral("Spool could not complete the update. Try again later.");
    case Context::General:
        return QStringLiteral("Spool could not complete this action. Try again.");
    }
    return {};
}

QString UserErrorFormatter::familyName(Family family)
{
    switch (family) {
    case Family::Permission:
        return QStringLiteral("permission");
    case Family::SignIn:
        return QStringLiteral("sign_in_expired");
    case Family::OriginDenied:
        return QStringLiteral("origin_denied");
    case Family::Certificate:
        return QStringLiteral("tls");
    case Family::Timeout:
        return QStringLiteral("timeout");
    case Family::Unreachable:
        return QStringLiteral("unreachable");
    case Family::BadRequest:
        return QStringLiteral("bad_request");
    case Family::NotFound:
        return QStringLiteral("media_unavailable");
    case Family::Media:
        return QStringLiteral("playback");
    case Family::UpdateCheck:
        return QStringLiteral("update_check");
    case Family::Update:
        return QStringLiteral("update_install");
    case Family::Other:
        break;
    }
    return QStringLiteral("other");
}

bool ToastCooldown::shouldShow(const QString& message, qint64 nowMs)
{
    if (message.isEmpty())
        return false;
    for (auto it = m_shown.begin(); it != m_shown.end();) {
        if (nowMs < it.value() || nowMs - it.value() >= DurationMs)
            it = m_shown.erase(it);
        else
            ++it;
    }
    if (m_shown.contains(message))
        return false;
    if (m_shown.size() >= 64) {
        const auto oldest = std::min_element(m_shown.begin(), m_shown.end());
        m_shown.erase(oldest);
    }
    m_shown.insert(message, nowMs);
    return true;
}
} // namespace Spool
