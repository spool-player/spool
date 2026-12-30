#include "common/UserErrorFormatter.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "app/AppController.h"
#include "cache/DatabaseManager.h"
#include "diagnostics/Diagnostics.h"
#include "media/MediaTypes.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderStore.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QDebug>
#include <QStringList>

using Spool::ToastCooldown;
using Spool::UserErrorFormatter;
using SpoolTests::require;

namespace {
QString diagnostic;
void capture(QtMsgType, const QMessageLogContext&, const QString& message)
{
    if (message.startsWith(QLatin1String("ui message:")))
        diagnostic = message;
}
} // namespace

SPOOL_TEST_MAIN("user-error-formatter")
{
    QCoreApplication app(argc, argv);
    using Context = UserErrorFormatter::Context;
    for (const auto& message :
        { QStringLiteral("Playback needs an HTTP or SOCKS5 proxy that does not require a password."),
            QStringLiteral("The film could not open through the system proxy. Check whether it requires a password.") })
        require(UserErrorFormatter::format(message, Context::Playback) == message
                && UserErrorFormatter::format(message) == message,
            "proxy guidance survives playback and toast formatting");
    const QString generic = UserErrorFormatter::format(QStringLiteral("internal_error"));
    require(generic.contains(QStringLiteral("Spool")) && generic.contains(QStringLiteral("Try again")),
        "unknown technical errors need product copy and a recovery action");
    require(UserErrorFormatter::format({}).isEmpty() && UserErrorFormatter::format(QStringLiteral(" \n\t")).isEmpty(),
        "clearing an error must not create a new error");

    const QStringList unsafe { QStringLiteral("<html><body>nginx upstream failed</body></html>"),
        QStringLiteral("<html broken error response"),
        QStringLiteral(R"({"message":"Choose another profile","password":"private"})"),
        QStringLiteral(R"(response was {"error": ["unfinished)"),
        QStringLiteral(R"(launch failed: {\"item\":\"\u0041\",\"token\":\"private\"})"),
        QStringLiteral(R"(Unable to open \u0022payload\u0022)"),
        QStringLiteral("System.InvalidOperationException at Server.Start()\n at Server.Run()"),
        QStringLiteral("Traceback (most recent call last)\n File private.py, line 42"),
        QStringLiteral("Failed at /home/user/private.cpp line 42"),
        QStringLiteral("Jellyfin returned an internal server error"), QStringLiteral("Internal Server Error"),
        QStringLiteral("HTTP 500 Service Unavailable"),
        QStringLiteral("Please visit https://alice:private@server.example/path?token=private#secret"),
        QStringLiteral("Could not load www.server.example?api_key=private"), QStringLiteral("Failed at 192.0.2.1"),
        QStringLiteral("Failed at 192.0.2.1."), QStringLiteral("Could not open media.example.net today"),
        QStringLiteral("Nothing answers at nas.local"), QStringLiteral("Nothing answers at localhost"),
        QStringLiteral("Authorization: Bearer private"), QStringLiteral("The password is private"),
        QStringLiteral("This text has a hidden \u202e control"), QStringLiteral("Use &lt;server&gt; &amp; retry"),
        QStringLiteral("An error occurred\nwith extra details"),
        QStringLiteral("An error occurred\twith extra details"),
        QStringLiteral("Failure ") + QString(200, QLatin1Char('x')), QString(1024 * 1024, QLatin1Char('x')) };
    for (const QString& input : unsafe) {
        const QString message = UserErrorFormatter::format(input);
        require(message == generic, "raw server data, implementation detail and unbounded text must be rejected whole");
        require(message.size() <= UserErrorFormatter::MaximumLength, "every toast must fit the viewing-distance bound");
        require(UserErrorFormatter::format(message) == message, "formatting at two boundaries must be idempotent");
    }

    struct Case {
        QString detail;
        QString expected;
    };
    const Case cases[] {
        { QStringLiteral("http_401"), QStringLiteral("Sign in again") },
        { QStringLiteral("HTTP/1.1 401"), QStringLiteral("Sign in again") },
        { QStringLiteral("HTTP 403: {\"error\":\"private\"}"), QStringLiteral("permission") },
        { QStringLiteral("http_403"), QStringLiteral("permission") },
        { QStringLiteral("permission_denied"), QStringLiteral("permission") },
        { QStringLiteral("401 Unauthorized"), QStringLiteral("Sign in again") },
        { QStringLiteral("auth_required"), QStringLiteral("Sign in again") },
        { QStringLiteral("invalid_token"), QStringLiteral("Sign in again") },
        { QStringLiteral("Session expired"), QStringLiteral("Sign in again") },
        { QStringLiteral("HTTP 400: {\"errors\":{\"launch\":\"\\u0022private\\u0022\"}}"),
            QStringLiteral("Check your choices") },
        { QStringLiteral("http_422"), QStringLiteral("Check your choices") },
        { QStringLiteral("invalid_request"), QStringLiteral("Check your choices") },
        { QStringLiteral("Status code 422: rejected"), QStringLiteral("Check your choices") },
        { QStringLiteral("Validation failed: internal launch parameters"), QStringLiteral("Check your choices") },
        { QStringLiteral("network_error"), QStringLiteral("Check your connection") },
        { QStringLiteral("server_unreachable"), QStringLiteral("Check your connection") },
        { QStringLiteral("unavailable"), QStringLiteral("Check your connection") },
        { QStringLiteral("http_429"), QStringLiteral("Too many requests. Try again in a moment.") },
        { QStringLiteral("rate_limited"), QStringLiteral("Too many requests. Try again in a moment.") },
        { QStringLiteral("too_many_requests"), QStringLiteral("Too many requests. Try again in a moment.") },
        { QStringLiteral("Connection refused https://user:private@host/?token=private"),
            QStringLiteral("Check your connection") },
        { QStringLiteral("Host not found"), QStringLiteral("Check your connection") },
        { QStringLiteral("operation_timeout"), QStringLiteral("too long") },
        { QStringLiteral("Connection timed out"), QStringLiteral("too long") },
        // Words providers throw as codes, where an underscore joins the word.
        { QStringLiteral("timed_out"), QStringLiteral("too long") },
        { QStringLiteral("etimedout"), QStringLiteral("too long") },
        { QStringLiteral("request_timeout"), QStringLiteral("too long") },
        { QStringLiteral("gateway_timeout"), QStringLiteral("too long") },
        { QStringLiteral("http_408"), QStringLiteral("too long") },
        { QStringLiteral("HTTP 504"), QStringLiteral("too long") },
        { QStringLiteral("network_offline"), QStringLiteral("Check your connection") },
        { QStringLiteral("provider_offline"), QStringLiteral("Check your connection") },
        { QStringLiteral("connection_refused"), QStringLiteral("Check your connection") },
        { QStringLiteral("connection_reset"), QStringLiteral("Check your connection") },
        { QStringLiteral("econnrefused"), QStringLiteral("Check your connection") },
        { QStringLiteral("econnreset"), QStringLiteral("Check your connection") },
        { QStringLiteral("host_not_found"), QStringLiteral("Check your connection") },
        { QStringLiteral("enotfound"), QStringLiteral("Check your connection") },
        { QStringLiteral("eai_again"), QStringLiteral("Check your connection") },
        { QStringLiteral("dns_error"), QStringLiteral("Check your connection") },
        { QStringLiteral("dns_failed"), QStringLiteral("Check your connection") },
        { QStringLiteral("dns_failure"), QStringLiteral("Check your connection") },
        { QStringLiteral("TLS handshake failed"), QStringLiteral("certificate") },
        { QStringLiteral("SSL certificate expired"), QStringLiteral("certificate") },
        { QStringLiteral("origin_denied"), QStringLiteral("not allowed to connect") },
        { QStringLiteral("http_404"), QStringLiteral("no longer available") },
        { QStringLiteral("media_unavailable"), QStringLiteral("no longer available") },
        { QStringLiteral("Failed to open decoder h264"), QStringLiteral("another quality") },
        { QStringLiteral("Rendering failed in video output"), QStringLiteral("another quality") },
        { QStringLiteral("Unsupported codec"), QStringLiteral("another quality") },
        { QStringLiteral("update_check_failed"), QStringLiteral("check for updates") },
        { QStringLiteral("Failed to check for updates: <html>private</html>"), QStringLiteral("check for updates") },
        { QStringLiteral("update_failed"), QStringLiteral("complete the update") },
    };
    for (const auto& entry : cases) {
        const QString message = UserErrorFormatter::format(entry.detail);
        require(message.contains(entry.expected), "known failures must provide the appropriate actionable explanation");
        require(!message.contains(QStringLiteral("private")) && !message.contains(QStringLiteral("http"))
                && !message.contains(QLatin1Char('{')) && message.size() <= UserErrorFormatter::MaximumLength,
            "classified failures must never echo technical data or credentials");
        require(
            UserErrorFormatter::format(message) == message, "classified messages must survive the final toast guard");
    }

    for (const QString& safe : { QStringLiteral("This folder is read-only. Choose another folder."),
             QStringLiteral("That PIN wasn't accepted. Try again."), QStringLiteral("Sign in to Carol again"),
             QStringLiteral("Maximum number of streams reached (2 of 2)."), QStringLiteral("All streams in use: 2/2"),
             QStringLiteral("Closed for maintenance until 10:30."),
             QString::fromUtf8("Ce dossier est indisponible. Réessayez."),
             QString::fromUtf8("Android could not open the ‘Install unknown apps’ setting."),
             QStringLiteral("Try again. ").repeated(16).trimmed() }) {
        require(UserErrorFormatter::format(safe) == safe, "bounded readable explanations should be preserved");
    }
    const Case downloads[] {
        { QStringLiteral("download_forbidden"), QStringLiteral("This server does not let this account download.") },
        { QStringLiteral("http_403"), QStringLiteral("This server does not let this account download.") },
        { QStringLiteral("http_401"), QStringLiteral("Sign in again to download this.") },
        { QStringLiteral("download_unavailable"), QStringLiteral("The server offers no download for this right now.") },
        { QStringLiteral("download_over_relay"),
            QStringLiteral("Spool reaches this server only through a relay, which cannot download. Try again when "
                           "you are on the server's network.") },
        { QStringLiteral("download_permission_denied"),
            QStringLiteral("This server does not let this account download.") },
        { QStringLiteral("download_transcode_not_permitted"),
            QStringLiteral("This server does not let this account convert downloads. Download the original instead.") },
        { QStringLiteral("quality_unavailable"),
            QStringLiteral("The server cannot convert this to that quality. Choose another version.") },
        { QStringLiteral("download_quality_unavailable"),
            QStringLiteral("The server cannot convert this to that quality. Choose another version.") },
        { QStringLiteral("selected_part_unavailable"),
            QStringLiteral("That version is no longer on the server. Choose another one.") },
        { QStringLiteral("selected_variant_unavailable"),
            QStringLiteral("That version is no longer on the server. Choose another one.") },
        { QStringLiteral("download_not_finite"),
            QStringLiteral("This stream cannot be saved as a file. Choose another one.") },
        { QStringLiteral("media_head_unsupported"),
            QStringLiteral("This stream cannot be saved as a file. Choose another one.") },
        { QStringLiteral("download_transcode_unavailable"),
            QStringLiteral("The server could not convert this. Download the original instead.") },
        { QStringLiteral("server_unreachable"), QStringLiteral("Connection lost. Try again to carry on.") },
        { QStringLiteral("operation_timeout"), QStringLiteral("Connection lost. Try again to carry on.") },
        { QStringLiteral("something_new"),
            QStringLiteral("Could not prepare this download. Check the account and server, then try again.") },
    };
    for (const auto& entry : downloads) {
        const QString message = UserErrorFormatter::format(entry.detail, Context::Download);
        require(message == entry.expected, "a refused download must say what the viewer can do about it");
        require(UserErrorFormatter::format(message) == message, "download sentences must survive the toast guard");
    }

    require(UserErrorFormatter::format(QStringLiteral("internal_error"), Context::Playback)
                .contains(QStringLiteral("start playback")),
        "unknown playback errors must offer a playback-specific retry");
    require(UserErrorFormatter::format(QStringLiteral("<html>private</html>"), Context::Update)
                .contains(QStringLiteral("complete the update")),
        "unknown updater responses must explain which operation failed");

    // Inspect only synthetic data, never a real account or log file. Detail is
    // retained before classification and cannot bypass redaction via URL opt-in.
    const auto previous = qInstallMessageHandler(capture);
    Spool::setDiagnosticUrlsUnredacted(true);
    const QString raw = QStringLiteral("HTTP 400: {\"reason\":\"validation failed\",\"password\":\"private-password\"} "
                                       "https://alice:private-auth@server.example/path?token=private-token");
    const QString displayed = Spool::Diagnostics::userError(raw);
    Spool::setDiagnosticUrlsUnredacted(false);
    qInstallMessageHandler(previous);
    require(displayed.contains(QStringLiteral("Check your choices")), "diagnostic boundaries return formatted copy");
    require(diagnostic.contains(QStringLiteral("HTTP 400")) && diagnostic.contains(QStringLiteral("validation failed")),
        "redacted diagnostics must retain the cause that the toast omits");
    require(!diagnostic.contains(QStringLiteral("private")) && !diagnostic.contains(QStringLiteral("alice"))
            && !diagnostic.contains(QStringLiteral("server.example")),
        "diagnostic detail must redact passwords, URL credentials and tokens even with URL disclosure enabled");

    ToastCooldown cooldown;
    const QString update = UserErrorFormatter::format(QStringLiteral("update_check_failed"));
    require(!cooldown.shouldShow({}, 0), "empty problems never toast");
    require(cooldown.shouldShow(update, 0), "the first background failure must remain visible");
    require(!cooldown.shouldShow(update, 1000), "identical repeated background failures must not spam playback");
    require(cooldown.shouldShow(QStringLiteral("A different problem"), 2000), "a distinct failure must not be hidden");
    require(
        !cooldown.shouldShow(update, ToastCooldown::DurationMs - 1), "interleaved failures cannot reset deduplication");
    require(cooldown.shouldShow(update, ToastCooldown::DurationMs), "cooldown expiry is based on the last shown toast");
    require(!cooldown.shouldShow(update, ToastCooldown::DurationMs + 1), "expiry starts a new cooldown");
    require(cooldown.shouldShow(update, 0), "a restarted monotonic clock must not suppress problems forever");
    for (int i = 0; i < 100; ++i)
        require(cooldown.shouldShow(QString::number(i), i), "many distinct errors still remain visible");
    require(cooldown.shouldShow(update, 100), "the bounded cache evicts the oldest entry under sustained failures");
    // Exercise the real signal boundary without initializing an account, mpv,
    // or a window. Cross-source background errors share one cooldown, while
    // explicit user retries remain visible immediately.
    Spool::DatabaseManager database;
    Spool::ProviderRegistry registry(&database);
    Spool::ProviderStore store(&registry, &database, nullptr, {}, Spool::ProviderSources::Bundled);
    Spool::SourceHub hub(&registry);
    Spool::PlayerController player(nullptr, hub.playback(), nullptr, {});
    Spool::AppController controller(&database, &hub, nullptr, &player);
    QStringList toasts;
    QList<bool> toastErrors;
    QObject::connect(&controller, &Spool::AppController::toastMessage, [&](const QString& message, bool isError) {
        toasts.append(message);
        toastErrors.append(isError);
    });
    QObject::connect(&registry, &Spool::ProviderRegistry::problem, &controller, &Spool::AppController::showProblem);
    QObject::connect(&store, &Spool::ProviderStore::problem, &controller, &Spool::AppController::showProblem);
    // Registry and store problems are written for the viewer and may name a
    // provider or account; the formatter would reject them as raw detail.
    const QString stopped = QStringLiteral("Jellyfin stopped responding and was turned off");
    registry.problem(stopped, true);
    store.problem(stopped, true);
    require(toasts == QStringList { stopped } && toastErrors == QList<bool> { true },
        "provider problem routes must keep their copy and deduplicate background repeats");
    store.problem(stopped);
    require(toasts.size() == 2 && toasts.last() == stopped && toastErrors.last(),
        "explicit retries bypass background deduplication");
    // Success notices from Spool and providers are not failures, whatever
    // words or punctuation a title or a provider's message contains.
    for (const QString& notice : { QStringLiteral("Renamed"), QStringLiteral("Added to Sci-Fi & Fantasy: Classics"),
             QStringLiteral("Heat downloaded. Available in Downloads offline."),
             QString::fromUtf8("Enable Allow downloads in Settings → Downloads first.") }) {
        controller.showToast(notice);
        require(toasts.last() == notice && !toastErrors.last(), "app and provider notices must be shown as written");
    }
    const auto toastCount = toasts.size();
    emit controller.settings()->errorOccurred(raw);
    require(toasts.size() == toastCount + 1 && toasts.last() == displayed && toastErrors.last(),
        "raw failure detail reaching a toast must be sanitized");
    hub.errorOccurred(raw);
    require(controller.property("errorText").toString() == displayed,
        "the persistent error surface must use the same guard");
    hub.errorOccurred({});
    require(controller.property("errorText").toString().isEmpty(),
        "the persistent error surface must still clear normally");
    // Diagnostics count each shown error by the class format() chose its
    // sentence by; text no class recognises falls back on the context.
    using Family = UserErrorFormatter::Family;
    const struct {
        const char *detail;
        Context context;
        const char *category;
    } categories[] = {
        { "operation_timeout", Context::General, "timeout" },
        { "connection refused", Context::General, "unreachable" },
        { "tls_error: handshake", Context::General, "tls" },
        { "HTTP 401 Unauthorized", Context::General, "sign_in_expired" },
        { "HTTP 403 Forbidden", Context::General, "permission" },
        { "origin_denied", Context::General, "origin_denied" },
        { "400 Bad Request", Context::General, "bad_request" },
        { "track_unavailable", Context::Playback, "track_unavailable" },
        { "item_not_found", Context::General, "media_unavailable" },
        { "not_found", Context::General, "media_unavailable" },
        { "http_410", Context::General, "media_unavailable" },
        { "http_409", Context::General, "conflict" },
        { "conflict", Context::General, "conflict" },
        { "http_429", Context::General, "rate_limited" },
        { "rate_limited", Context::General, "rate_limited" },
        { "http_405", Context::General, "unsupported" },
        { "http_501", Context::General, "unsupported" },
        { "unsupported", Context::General, "unsupported" },
        { "unsupported_operation", Context::General, "unsupported" },
        { "unsupported_capability", Context::General, "unsupported" },
        { "unavailable", Context::General, "unreachable" },
        { "invalid_request", Context::General, "bad_request" },
        { "decoder_error", Context::Playback, "playback" },
        { "update_check_failed", Context::Update, "update_check" },
        { "update download failed", Context::Update, "update_install" },
        { "the gremlins ate it", Context::General, "other" },
        { "internal_error", Context::General, "other" },
        { "internal_error", Context::Playback, "playback" },
        { "internal_error", Context::Update, "update_install" },
    };
    for (const auto& sample : categories) {
        const QString detail = QString::fromLatin1(sample.detail);
        require(UserErrorFormatter::familyName(UserErrorFormatter::classify(detail, sample.context))
                == QLatin1String(sample.category),
            sample.detail);
    }

    // One row per code matched in the app or thrown by any published provider
    // (spool-jellyfin, spool-emby, spool-plex, spool-stremio).
    const struct {
        const char *code;
        Family family;
    } codeTable[] = {
        { "account_locked", Family::Other },
        { "account_mismatch", Family::Other },
        { "action_cancelled", Family::Other },
        { "action_unavailable", Family::Other },
        { "activation_host_required", Family::Other },
        { "addon_configuration_required", Family::Other },
        { "addon_error", Family::Other },
        { "addon_limit", Family::Other },
        { "addons_required", Family::Other },
        { "address_unreachable", Family::Other },
        { "auth_required", Family::SignIn },
        { "cancelled", Family::Other },
        { "catalog_unavailable", Family::Other },
        { "cert_verify", Family::Certificate },
        { "collection_order_unavailable", Family::Other },
        { "collection_unavailable", Family::Other },
        { "command_unavailable", Family::Other },
        { "configuration_changed", Family::Other },
        { "conflict", Family::Conflict },
        { "connect_expired", Family::Other },
        { "connect_server_mismatch", Family::Other },
        { "connect_unavailable", Family::Other },
        { "connection_error", Family::Unreachable },
        { "connection_failed", Family::Unreachable },
        { "connection_refused", Family::Unreachable },
        { "connection_required", Family::Other },
        { "connection_reset", Family::Unreachable },
        { "credentials_required", Family::Other },
        { "cross_origin_stream", Family::Other },
        { "data_too_large", Family::Other },
        { "decode_error", Family::Media },
        { "decoder_error", Family::Media },
        { "dns_error", Family::Unreachable },
        { "dns_failed", Family::Unreachable },
        { "dns_failure", Family::Unreachable },
        { "download_finite_file_unavailable", Family::Other },
        { "download_forbidden", Family::Other },
        { "download_not_finite", Family::Other },
        { "download_not_permitted", Family::Other },
        { "download_over_relay", Family::Other },
        { "download_permission_denied", Family::Other },
        { "download_quality_unavailable", Family::Other },
        { "download_requires_single_file", Family::Other },
        { "download_transcode_forbidden", Family::Other },
        { "download_transcode_not_permitted", Family::Other },
        { "download_transcode_unavailable", Family::Other },
        { "download_unavailable", Family::Other },
        { "duplicate_addon", Family::Other },
        { "eai_again", Family::Unreachable },
        { "econnrefused", Family::Unreachable },
        { "econnreset", Family::Unreachable },
        { "enotfound", Family::Unreachable },
        { "entry_not_found", Family::Other },
        { "entry_unavailable", Family::Other },
        { "etimedout", Family::Timeout },
        { "file_not_found", Family::Other },
        { "forbidden", Family::Permission },
        { "gateway_timeout", Family::Timeout },
        { "header_denied", Family::Other },
        { "home_authentication_failed", Family::Other },
        { "home_identity_mismatch", Family::Other },
        { "home_relink_required", Family::Other },
        { "home_server_identity_mismatch", Family::Other },
        { "host_not_found", Family::Unreachable },
        { "http_400", Family::BadRequest },
        { "http_401", Family::SignIn },
        { "http_403", Family::Permission },
        { "http_404", Family::NotFound },
        { "http_405", Family::Unsupported },
        { "http_408", Family::Timeout },
        { "http_409", Family::Conflict },
        { "http_410", Family::NotFound },
        { "http_422", Family::BadRequest },
        { "http_429", Family::RateLimited },
        { "http_500", Family::Other },
        { "http_501", Family::Unsupported },
        { "http_502", Family::Other },
        { "http_503", Family::Other },
        { "http_504", Family::Timeout },
        { "https_required", Family::Other },
        { "invalid_activation", Family::Other },
        { "invalid_activation_grant", Family::Other },
        { "invalid_address", Family::Other },
        { "invalid_catalog", Family::Other },
        { "invalid_channels", Family::Other },
        { "invalid_collection_entry", Family::Other },
        { "invalid_collection_target", Family::Other },
        { "invalid_command", Family::Other },
        { "invalid_config", Family::SignIn },
        { "invalid_connect_response", Family::Other },
        { "invalid_credentials", Family::Other },
        { "invalid_cursor", Family::Other },
        { "invalid_data", Family::Other },
        { "invalid_download_cleanup", Family::Other },
        { "invalid_download_mode", Family::Other },
        { "invalid_download_quality", Family::Other },
        { "invalid_entry", Family::Other },
        { "invalid_group_action", Family::Other },
        { "invalid_home_response", Family::Other },
        { "invalid_index", Family::Other },
        { "invalid_item_id", Family::Other },
        { "invalid_json", Family::Other },
        { "invalid_limit", Family::Other },
        { "invalid_manifest", Family::Other },
        { "invalid_manifest_behavior_hints", Family::Other },
        { "invalid_manifest_catalogs", Family::Other },
        { "invalid_manifest_id", Family::Other },
        { "invalid_manifest_id_prefixes", Family::Other },
        { "invalid_manifest_name", Family::Other },
        { "invalid_manifest_resources", Family::Other },
        { "invalid_manifest_types", Family::Other },
        { "invalid_manifest_url", Family::Other },
        { "invalid_media_page", Family::Other },
        { "invalid_move", Family::Other },
        { "invalid_origin", Family::Other },
        { "invalid_page", Family::Other },
        { "invalid_pagination", Family::Other },
        { "invalid_pin", Family::Other },
        { "invalid_pin_response", Family::Other },
        { "invalid_position", Family::Other },
        { "invalid_preferences", Family::Other },
        { "invalid_queue", Family::Other },
        { "invalid_queue_destination", Family::Other },
        { "invalid_queue_index", Family::Other },
        { "invalid_redirect", Family::Other },
        { "invalid_remote_play", Family::Other },
        { "invalid_remote_text", Family::Other },
        { "invalid_repeat", Family::Other },
        { "invalid_report", Family::Other },
        { "invalid_request", Family::BadRequest },
        { "invalid_response", Family::Other },
        { "invalid_result", Family::Other },
        { "invalid_sample", Family::Other },
        { "invalid_search", Family::Other },
        { "invalid_server", Family::Other },
        { "invalid_server_url", Family::Other },
        { "invalid_setting", Family::Other },
        { "invalid_shuffle", Family::Other },
        { "invalid_sort", Family::Other },
        { "invalid_stream_headers", Family::Other },
        { "invalid_stream_url", Family::Other },
        { "invalid_streaming_server", Family::Other },
        { "invalid_streams", Family::Other },
        { "invalid_target", Family::Other },
        { "invalid_timeline", Family::Other },
        { "invalid_token", Family::SignIn },
        { "invalid_track", Family::Other },
        { "invalid_url", Family::Other },
        { "invalid_value", Family::Other },
        { "invalid_variant", Family::Other },
        { "invalid_volume", Family::Other },
        { "invalid_window", Family::Other },
        { "invalid_xml", Family::Other },
        { "item_not_found", Family::NotFound },
        { "legacy_addon", Family::Other },
        { "library_item_unusable", Family::Other },
        { "local_files", Family::Other },
        { "logged_out", Family::Other },
        { "media_empty", Family::Other },
        { "media_failed", Family::Other },
        { "media_head_unsupported", Family::Other },
        { "media_unavailable", Family::NotFound },
        { "metadata_unavailable", Family::Other },
        { "method_denied", Family::Other },
        { "missing_entry_id", Family::Other },
        { "missing_id", Family::Other },
        { "multipart_playback_unsupported", Family::Other },
        { "network_error", Family::Unreachable },
        { "network_offline", Family::Unreachable },
        { "no_stream_addons", Family::Other },
        { "not_emby", Family::Other },
        { "not_found", Family::NotFound },
        { "not_jellyfin", Family::Other },
        { "not_signed_in", Family::Other },
        { "nothing_to_play", Family::Other },
        { "offline", Family::Unreachable },
        { "operation_cancelled", Family::Other },
        { "operation_limit", Family::Other },
        { "operation_timeout", Family::Timeout },
        { "origin_denied", Family::OriginDenied },
        { "permission_denied", Family::Permission },
        { "permissions_changed", Family::Other },
        { "pin_expired", Family::Other },
        { "playback_unavailable", Family::Other },
        { "preference_read_only", Family::Other },
        { "preferences_unavailable", Family::Other },
        { "progress_unavailable", Family::Other },
        { "provider_offline", Family::Unreachable },
        { "quality_unavailable", Family::Other },
        { "queue_generation_changed", Family::Other },
        { "queue_limit", Family::Other },
        { "queue_unavailable", Family::Other },
        { "rate_limited", Family::RateLimited },
        { "redirect_limit", Family::Other },
        { "redirect_not_allowed", Family::Other },
        { "redirect_origin_not_allowed", Family::Other },
        { "remote_busy", Family::Other },
        { "remote_confirmation_timeout", Family::Other },
        { "remote_control_unavailable", Family::Other },
        { "remote_current_entry_unknown", Family::Other },
        { "remote_not_connected", Family::Other },
        { "remote_play_unavailable", Family::Other },
        { "remote_position_unknown", Family::Other },
        { "remote_queue_ambiguous", Family::Other },
        { "remote_queue_changed", Family::Other },
        { "remote_queue_too_large", Family::Other },
        { "remote_queue_unavailable", Family::Other },
        { "remote_request_limit", Family::Other },
        { "remote_sequence_exhausted", Family::Other },
        { "remote_target_changed", Family::Other },
        { "render_error", Family::Media },
        { "request_denied", Family::Other },
        { "request_failed", Family::Other },
        { "request_limit", Family::Other },
        { "request_timeout", Family::Timeout },
        { "response_limit", Family::Other },
        { "result_limit", Family::Other },
        { "selected_part_unavailable", Family::Other },
        { "selected_variant_unavailable", Family::Other },
        { "selected_variant_unplayable", Family::Other },
        { "server_unreachable", Family::Unreachable },
        { "service_unavailable", Family::Unreachable },
        { "sign_in_required", Family::Other },
        { "signed_out", Family::Other },
        { "source_changed", Family::Other },
        { "source_unavailable", Family::Other },
        { "speed_test_unavailable", Family::Other },
        { "ssl_error", Family::Certificate },
        { "storage_unavailable", Family::Other },
        { "streaming_server_required", Family::Other },
        { "stremio_error", Family::Other },
        { "target_disconnected", Family::Other },
        { "target_identity_mismatch", Family::Other },
        { "target_not_found", Family::Other },
        { "target_unauthorized", Family::Other },
        { "target_unavailable", Family::Other },
        { "temporarily_unavailable", Family::Unreachable },
        { "timed_out", Family::Timeout },
        { "timeout", Family::Timeout },
        { "tls_error", Family::Certificate },
        { "too_many_requests", Family::RateLimited },
        { "torrent_metadata_unavailable", Family::Other },
        { "torrent_no_video_files", Family::Other },
        { "transcode_unavailable", Family::Other },
        { "unauthorized", Family::SignIn },
        { "unavailable", Family::Unreachable },
        { "unexpected_error", Family::Other },
        { "unsupported", Family::Unsupported },
        { "unsupported_action", Family::Other },
        { "unsupported_addon_resources", Family::Other },
        { "unsupported_capability", Family::Unsupported },
        { "unsupported_collection", Family::Other },
        { "unsupported_condition", Family::Other },
        { "unsupported_operation", Family::Unsupported },
        { "track_unavailable", Family::Track },
        { "unsupported_remote_command", Family::Other },
        { "unsupported_stream", Family::Other },
        { "unsupported_transcode_codec", Family::Other },
        { "update_check_failed", Family::UpdateCheck },
        { "update_failed", Family::Update },
        { "validation_error", Family::BadRequest },
        { "wrong_credentials", Family::Other },
    };
    for (const auto& row : codeTable)
        require(UserErrorFormatter::classify(QString::fromLatin1(row.code)) == row.family, row.code);

    const struct {
        Family family;
        bool passing;
    } mayPassByFamily[] = {
        { Family::Permission, false },
        { Family::SignIn, true },
        { Family::OriginDenied, true },
        { Family::Certificate, true },
        { Family::Timeout, true },
        { Family::Unreachable, true },
        { Family::RateLimited, true },
        { Family::BadRequest, false },
        { Family::Conflict, true },
        { Family::NotFound, false },
        { Family::Unsupported, true },
        { Family::Track, true },
        { Family::Media, true },
        { Family::UpdateCheck, true },
        { Family::Update, true },
        { Family::Other, true },
    };
    require(
        std::size(mayPassByFamily) == size_t(UserErrorFormatter::FamilyCount), "every family has a mayPass verdict");
    for (const auto& row : mayPassByFamily)
        require(UserErrorFormatter::mayPass(row.family) == row.passing,
            qPrintable(UserErrorFormatter::familyName(row.family)));

    for (const char *lasting :
        { "http_400", "http_403", "http_404", "http_410", "not_found", "forbidden", "invalid_request" })
        require(!UserErrorFormatter::mayPass(UserErrorFormatter::classify(QString::fromLatin1(lasting))), lasting);
    for (const char *passing : { "network_error", "host_not_found", "operation_timeout", "unavailable", "rate_limited",
             "timeout", "http_401", "http_405", "http_409", "http_429", "http_500", "http_501", "http_503", "conflict",
             "unsupported", "unsupported_operation", "unsupported_capability" })
        require(UserErrorFormatter::mayPass(UserErrorFormatter::classify(QString::fromLatin1(passing))), passing);
    QStringList names;
    for (int index = 0; index < UserErrorFormatter::FamilyCount; ++index)
        names.append(UserErrorFormatter::familyName(Family(index)));
    names.removeDuplicates();
    require(names.size() == UserErrorFormatter::FamilyCount, "every family needs its own report name");

    std::cout << "User error classification, redaction, bounds and cooldown checks passed\n";
    return EXIT_SUCCESS;
}
