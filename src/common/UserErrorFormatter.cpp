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
                    R"(\Aunavailable\z|\b(?:offline|network_error|network_offline|provider_offline|connection_error|connection_failed|connection_refused|connection_reset|econnrefused|econnreset|server_unreachable|host_not_found|enotfound|eai_again|dns_error|dns_failed|dns_failure|service_unavailable|temporarily_unavailable|connection refused|connection reset|host not found|network is unreachable|could not resolve|couldn't connect|failed to connect|network request failed|no network|not connected)\b)") },
            { Family::RateLimited,
                pattern(SPOOL_STATUS("429") R"(|\b(?:429\s+too many requests|rate_limited|too_many_requests)\b)") },
            { Family::BadRequest,
                pattern(SPOOL_STATUS(
                    "(?:400|422)") R"(|\b(?:400\s+bad request|422\s+unprocessable|bad request|validation failed|validation_error|invalid_request)\b)") },
            { Family::Conflict, pattern(SPOOL_STATUS("409") R"(|\b409\s+conflict\b|\Aconflict\z)") },
            { Family::NotFound,
                pattern(SPOOL_STATUS(
                    "(?:404|410)") R"(|\b(?:404\s+not found|410\s+gone|not_found|media unavailable|media_unavailable|item_not_found|item not found|file not found)\b)") },
            { Family::Track, pattern(R"(\btrack_unavailable\b)") },
            { Family::Media,
                pattern(
                    R"(\b(?:decoder|decoder_error|decoding|decode failed|decode_error|render_error|render failure|render failed|rendering failure|rendering failed|video output|audio output|unsupported codec|failed to initialize.*render)\b)") },
            { Family::Unsupported,
                pattern(SPOOL_STATUS(
                    "(?:405|501)") R"(|\b(?:unsupported_operation|unsupported_capability)\b|\Aunsupported\z)") },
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

// Text from a server or a provider is shown only when it is plainly words: no
// list of what an address looks like is ever complete, so anything that is not
// a word, a short number, a time or a version keeps the whole text out.
bool UserErrorFormatter::plainWords(const QString& text)
{
    static const QRegularExpression word(QStringLiteral(
        // Letters, an apostrophe or hyphen between them; 4K and v3 are words.
        "^(?:\\d{0,4}[\\p{L}\\p{M}]+(?:['\u2019\u2010-][\\p{L}\\p{M}]+)*\\d{0,2}"
        "|\\d{1,5}(?:st|nd|rd|th)?|\\d{1,3}/"
        "\\d{1,3}|\\d{1,2}(?::\\d{2}){1,2}(?:[ap]m)?|\\d{1,2}(?:\\.\\d{1,2}){1,2}|\\d{1,3},\\d{3}"
        "|\\p{L}(?:\\.\\p{L})+)$"));
    static const QRegularExpression edges(QStringLiteral("^[(\"'\u2018\u201C]+|[)\"'\u2019\u201D.,;:!?\u2026]+$"));
    // French sets a hard space before some marks. Line breaks and tabs are no
    // part of a sentence, so they stay and fail as words.
    QString line = text;
    line.replace(QChar(0x00A0), QLatin1Char(' ')).replace(QChar(0x202F), QLatin1Char(' '));
    const QStringList words = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    return !words.isEmpty() && std::all_of(words.cbegin(), words.cend(), [](QString candidate) {
        candidate.remove(edges);
        return candidate.isEmpty() || candidate == QLatin1String("-") || candidate == QStringLiteral("\u2013")
            || candidate == QStringLiteral("\u2014")
            || (candidate.size() <= 30 && word.match(candidate).hasMatch()
                && candidate.compare(QLatin1String("localhost"), Qt::CaseInsensitive) != 0);
    });
}

bool UserErrorFormatter::readable(const QString& text)
{
    if (text.size() > MaximumLength || !text.contains(QLatin1Char(' ')) || !plainWords(text))
        return false;
    // A response body is untrusted even if it contains a helpful-looking field.
    // Reject the whole body rather than extracting or truncating arbitrary data.
    static const QRegularExpression unsafe = pattern(
        R"([{}\[\]<>\\=@|`"&%_]|\b(?:token|password|secret|authorization|bearer|cookie|api.?key|stack|traceback|exception|launch\w*|payload\w*|jellyfin|nginx|apache|kestrel|http|stacktrace|sql|errno|hresult|mpv|system\.|internal server error)\b)");
    if (unsafe.match(text).hasMatch())
        return false;
    // Long opaque identifiers and filenames with implementation suffixes
    // are not understandable server explanations.
    static const QRegularExpression opaque
        = pattern(R"(\b[a-z0-9-]{32,}\b|\.(?:cpp|qml|js|mjs|dll|so|exe)\b|\bat\s+\S+\()");
    return !opaque.match(text).hasMatch();
}

