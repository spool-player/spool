#include "UserErrorFormatter.h"

#include <QRegularExpression>

#include <algorithm>

namespace Spool {
namespace {
    bool matches(const QString& text, const char *pattern)
    {
        return QRegularExpression(QString::fromLatin1(pattern), QRegularExpression::CaseInsensitiveOption)
            .match(text)
            .hasMatch();
    }

    bool readable(const QString& text)
    {
        if (text.size() > UserErrorFormatter::MaximumLength || !text.contains(QLatin1Char(' ')))
            return false;
        // A response body is untrusted even if it contains a helpful-looking field.
        // Reject the whole body rather than extracting or truncating arbitrary data.
        if (matches(text,
                R"([{}\[\]<>\\=:@/|`"&%_]|\b(?:token|password|secret|authorization|bearer|cookie|api.?key|stack|traceback|exception|launch\w*|payload\w*|jellyfin|nginx|apache|kestrel|http|stacktrace|sql|errno|hresult|mpv|system\.|internal server error)\b)"))
            return false;
        for (const QChar ch : text) {
            if (!ch.isLetterOrNumber() && ch != QLatin1Char(' ')
                && !QStringLiteral(".,;!?'-()\u2018\u2019\u201C\u201D\u2013\u2014\u2026").contains(ch))
                return false;
        }
        // Long opaque identifiers and filenames with implementation suffixes
        // are not understandable server explanations.
        return !matches(text, R"(\b[a-z0-9-]{32,}\b|\.(?:cpp|qml|js|mjs|dll|so|exe)\b|\bat\s+\S+\()");
    }
} // namespace

QString UserErrorFormatter::format(const QString& detail, Context context)
{
    const QString text = detail.trimmed();
    if (text.isEmpty())
        return {};
    // Bound classification work as well as display length. Never truncate a raw
    // response into something that could pass the human-readable guard.
    const QString head = text.left(4096);
    // A refused permission is not an expired sign-in: signing in again cannot
    // grant access, and the registry keeps such accounts signed in.
    if (matches(head,
            R"(\b(?:http(?:/[0-9.]+)?[\s_:=-]*|status(?: code)?[\s_:=-]*)403\b|\b403\s+forbidden\b|\b(?:permission_denied|permission denied|forbidden)\b)"))
        return QStringLiteral("This account doesn't have permission to do that.");
    if (matches(head,
            R"(\b(?:http(?:/[0-9.]+)?[\s_:=-]*|status(?: code)?[\s_:=-]*)401\b|\b401\s+unauthorized\b|\b(?:auth_required|invalid_token|invalid_config|unauthorized|authentication failed|sign.in expired|session expired|expired sign.in|expired authentication)\b)"))
        return QStringLiteral("Your sign-in has expired. Sign in again in Spool.");
    if (matches(head, R"(\borigin_denied\b)"))
        return QStringLiteral("Spool was not allowed to connect to that server.");
    if (matches(head, R"(\b(?:tls|ssl|tls_error|ssl_error|certificate|cert_verify|handshake)\b)"))
        return QStringLiteral("Spool could not verify the server's certificate. Check the server's security settings.");
    if (matches(head, R"(\b(?:timeout|timed out|operation_timeout)\b)"))
        return QStringLiteral("The server took too long to respond. Check your connection and try again.");
    if (matches(head,
            R"(\b(?:offline|network_error|connection_error|connection_failed|server_unreachable|connection refused|connection reset|host not found|network is unreachable|could not resolve|couldn't connect|failed to connect|network request failed|no network|not connected)\b)"))
        return QStringLiteral("Spool could not reach the server. Check your connection and try again.");
    if (matches(head,
            R"(\b(?:http(?:/[0-9.]+)?[\s_:=-]*|status(?: code)?[\s_:=-]*)(?:400|422)\b|\b(?:400\s+bad request|422\s+unprocessable|bad request|validation failed|validation_error)\b)"))
        return QStringLiteral("The server could not accept this request. Check your choices and try again.");
    if (matches(head,
            R"(\b(?:http(?:/[0-9.]+)?[\s_:=-]*|status(?: code)?[\s_:=-]*)404\b|\b(?:404\s+not found|media unavailable|media_unavailable|item_not_found|file not found)\b)"))
        return QStringLiteral("This media is no longer available. Try another item or refresh your library.");
    if (matches(head,
            R"(\b(?:decoder|decoder_error|decoding|decode failed|decode_error|render_error|render failure|render failed|rendering failure|rendering failed|video output|audio output|unsupported codec|failed to initialize.*render)\b)"))
        return QStringLiteral("Spool could not play this media. Try another quality or open the item again.");
    if (matches(head,
            R"(\b(?:update[_ -]check[_ -](?:failed|failure|error)|failed to check for updates|could not check for updates)\b)"))
        return QStringLiteral("Spool could not check for updates. Try again later.");
    if (matches(head, R"(\b(?:update[_ -](?:failed|failure|error)|failed to update|update download failed)\b)"))
        return QStringLiteral("Spool could not complete the update. Try again later.");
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