namespace {
    // What a provider answers when it will not hand over a file, and what a
    // viewer can do about the rest. Empty leaves the general sentence.
    QString downloadSentence(const QString& text, UserErrorFormatter::Family family)
    {
        if (text == QLatin1String("download_forbidden") || text == QLatin1String("download_not_permitted")
            || text == QLatin1String("download_permission_denied"))
            return UserErrorFormatter::tr("This server does not let this account download.");
        if (text == QLatin1String("download_unavailable"))
            return UserErrorFormatter::tr("The server offers no download for this right now.");
        if (text == QLatin1String("download_over_relay"))
            return UserErrorFormatter::tr("Spool reaches this server only through a relay, which cannot download. "
                                          "Try again when you are on the server's network.");
        if (text == QLatin1String("selected_variant_unavailable") || text == QLatin1String("selected_part_unavailable"))
            return UserErrorFormatter::tr("That version is no longer on the server. Choose another one.");
        if (text == QLatin1String("quality_unavailable") || text == QLatin1String("download_quality_unavailable"))
            return UserErrorFormatter::tr("The server cannot convert this to that quality. Choose another version.");
        if (text == QLatin1String("download_not_finite") || text == QLatin1String("media_head_unsupported"))
            return UserErrorFormatter::tr("This stream cannot be saved as a file. Choose another one.");
        if (text == QLatin1String("download_transcode_forbidden")
            || text == QLatin1String("download_transcode_not_permitted"))
            return UserErrorFormatter::tr(
                "This server does not let this account convert downloads. Download the original instead.");
        if (text == QLatin1String("download_transcode_unavailable"))
            return UserErrorFormatter::tr("The server could not convert this. Download the original instead.");
        if (text == QLatin1String("download_requires_single_file")
            || text == QLatin1String("download_finite_file_unavailable"))
            return UserErrorFormatter::tr("The server does not have this as one file, so it cannot be downloaded.");
        using Family = UserErrorFormatter::Family;
        switch (family) {
        case Family::Permission:
            return UserErrorFormatter::tr("This server does not let this account download.");
        case Family::SignIn:
            return UserErrorFormatter::tr("Sign in again to download this.");
        case Family::Timeout:
        case Family::Unreachable:
            return UserErrorFormatter::tr("Connection lost. Try again to carry on.");
        default:
            return {};
        }
    }
} // namespace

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
    case Context::Download:
    case Context::General:
        break;
    }
    return Family::Other;
}

bool UserErrorFormatter::mayPass(Family family)
{
    return family != Family::Permission && family != Family::NotFound && family != Family::BadRequest;
}

QString UserErrorFormatter::format(const QString& detail, Context context)
{
    const QString text = detail.trimmed();
    if (text.isEmpty())
        return {};
    // Only complete, translated player sentences can pass the credential filter.
    if (text
            == QCoreApplication::translate(
                "Spool::PlayerController", "Playback needs an HTTP or SOCKS5 proxy that does not require a password.")
        || text
            == QCoreApplication::translate("Spool::PlayerController",
                "The film could not open through the system proxy. Check whether it requires a password."))
        return text;
    const Family family = classify(text);
    if (context == Context::Download) {
        if (const QString sentence = downloadSentence(text, family); !sentence.isEmpty())
            return sentence;
    }
    switch (family) {
    case Family::Permission:
        // Signing in again cannot grant access, and the registry keeps such
        // accounts signed in.
        return tr("This account doesn’t have permission to do that.");
    case Family::SignIn:
        return tr("Your sign-in has expired. Sign in again in Spool.");
    case Family::OriginDenied:
        return tr("Spool was not allowed to connect to that server.");
    case Family::Certificate:
        return tr("Spool could not verify the server’s certificate. Check the server’s security settings.");
    case Family::Timeout:
        return tr("The server took too long to respond. Check your connection and try again.");
    case Family::Unreachable:
        return tr("Spool could not reach the server. Check your connection and try again.");
    case Family::RateLimited:
        return tr("Too many requests. Try again in a moment.");
    case Family::BadRequest:
        return tr("The server could not accept this request. Check your choices and try again.");
    case Family::NotFound:
        return tr("This media is no longer available. Try another item or refresh your library.");
    case Family::Track:
        return tr("The server could not send that audio or subtitle track.");
    case Family::Media:
        return tr("Spool could not play this media. Try another quality or open the item again.");
    case Family::UpdateCheck:
        return tr("Spool could not check for updates. Try again later.");
    case Family::Update:
        return tr("Spool could not complete the update. Try again later.");
    case Family::Conflict:
    case Family::Unsupported:
    case Family::Other:
        break;
    }
    // Never truncate a raw response into something that could pass the
    // human-readable guard.
    if (readable(text))
        return text;
    switch (context) {
    case Context::Playback:
        return tr("Spool could not start playback. Try opening this item again.");
    case Context::Update:
        return tr("Spool could not complete the update. Try again later.");
    case Context::Download:
        return tr("Could not prepare this download. Check the account and server, then try again.");
    case Context::General:
        return tr("Spool could not complete this action. Try again.");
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
    case Family::RateLimited:
        return QStringLiteral("rate_limited");
    case Family::BadRequest:
        return QStringLiteral("bad_request");
    case Family::Conflict:
        return QStringLiteral("conflict");
    case Family::NotFound:
        return QStringLiteral("media_unavailable");
    case Family::Unsupported:
        return QStringLiteral("unsupported");
    case Family::Track:
        return QStringLiteral("track_unavailable");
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
