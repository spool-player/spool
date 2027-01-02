#include "ProviderRegistry.h"

#include "../common/AsyncTask.h"
#include "../common/FileLock.h"
#include "../common/HomeNetwork.h"
#include "../common/SavedChanges.h"
#include "../diagnostics/Diagnostics.h"
#include "../platform/CredentialStore.h"
#include "MediaDomain.h"
#include "PortableProvider.h"
#include "ProviderCapabilityContract.h"
#include "ProviderExtensionData.h"
#include "ProviderIssue.h"
#include "ProviderUiContext.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QCoroSignal>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QNetworkInformation>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <limits>
#include <string_view>

namespace Spool {

// Callers pass viewer-facing copy (often with an account or provider name);
// raw provider codes are classified by activationError() before they get here.
void ProviderRegistry::reportProblem(const QString& message, bool background, const QString& accountId)
{
    emit problem(message, background, accountId);
}

namespace {
    const QString kAccountsKey = QString(ProviderAccountsKey);
    const QString kApprovalsKey = QStringLiteral("providers/approvals/1");
    QString folderReadError()
    {
        return QCoreApplication::translate("ProviderRegistry",
            "Spool couldn’t read your folders. Unlock your credential store and restart Spool, or choose your folders "
            "again.");
    }

    QString credentialSaveError(const ProviderModule *owner)
    {
        if (owner && owner->native)
            return QCoreApplication::translate("ProviderRegistry", "Spool couldn’t save your library folders.");
        return QCoreApplication::translate(
            "ProviderRegistry", "Spool couldn’t save this sign-in to the system credential store.");
    }

    constexpr int kNetworkProfileFormat = 6;
    constexpr qint64 kNetworkMaxAge = 24LL * 60 * 60 * 1000;

    // Provider-supplied text shown on one line (account label or detail):
    // control and format characters go, except joiners (U+200C, U+200D) that
    // Persian, Indic and joined emoji need.
    QString plainLine(QString value, qsizetype limit = 0)
    {
        value.removeIf([](QChar c) {
            if (c.isSpace())
                return false;
            return c.category() == QChar::Other_Control
                || (c.category() == QChar::Other_Format && c != QChar(0x200C) && c != QChar(0x200D));
        });
        value = value.simplified();
        return limit > 0 ? value.left(limit) : value;
    }

    QString endpointKey(const QUrl& address)
    {
        if (!address.isValid() || address.host().isEmpty()
            || (address.scheme() != QLatin1String("http") && address.scheme() != QLatin1String("https")))
            return {};
        QUrl endpoint;
        endpoint.setScheme(address.scheme().toLower());
        endpoint.setHost(address.host().toLower());
        endpoint.setPort(address.port(address.scheme() == QLatin1String("https") ? 443 : 80));
        return QString::fromLatin1(QCryptographicHash::hash(endpoint.toEncoded(), QCryptographicHash::Sha256).toHex());
    }

    bool networkRate(double rate)
    {
        // Sanity guard only, not a guessed interface-bandwidth clamp.
        return std::isfinite(rate) && rate >= 1024 && rate <= 100.0e9;
    }

    bool freshNetworkSample(qint64 timestamp, qint64 now, qint64 maxAge = kNetworkMaxAge)
    {
        return timestamp > 0 && timestamp <= now + 5000 && now - timestamp <= maxAge;
    }

    bool networkNumber(const QVariant& value)
    {
        switch (value.metaType().id()) {
        case QMetaType::Int:
        case QMetaType::UInt:
        case QMetaType::LongLong:
        case QMetaType::ULongLong:
        case QMetaType::Float:
        case QMetaType::Double:
            return std::isfinite(value.toDouble());
        default:
            return false;
        }
    }

    bool networkInteger(const QVariant& value, qint64 minimum, qint64 maximum)
    {
        if (!networkNumber(value))
            return false;
        const double number = value.toDouble();
        // A double at 2^63 cannot be represented by a signed wire integer.
        if (number >= 9223372036854775808.0 || std::trunc(number) != number)
            return false;
        bool valid = false;
        const qint64 integer = value.toLongLong(&valid);
        return valid && integer >= minimum && integer <= maximum;
    }

    int demandBand(const QVariantMap& point)
    {
        return std::bit_width(point.value(QStringLiteral("demand-bps")).toULongLong());
    }

    QString networkProfileKey(const QVariantMap& point)
    {
        return QStringLiteral("%1/%2/%3/%4")
            .arg(point.value(QStringLiteral("requests")).toInt())
            .arg(point.value(QStringLiteral("http-version")).toInt())
            .arg(point.value(QStringLiteral("range-bytes")).toLongLong())
            .arg(demandBand(point));
    }

    QVariantMap networkSample(const QVariant& value, qint64 now)
    {
        if (value.metaType().id() != QMetaType::QVariantMap)
            return {};
        const QVariantMap point = value.toMap();
        const auto integer = [&](const char *field, qint64 minimum, qint64 maximum) {
            return networkInteger(point.value(QLatin1String(field)), minimum, maximum);
        };
        const int http = point.value(QStringLiteral("http-version")).toInt();
        const bool winner = point.value(QStringLiteral("winner")).toInt() == 1;
        const double rate = point.value(QStringLiteral("ordered-bytes-per-second")).toDouble();
        const double ttfb = point.value(QStringLiteral("ttfb-ms")).toDouble();
        if (!integer("requests", 1, 32) || !integer("http-version", 0, 30)
            || (http != 0 && http != 11 && http != 20 && http != 30) || !integer("range-bytes", 0, 16 * 1024 * 1024)
            || !integer("updated-at-ms", 1, now + 5000)
            || !freshNetworkSample(point.value(QStringLiteral("updated-at-ms")).toLongLong(), now,
                winner ? 7 * kNetworkMaxAge : kNetworkMaxAge)
            || !integer("source", 2, 2) || !integer("samples", 1, std::numeric_limits<qint64>::max())
            || !networkNumber(point.value(QStringLiteral("ordered-bytes-per-second"))) || !networkRate(rate)
            || !networkNumber(point.value(QStringLiteral("ttfb-ms"))) || ttfb < 0 || ttfb > 60000)
            return {};
        // Native playback knows its negotiated protocol and request shape.
        if (http == 0 || point.value(QStringLiteral("range-bytes")).toLongLong() == 0 || !integer("winner", 0, 1)
            || !integer("demand-bps", winner ? 1 : 0, 1'000'000'000'000LL)
            || (winner && rate * 8 < point.value(QStringLiteral("demand-bps")).toDouble()))
            return {};
        // Copy only the wire contract: provider data and transport diagnostics
        // must never introduce private fields into the persistent history.
        QVariantMap sample;
        for (const char *field : { "requests", "http-version", "range-bytes", "updated-at-ms", "source", "samples" })
            sample.insert(QLatin1String(field), point.value(QLatin1String(field)).toLongLong());
        sample.insert(QStringLiteral("demand-bps"), point.value(QStringLiteral("demand-bps")).toLongLong());
        sample.insert(QStringLiteral("winner"), int(winner));
        sample.insert(QStringLiteral("ordered-bytes-per-second"), rate);
        sample.insert(QStringLiteral("ttfb-ms"), ttfb);
        const auto rtt = point.value(QStringLiteral("path-rtt-ms"));
        if (networkNumber(rtt) && rtt.toDouble() > 0 && rtt.toDouble() <= 60000)
            sample.insert(QStringLiteral("path-rtt-ms"), rtt.toDouble());
        return sample;
    }

    // What the transport learned of its own requests. It is kept for the
    // transport and given back to it unread.
    using NetworkPoints = QMap<QString, QVariantMap>;

    void boundNetworkPoints(NetworkPoints& points)
    {
        const auto age
            = [](const QVariantMap& point) { return point.value(QStringLiteral("updated-at-ms")).toLongLong(); };
        while (points.size() > 64)
            points.erase(std::ranges::min_element(points, {}, age));
    }

    int networkMedium()
    {
        return ProviderRegistry::networkKind();
    }

    NetworkPoints networkPoints(const QVariantMap& saved, qint64 now)
    {
        NetworkPoints points;
        if (!networkInteger(saved.value(QStringLiteral("format")), kNetworkProfileFormat, kNetworkProfileFormat)
            || saved.value(QStringLiteral("medium")).toInt() != networkMedium())
            return points;
        for (const QVariant& value : saved.value(QStringLiteral("transport-samples")).toList()) {
            const QVariantMap point = networkSample(value, now);
            if (!point.isEmpty())
                points.insert(networkProfileKey(point), point);
        }
        boundNetworkPoints(points);
        return points;
    }

    QVariantList networkSamples(const NetworkPoints& points)
    {
        QVariantList samples;
        for (const auto& point : points)
            samples.append(point);
        return samples;
    }

    bool requiresSignIn(const std::exception& error)
    {
        return UserErrorFormatter::classify(QString::fromUtf8(error.what())) == UserErrorFormatter::Family::SignIn;
    }

    bool connectionFailure(const std::exception& error)
    {
        const std::string_view code(error.what());
        return code == "operation_timeout" || code.starts_with("http_5")
            || UserErrorFormatter::classify(QString::fromUtf8(code)) == UserErrorFormatter::Family::Unreachable;
    }

    // The states the pages know. They tell a removal apart by `removing`, and
    // list waiting accounts separately.
    QString connectionStateName(AccountPhase phase)
    {
        switch (phase) {
        case AccountPhase::Starting:
            return QStringLiteral("starting");
        case AccountPhase::NeedsSignIn:
        case AccountPhase::Failed:
            return QStringLiteral("failed");
        case AccountPhase::Running:
            return QStringLiteral("active");
        case AccountPhase::Choosing:
            return QStringLiteral("choose");
        case AccountPhase::Locked:
        case AccountPhase::Off:
            return QStringLiteral("locked");
        case AccountPhase::Waiting:
        case AccountPhase::Removing:
        case AccountPhase::Gone:
            break;
        }
        return {};
    }

    // One sentence for the profile that failed to open; provider codes are
    // grouped by what the viewer can do about them, never shown verbatim.
    QString activationError(const std::exception& error)
    {
        const std::string_view code(error.what());
        if (requiresSignIn(error))
            return QCoreApplication::translate("ProviderRegistry", "Sign in again to use this profile.");
        if (code == "invalid_pin")
            return QCoreApplication::translate("ProviderRegistry", "That PIN wasn’t accepted. Try again.");
        if (code == "permission_denied")
            return QCoreApplication::translate("ProviderRegistry", "This profile doesn’t have access to this server.");
        return UserErrorFormatter::format(QString::fromUtf8(error.what()));
    }

    // The catalogue reads behind Home and the library pages, whose failures
    // become "Some of this library isn't loading."
    QString catalogueOperationName(const QString& operation)
    {
        if (operation == QLatin1String("libraries"))
            return QCoreApplication::translate("ProviderRegistry", "Libraries");
        if (operation == QLatin1String("latest"))
            return QCoreApplication::translate("ProviderRegistry", "Recently added");
        if (operation == QLatin1String("resume"))
            return QCoreApplication::translate("ProviderRegistry", "Continue watching");
        if (operation == QLatin1String("nextUp"))
            return QCoreApplication::translate("ProviderRegistry", "Next Up");
        if (operation == QLatin1String("browse"))
            return QCoreApplication::translate("ProviderRegistry", "Browsing");
        return {};
    }

    // Outcomes that say nothing about the account's health: the request was
    // superseded, cancelled, not something this provider offers, or turned
    // away by Spool's own runtime queue.
    bool healthNeutral(std::string_view code)
    {
        return code == "action_cancelled" || code == "cancelled" || code == "source_changed"
            || code == "source_unavailable" || code == "unsupported_capability" || code == "unsupported_operation"
            || code == "action_unavailable" || code == "account_locked" || code == "operation_limit"
            || code == "queue_limit";
    }

    QString failureWords(const QString& code)
    {
        switch (UserErrorFormatter::classify(code)) {
        case UserErrorFormatter::Family::Timeout:
            return QCoreApplication::translate("ProviderRegistry", "the server took too long.");
        case UserErrorFormatter::Family::NotFound:
            return QCoreApplication::translate("ProviderRegistry", "the server couldn’t find it.");
        case UserErrorFormatter::Family::Permission:
            return QCoreApplication::translate("ProviderRegistry", "this profile isn’t allowed to see it.");
        case UserErrorFormatter::Family::RateLimited:
            return QCoreApplication::translate("ProviderRegistry", "the server asked Spool to slow down.");
        default:
            break;
        }
        // Oversized and unreadable results, as the runtime and bridge reject them.
        if (code == QLatin1String("response_limit") || code == QLatin1String("result_limit")
            || code == QLatin1String("invalid_result") || code == QLatin1String("invalid_media_page")
            || code == QLatin1String("invalid_pagination"))
            return QCoreApplication::translate("ProviderRegistry", "the provider sent something Spool couldn’t read.");
        return QCoreApplication::translate("ProviderRegistry", "the provider reported an error.");
    }

    const QHash<QString, Provider::Capability>& capabilityNames()
    {
        static const QHash<QString, Provider::Capability> names {
            { QStringLiteral("search"), Provider::Search },
            { QStringLiteral("searchItemTypes"), Provider::SearchItemTypes },
            { QStringLiteral("userState"), Provider::UserItemState },
            { QStringLiteral("reporting"), Provider::PlaybackReporting },
            { QStringLiteral("segments"), Provider::Segments },
            { QStringLiteral("groupPlayback"), Provider::GroupPlayback },
            { QStringLiteral("remoteControl"), Provider::RemoteControl },
            { QStringLiteral("streamQuality"), Provider::StreamQuality },
            { QStringLiteral("trickplay"), Provider::Trickplay },
            { QStringLiteral("speedTest"), Provider::SpeedTest },
            { QStringLiteral("downloads"), Provider::Downloads },
            { QStringLiteral("browserDownload"), Provider::BrowserDownload },
            { QStringLiteral("downloadTranscode"), Provider::DownloadTranscode },
            { QStringLiteral("liveTv"), Provider::LiveTv },
        };
        return names;
    }

    Provider::Capabilities capabilitiesOf(const QVariantMap& capabilities, bool pastPlays)
    {
        Provider::Capabilities flags;
        for (auto it = capabilities.cbegin(); it != capabilities.cend(); ++it) {
            if (it.value().toBool())
                flags |= capabilityNames().value(it.key(), Provider::Capability {});
        }
        if (pastPlays && flags.testFlag(Provider::UserItemState))
            flags |= Provider::PastPlays;
        return flags;
    }

    QUrl originOf(const QUrl& url)
    {
        if (url.toString() == QStringLiteral("*"))
            return url;
        QUrl origin;
        origin.setScheme(url.scheme());
        origin.setHost(url.host());
        origin.setPort(url.port());
        return origin;
    }

    bool onThisDevice(const QUrl& url)
    {
        const QString host = url.host().toLower();
        return host == QStringLiteral("localhost") || host.endsWith(QStringLiteral(".localhost"))
            || QHostAddress(host).isLoopback();
    }

    QUrl checkedOrigin(const QUrl& url)
    {
        if (!url.isValid() || url.isRelative() || url.host().isEmpty() || !url.userInfo().isEmpty()
            || url.authority().contains(QLatin1Char('@')) || url.host().contains(QLatin1Char('*')) || url.port() == 0
            || (url.scheme() != QStringLiteral("http") && url.scheme() != QStringLiteral("https")))
            return {};
        QUrl origin = originOf(url);
        if (origin.port() == (origin.scheme() == QStringLiteral("https") ? 443 : 80))
            origin.setPort(-1);
        return origin;
    }

    // A server can have several routes (home, remote, relay). Configuration
    // identifies which grants belong together, never grants access by itself.
    QList<QUrl> serverOrigins(const QVariantMap& configuration)
    {
        QList<QUrl> result;
        const auto add = [&](const QVariant& address) {
            const auto origin = checkedOrigin(QUrl(address.toString(), QUrl::StrictMode));
            if (!origin.isEmpty() && !result.contains(origin))
                result.append(origin);
        };
        add(configuration.value(QStringLiteral("server")));
        if (result.isEmpty())
            return result;
        const auto connections = configuration.value(QStringLiteral("connections")).toList();
        for (const auto& connection : connections)
            add(connection.toMap().value(QStringLiteral("uri")));
        return result;
    }

    // Whether an account set up again may be at another address than before.
    // One that names no server may be anywhere once anything changed.
    bool mayHaveMoved(const QVariantMap& before, const QVariantMap& now)
    {
        const auto was = serverOrigins(before);
        return was.isEmpty() ? before != now : was != serverOrigins(now);
    }

    // Every server a configuration names, whatever for: an add-on, a media host.
    void addNamedOrigins(const QVariant& value, QList<QUrl>& origins)
    {
        if (value.metaType().id() == QMetaType::QVariantMap) {
            for (const auto& entry : value.toMap())
                addNamedOrigins(entry, origins);
        } else if (value.metaType().id() == QMetaType::QVariantList) {
            for (const auto& entry : value.toList())
                addNamedOrigins(entry, origins);
        } else if (value.metaType().id() == QMetaType::QString) {
            if (const auto origin = checkedOrigin(QUrl(value.toString(), QUrl::StrictMode)); !origin.isEmpty())
                origins.append(origin);
        }
    }

    QUrl grantOrigin(const QUrl& url)
    {
        const auto origin = checkedOrigin(url);
        if (origin.isEmpty())
            throw std::runtime_error("origin_denied");
        return origin;
    }

    QJsonObject toJson(const ProviderAccount& account)
    {
        QJsonArray origins;
        for (const QUrl& origin : account.origins)
            origins.append(origin.toString());
        return { { QStringLiteral("id"), account.id }, { QStringLiteral("module"), account.module },
            { QStringLiteral("key"), account.key }, { QStringLiteral("group"), account.group },
            { QStringLiteral("label"), account.label }, { QStringLiteral("detail"), account.detail },
            { QStringLiteral("enabled"), account.enabled }, { QStringLiteral("origins"), origins },
            { QStringLiteral("lastUsed"), account.lastUsed },
            { QStringLiteral("activationFamily"), account.activationFamily },
            { QStringLiteral("activationIdentity"), account.activationIdentity } };
    }

    ProviderAccount fromJson(const QJsonObject& row)
    {
        ProviderAccount account;
        account.id = row.value(QStringLiteral("id")).toString();
        account.module = row.value(QStringLiteral("module")).toString();
        account.key = row.value(QStringLiteral("key")).toString();
        account.group = row.value(QStringLiteral("group")).toString();
        account.label = row.value(QStringLiteral("label")).toString();
        account.detail = row.value(QStringLiteral("detail")).toString();
        account.enabled = row.value(QStringLiteral("enabled")).toBool(true);
        for (const QJsonValue& origin : row.value(QStringLiteral("origins")).toArray())
            account.origins.append(QUrl(origin.toString()));
        account.lastUsed = row.value(QStringLiteral("lastUsed")).toInteger();
        account.activationFamily = row.value(QStringLiteral("activationFamily")).toString();
        account.activationIdentity = row.value(QStringLiteral("activationIdentity")).toString();
        return account;
    }

    bool replacesViewer(const ProviderAccount& candidate, const ProviderAccount& other)
    {
        if (other.id == candidate.id || other.module != candidate.module)
            return false;
        if (!candidate.activationFamily.isEmpty() && other.activationFamily == candidate.activationFamily)
            return other.activationIdentity != candidate.activationIdentity;
        return !candidate.group.isEmpty() && other.group == candidate.group;
    }

    QString rowId(const QJsonValue& row)
    {
        return row.toObject().value(QStringLiteral("id")).toString();
    }

    QSet<QString> rowIds(const QJsonArray& rows)
    {
        QSet<QString> ids;
        for (const auto& row : rows)
            ids.insert(rowId(row));
        return ids;
    }

    // What the credential store holds for an account. The stamp is for later
    // versions; a source never sees it.
    const QString CredentialVersion = QStringLiteral("spool.credentialVersion");

    QString secretOf(const QVariantMap& configuration)
    {
        auto body = QJsonObject::fromVariantMap(configuration);
        body.insert(CredentialVersion, 1);
        return QString::fromUtf8(QJsonDocument(body).toJson(QJsonDocument::Compact));
    }

    // `now` with what another window renewed in `saved` since this one held
    // `before`. Empty when `saved` could not be read: `now` may be the older one.
    QString changedSecret(const QString& saved, const QString& before, const QString& now)
    {
        const auto body = [](const QString& text) { return QJsonDocument::fromJson(text.toUtf8()).object(); };
        const auto held = body(saved);
        return held.isEmpty() ? QString() : secretOf(SavedChanges::apply(held, body(before), body(now)).toVariantMap());
    }

    // What was learned of a server goes with the last account that uses it.
    void forgetUnusedServers(QVariantMap& profiles, QVariantMap& endpoints, const std::vector<ProviderAccount>& kept)
    {
        QSet<QString> ids, used;
        for (const auto& account : kept) {
            ids.insert(account.id);
            used.insert(endpoints.value(account.id).toString());
            for (const QUrl& origin : account.origins)
                used.insert(endpointKey(origin));
        }
        endpoints.removeIf([&](const auto& entry) { return !ids.contains(entry.key()); });
        profiles.removeIf([&](const auto& entry) { return !used.contains(entry.key()); });
    }

    // Makes in the saved list what changed here between `before`, as this
    // window last read or saved it, and `after`. The rest is another window's:
    // a viewer removed there stays removed unless they signed in here again.
    // `ids` receives everyone the list then names.
    std::optional<QString> changedAccountList(const QString& saved, const QJsonObject& before, QJsonObject after,
        const QSet<QString>& signedIn, bool removing, QSet<QString>& ids)
    {
        const auto accounts = QStringLiteral("accounts"), lan = QStringLiteral("lanApproved");
        auto list = QJsonDocument::fromJson(saved.toUtf8()).object();
        bool forget = removing;
        if (list.value(QStringLiteral("format")).toInt(2) != 2)
            return std::nullopt;
        if (list.value(accounts).isArray()) {
            for (const auto& name : { QStringLiteral("activationOptions"), QStringLiteral("startup"),
                     QStringLiteral("networkProfiles"), QStringLiteral("networkEndpoints") })
                list.insert(name,
                    SavedChanges::apply(
                        list.value(name).toObject(), before.value(name).toObject(), after.value(name).toObject()));
            // Approvals are only ever added.
            auto approved = list.value(lan).toArray();
            for (const auto& module : after.value(lan).toArray())
                if (!approved.contains(module))
                    approved.append(module);
            list.insert(lan, approved);

            const auto there = list.value(accounts).toArray(), known = before.value(accounts).toArray();
            auto here = after.value(accounts).toArray();
            const auto removed = rowIds(known) - rowIds(there) - signedIn;
            // This window may have learned more of their server since.
            forget |= !removed.isEmpty();
            for (auto row = here.begin(); row != here.end();)
                row = removed.contains(rowId(*row)) ? here.erase(row) : row + 1;
            list.insert(accounts, SavedChanges::apply(there, known, here));
            after = list;
        }
        ids = rowIds(after.value(accounts).toArray());
        if (forget) {
            std::vector<ProviderAccount> kept;
            for (const auto& row : after.value(accounts).toArray())
                kept.push_back(fromJson(row.toObject()));
            const auto profilesName = QStringLiteral("networkProfiles"),
                       endpointsName = QStringLiteral("networkEndpoints");
            auto profiles = after.value(profilesName).toObject().toVariantMap();
            auto endpoints = after.value(endpointsName).toObject().toVariantMap();
            forgetUnusedServers(profiles, endpoints, kept);
            after.insert(profilesName, QJsonObject::fromVariantMap(profiles));
            after.insert(endpointsName, QJsonObject::fromVariantMap(endpoints));
        }
        return QString::fromUtf8(QJsonDocument(after).toJson(QJsonDocument::Compact));
    }
} // namespace

namespace {
    const QString activationCapability = QStringLiteral("accountActivation");

    void readActivation(ProviderAccount& candidate, const QVariantMap& description)
    {
        const QVariant value = description.value(QStringLiteral("activation"));
        if (!value.isValid()) {
            if (!candidate.activationFamily.isEmpty())
                throw std::runtime_error("activation_identity_changed");
            return;
        }
        const auto map = value.toMap();
        const QVariant family = map.value(QStringLiteral("familyId"));
        const QVariant identity = map.value(QStringLiteral("identityId"));
        if (value.metaType().id() != QMetaType::QVariantMap || family.metaType().id() != QMetaType::QString
            || identity.metaType().id() != QMetaType::QString || family.toString().isEmpty()
            || identity.toString().isEmpty() || family.toString().size() > 256 || identity.toString().size() > 256)
            throw std::runtime_error("invalid_activation");
        if ((!candidate.activationFamily.isEmpty() && candidate.activationFamily != family.toString())
            || (!candidate.activationIdentity.isEmpty() && candidate.activationIdentity != identity.toString()))
            throw std::runtime_error("activation_identity_changed");
        candidate.activationFamily = family.toString();
        candidate.activationIdentity = identity.toString();
    }

    QVariantMap activationOptions(const QVariant& value)
    {
        if (value.metaType().id() != QMetaType::QVariantMap)
            throw std::runtime_error("invalid_activation");
        const auto options = value.toMap();
        if (options.size() > 32)
            throw std::runtime_error("invalid_activation");
        for (auto it = options.cbegin(); it != options.cend(); ++it) {
            if (it.key().isEmpty() || it.key().size() > 128 || it.value().metaType().id() != QMetaType::Bool)
                throw std::runtime_error("invalid_activation");
        }
        return options;
    }
}

ProviderRegistry::ProviderRegistry(DatabaseManager *database, QObject *parent)
    : QObject(parent)
    , m_database(database)
{
    m_loss.setSingleShot(true);
    connect(&m_loss, &QTimer::timeout, this, [this] { setConnection(Connection::Offline); });
    // An account on this device may have come or gone. Whoever says so can be
    // in the middle of a start.
    connect(this, &ProviderRegistry::accountsChanged, this, &ProviderRegistry::updateOffline, Qt::QueuedConnection);
    connect(this, &ProviderRegistry::accountsChanged, this, &ProviderRegistry::shareApprovedServers);
    m_credentialPool.setMaxThreadCount(1);
    m_networkSaveTimer.setSingleShot(true);
    m_networkSaveTimer.setInterval(30000);
    connect(&m_networkSaveTimer, &QTimer::timeout, this, [this] { persist(false); });
    m_credentialRetry.setSingleShot(true);
    m_credentialRetry.setInterval(30000);
    connect(&m_credentialRetry, &QTimer::timeout, this, [this] {
        persist(true);
        const auto left = std::exchange(m_secretsLeft, {});
        for (auto it = left.cbegin(); it != left.cend(); ++it)
            removeSecret(it.key(), it.value());
    });
}

ProviderRegistry::~ProviderRegistry()
{
    // A sign-in on its way may fail after the last event was handled.
    m_closing = true;
    if (m_database)
        m_database->flush();
    m_credentialPool.waitForDone();
    const bool unsaved = m_saveAgain || m_secretsUnsaved;
    if (m_database && (unsaved || m_networkSaveTimer.isActive())) {
        // A pending removal can outlive the event loop. Its database future
        // completes on the worker, so a final edit still follows its result.
        const auto saving = std::exchange(m_removalSave, {});
        const bool removed = saving && saving->result();
        persist(unsaved, removed ? std::make_shared<AccountRemoval>(m_removingAccounts.values()) : nullptr);
    }
    for (const QString& id : m_running.keys())
        stop(id);
    // Each account save hands its credentials to m_credentialPool from the
    // database thread: every queued save gets there before the pool goes.
    if (m_database)
        m_database->flush();
    m_credentialPool.waitForDone();
    if (m_secretsUnsaved)
        qWarning("providers: a renewed sign-in is lost");
}

void ProviderRegistry::setRuntimeEnvironment(QVariantMap device, ScriptRuntime::NetworkHooks hooks)
{
    m_device = std::move(device);
    m_hooks = std::move(hooks);
}

void ProviderRegistry::setDeviceName(const QString& name)
{
    m_device.insert(QStringLiteral("name"), name);
}

void ProviderRegistry::setInstallDirectory(const QString& path)
{
    if (m_installDirectory != path) {
        for (auto it = m_installRevisions.begin(); it != m_installRevisions.end(); ++it)
            ++it.value();
        m_installDirectory = path;
    }
}

void ProviderRegistry::registerPackage(ProviderManifest manifest, QUrl root, bool bundled)
{
    const QString id = manifest.id;
    const auto existing = m_modules.constFind(id);
    if (existing != m_modules.cend()) {
        if (bundled || existing->native
            || ProviderPackage::compareVersions(manifest.version, existing->manifest.version) <= 0)
            return;
    }
    ProviderModule module;
    module.overridesBundled = existing != m_modules.cend() && (existing->bundled || existing->overridesBundled);
    module.manifest = std::move(manifest);
    module.root = std::move(root);
    module.bundled = bundled;
    module.runtime = existing != m_modules.cend() ? existing->runtime : nullptr;
    ++m_installRevisions[id];
    m_modules.insert(id, std::move(module));
}

void ProviderRegistry::loadModules()
{
    QDirIterator bundled(QStringLiteral(":/providers"), QDir::Dirs | QDir::NoDotAndDotDot);
    while (bundled.hasNext()) {
        const QString path = bundled.next();
        QFile file(path + QStringLiteral("/manifest.json"));
        if (!file.open(QIODevice::ReadOnly))
            continue;
        if (auto manifest = ProviderManifest::parse(file.read(ProviderManifest::maxBytes + 1)))
            registerPackage(std::move(*manifest), QUrl(QStringLiteral("qrc") + path + QLatin1Char('/')), true);
    }
    // A build with no install directory runs only what it bundles.
    const auto installed = m_installDirectory.isEmpty() ? QMap<QString, QString> {}
                                                        : ProviderPackage::installedVersions(m_installDirectory);
    for (auto it = installed.cbegin(); it != installed.cend(); ++it) {
        const QString path = it.value() + QStringLiteral("/manifest.json");
        const QFileInfo info(path);
        QFile file(path);
        if (!info.isFile() || info.isSymLink() || !file.open(QIODevice::ReadOnly))
            continue;
        auto manifest = ProviderManifest::parse(file.read(ProviderManifest::maxBytes + 1));
        if (manifest && manifest->id == it.key() && manifest->version == QFileInfo(it.value()).fileName())
            registerPackage(std::move(*manifest), QUrl::fromLocalFile(it.value() + QLatin1Char('/')), false);
        else
            qWarning("providers: skipping an invalid installed manifest");
    }
    emit modulesChanged();
}

QCoro::Task<void> ProviderRegistry::loadApprovals()
{
    const QPointer<ProviderRegistry> guard(this);
    const QVariantMap read = co_await m_database->loadValuesAsync({ kApprovalsKey, QString(ProviderOriginsKey) });
    // A failed read is not "never saved": this session saves no approvals
    // over the ones it could not read.
    if (!guard)
        co_return;
    const QByteArray approvals = read.value(kApprovalsKey).toByteArray();
    const auto document = QJsonDocument::fromJson(approvals);
    if (read.isEmpty() || (!approvals.isEmpty() && !document.isObject())) {
        reportProblem(tr("Spool couldn’t read your provider permissions. Optional features are off."));
        co_return;
    }
    const QString origins = read.value(QString(ProviderOriginsKey)).toString();
    // Anything installed while these were read is newer than what they say.
    const QHash<QString, Approval> installed = std::exchange(m_approvals, {});
    const QJsonObject saved = document.object();
    for (auto it = saved.begin(); it != saved.end(); ++it) {
        const QJsonObject row = it.value().toObject();
        Approval& approval = m_approvals[it.key()];
        approval.approved = row.value(QStringLiteral("approved")).toVariant().toStringList();
        approval.declined = row.value(QStringLiteral("declined")).toVariant().toStringList();
    }
    const QJsonObject sources = QJsonDocument::fromJson(origins.toUtf8()).object();
    for (auto it = sources.begin(); it != sources.end(); ++it) {
        if (it.value().toObject().value(QStringLiteral("channel")) == QStringLiteral("official"))
            m_approvals[it.key()].official = true;
    }
    m_savedApprovals.read(approvalList());
    for (auto it = installed.cbegin(); it != installed.cend(); ++it)
        m_approvals.insert(it.key(), *it);
    m_approvalsLoaded = true;
    if (!installed.isEmpty())
        saveApprovals();
}

void ProviderRegistry::saveApprovals()
{
    // Before the saved ones are read, writing would drop them.
    if (m_approvalsLoaded)
        m_database->updateSetting(kApprovalsKey, m_savedApprovals.save(approvalList()));
}

QJsonObject ProviderRegistry::approvalList() const
{
    QJsonObject root;
    for (auto it = m_approvals.cbegin(); it != m_approvals.cend(); ++it) {
        if (it->approved)
            root.insert(it.key(),
                QJsonObject { { QStringLiteral("approved"), QJsonArray::fromStringList(*it->approved) },
                    { QStringLiteral("declined"), QJsonArray::fromStringList(it->declined) } });
    }
    return root;
}

QStringList ProviderRegistry::grantedCapabilities(const QString& moduleId) const
{
    const ProviderModule *owner = module(moduleId);
    if (!owner)
        return {};
    const Approval approval = m_approvals.value(moduleId);
    // What ships inside the app is as official as the app.
    const bool official = owner->native || (owner->bundled && !owner->overridesBundled) || approval.official;
    QStringList granted = owner->manifest.capabilities;
    for (const QString& name : owner->manifest.knownOptionalCapabilities()) {
        if (official
            || (approval.approved ? approval.approved->contains(name)
                                  : m_approvalsLoaded && ProviderCapabilityContract::knownBeforeApprovalRecords(name)))
            granted.append(name);
    }
    return granted;
}

QStringList ProviderRegistry::capabilitiesAwaitingApproval(const QString& moduleId) const
{
    const ProviderModule *owner = module(moduleId);
    if (!owner)
        return {};
    const QStringList granted = grantedCapabilities(moduleId);
    const QStringList declined = m_approvals.value(moduleId).declined;
    QStringList waiting = owner->manifest.knownOptionalCapabilities();
    waiting.removeIf([&](const QString& name) { return granted.contains(name) || declined.contains(name); });
    return waiting;
}

QStringList ProviderRegistry::addedCapabilities(const ProviderManifest& next) const
{
    const ProviderModule *installed = module(next.id);
    const QStringList granted = grantedCapabilities(next.id);
    const QStringList asked = installed ? installed->manifest.optionalCapabilities : QStringList {};
    QStringList added = next.capabilities;
    added.removeIf([&](const QString& name) { return granted.contains(name); });
    for (const QString& name : next.knownOptionalCapabilities()) {
        if (!granted.contains(name) && !asked.contains(name))
            added.append(name);
    }
    return added;
}

void ProviderRegistry::approveCapabilities(const QString& moduleId, const QStringList& names)
{
    if (postponed([this, moduleId, names] { approveCapabilities(moduleId, names); }))
        return;
    const ProviderModule *owner = module(moduleId);
    if (!owner)
        return;
    QStringList granted = grantedCapabilities(moduleId);
    QStringList approved = owner->manifest.knownOptionalCapabilities();
    approved.removeIf([&](const QString& name) { return !granted.contains(name) && !names.contains(name); });
    if (std::all_of(approved.cbegin(), approved.cend(), [&](const QString& name) { return granted.contains(name); }))
        return;
    Approval& approval = m_approvals[moduleId];
    approval.declined.removeIf([&](const QString& name) { return approved.contains(name); });
    approval.approved = std::move(approved);
    saveApprovals();
    // An account is told what it may use when it starts.
    if (owner->runtime)
        restartModule(moduleId);
    emit modulesChanged();
    emit accountsChanged();
}

void ProviderRegistry::declineCapabilities(const QString& moduleId, const QStringList& names)
{
    QStringList declined = capabilitiesAwaitingApproval(moduleId);
    declined.removeIf([&](const QString& name) { return !names.contains(name); });
    if (declined.isEmpty())
        return;
    const QStringList granted = grantedCapabilities(moduleId);
    QStringList approved = module(moduleId)->manifest.knownOptionalCapabilities();
    approved.removeIf([&](const QString& name) { return !granted.contains(name); });
    Approval& approval = m_approvals[moduleId];
    approval.approved = std::move(approved);
    approval.declined += declined;
    saveApprovals();
    emit modulesChanged();
}

void ProviderRegistry::addNativeModule(ProviderManifest manifest, ProviderModule::NativeFactory factory, QUrl uiRoot)
{
    ProviderModule module;
    module.manifest = std::move(manifest);
    module.native = std::move(factory);
    module.root = std::move(uiRoot);
    module.bundled = true;
    ++m_installRevisions[module.manifest.id];
    m_modules.insert(module.manifest.id, std::move(module));
    emit modulesChanged();
}

const ProviderModule *ProviderRegistry::module(const QString& id) const
{
    const auto found = m_modules.constFind(id);
    return found == m_modules.cend() ? nullptr : &*found;
}

quint64 ProviderRegistry::updateRevision(const QString& id) const
{
    const auto tail = m_installTails.constFind(id);
    if (!m_modules.contains(id) || (tail != m_installTails.cend() && !tail->isFinished()))
        return 0;
    return m_installRevisions.value(id);
}

QStringList ProviderRegistry::moduleIds() const
{
    return m_modules.keys();
}

// Another window removed an account, or may have while this one started.
void ProviderRegistry::readSavedAccounts()
{
    Async::runScoped(
        this, m_database->loadValuesAsync({ kAccountsKey }),
        [this, known = m_savedAccountIds](const QVariantMap& read) {
            if (m_removalSave)
                return; // Reads the list itself when it ends.
            // A save that crossed this read may have the more recent list.
            if (known != m_savedAccountIds)
                return readSavedAccounts();
            const auto list = QJsonDocument::fromJson(read.value(kAccountsKey).toString().toUtf8()).object();
            const auto rows = list.value(QStringLiteral("accounts"));
            if (rows.isArray() && list.value(QStringLiteral("format")).toInt(2) == 2)
                savedAccounts(rowIds(rows.toArray()));
        },
        [](const std::exception_ptr&) {}, "shared accounts");
}

void ProviderRegistry::savedAccounts(const QSet<QString>& ids)
{
    // Only a previously saved viewer can have been removed elsewhere. A new
    // sign-in here may still be waiting for its own save.
    m_missingAccounts = (m_savedAccountIds - ids - m_signedIn - m_removingAccounts) & keptAccountIds();
    m_savedAccountIds = ids | m_missingAccounts;
    if (m_missingAccounts.isEmpty())
        return;
    Async::runScoped(
        this, m_database->pendingRemovals(),
        [this](const std::optional<AccountRemoval>& read) {
            if (!read)
                return;
            m_backupsReadable = true;
            m_backupAccounts = read->backedUp;
            // A removal leaves its mark in the same transaction. Without one,
            // the list was damaged and another window began a new one.
            const QSet<QString> marked(read->ids.cbegin(), read->ids.cend());
            const auto gone = (m_missingAccounts & marked) - m_signedIn - m_removingAccounts;
            m_missingAccounts -= gone;
            m_savedAccountIds -= gone;
            for (const auto& id : gone) {
                stopPublished(m_preparing.value(id));
                forgetAccount(id, false); // Only the removing window signs out on the server.
                finishRemoval(id, false);
            }
            emit accountsChanged();
        },
        [](const std::exception_ptr&) {}, "removed accounts");
}

void ProviderRegistry::finishRemoval(const QString& id, bool starting)
{
    const bool removed = !keepSyncState(id);
    // Another window can still write for this viewer, so only a start is the
    // last to clean up, and only if everything went.
    bool done = starting;
    if (removed)
        emit accountRemoved(id, &done);
    m_database->finishAccountRemoval(id, removed, !removed);
    if (removed)
        removeSecret(id, done);
}

// `last` when nothing else of the account is left.
void ProviderRegistry::removeSecret(const QString& id, bool last)
{
    Async::background(
        [this, id, last] {
            bool removed = false, kept = false;
            withCredentials([&](const auto& listed) {
                kept = listed.contains(id);
                if (!kept)
                    m_storedSecrets->remove(id);
                removed = kept || CredentialStore::remove(id);
            });
            QMetaObject::invokeMethod(
                this,
                [this, id, last, removed, kept] {
                    if (!removed) {
                        m_secretsLeft.insert(id, last);
                        m_credentialRetry.start();
                    } else if (last && !kept) {
                        m_database->finishAccountRemoval(id, false, true);
                    }
                },
                Qt::QueuedConnection);
        },
        &m_credentialPool);
}

bool ProviderRegistry::withCredentials(const std::function<void(const QSet<QString>& listed)>& work)
{
    FileLock lock(m_database->stateDirectory() + QStringLiteral("/credentials.lock"));
    // A keyring can take seconds.
    for (const QDeadlineTimer end(30000); lock.take(m_closing ? FileLock::Closing : 100) == FileLock::State::Busy;)
        if (m_closing ? FileLock::closingLeftMs <= 0 : end.hasExpired())
            return false;
    const auto saved = m_database->savedNow(kAccountsKey).value_or(QString());
    const auto list = QJsonDocument::fromJson(saved.toUtf8())[QStringLiteral("accounts")];
    if (list.isArray())
        work(rowIds(list.toArray()));
    return list.isArray();
}

QSet<QString> ProviderRegistry::keptAccountIds() const
{
    QSet<QString> ids;
    for (const ProviderAccount& account : m_accounts)
        ids.insert(account.id);
    for (const QJsonObject& row : m_unloadedAccounts)
        ids.insert(row.value(QStringLiteral("id")).toString());
    return ids;
}

AccountPhase ProviderRegistry::phase(const QString& accountId) const
{
    const auto entry = std::ranges::find(m_accounts, accountId, &ProviderAccount::id);
    const bool waiting = std::ranges::any_of(m_unloadedAccounts,
        [&](const QJsonObject& row) { return row.value(QStringLiteral("id")).toString() == accountId; });
    if (entry == m_accounts.end() && !waiting)
        return AccountPhase::Gone;
    if (removingAccount(accountId))
        return AccountPhase::Removing;
    return entry == m_accounts.end() ? AccountPhase::Waiting : sourcePhase(*entry);
}

AccountPhase ProviderRegistry::sourcePhase(const ProviderAccount& account) const
{
    const ProviderModule *owner = module(account.module);
    if (m_preparing.contains(account.id))
        return AccountPhase::Starting;
    if (m_expired.contains(account.id) || (owner && owner->native && m_unavailableConfigurations.contains(account.id)))
        return AccountPhase::NeedsSignIn;
    if (m_failedAccounts.contains(account.id) || (owner && owner->failed))
        return AccountPhase::Failed;
    if (const auto running = m_running.constFind(account.id);
        running != m_running.cend() && running->provider && !running->leaving)
        return AccountPhase::Running;
    if (m_lockedAccounts.contains(account.id))
        return AccountPhase::Locked;
    if (m_awaitingChoice.contains(profileSet(account)))
        return AccountPhase::Choosing;
    return account.enabled ? AccountPhase::Starting : AccountPhase::Off;
}

void ProviderRegistry::transition(const QString& accountId, AccountData data)
{
    const auto from = m_announced.value(accountId, AccountPhase::Gone);
    const auto to = phase(accountId);
    // The same phase again matters only when listeners have something to do.
    if (to == from && data == AccountData::Keep)
        return;
    if (to == AccountPhase::Gone)
        m_announced.remove(accountId);
    else
        m_announced.insert(accountId, to);
    m_transitions.enqueue({ accountId, from, to, data });
    // Still telling an earlier one: this follows once everybody has heard it.
    if (m_transitions.size() > 1)
        return;
    while (!m_transitions.isEmpty()) {
        const AccountTransition change = m_transitions.head();
        emit accountChanged(change);
        m_transitions.dequeue();
    }
}

void ProviderRegistry::transitionAll()
{
    QStringList ids;
    for (const QJsonObject& row : m_unloadedAccounts)
        ids.append(row.value(QStringLiteral("id")).toString());
    for (const ProviderAccount& account : m_accounts)
        ids.append(account.id);
    for (const QString& id : std::as_const(ids))
        transition(id);
}

bool ProviderRegistry::postponed(std::function<void()> request)
{
    if (m_transitions.isEmpty())
        return false;
    ++m_postponed;
    QMetaObject::invokeMethod(
        this,
        [this, request = std::move(request)] {
            --m_postponed;
            request();
        },
        Qt::QueuedConnection);
    return true;
}

QStringList ProviderRegistry::expectedAccountIds() const
{
    QStringList ids;
    for (const ProviderAccount& account : m_accounts) {
        if (account.enabled)
            ids.append(account.id);
    }
    for (const QJsonObject& row : m_unloadedAccounts) {
        if (row.value(QStringLiteral("enabled")).toBool(true))
            ids.append(row.value(QStringLiteral("id")).toString());
    }
    return ids;
}

bool ProviderRegistry::anotherViewerSelected(const QString& accountId) const
{
    // A selection still counts when its source could not load.
    auto accounts = m_accounts;
    for (const auto& row : m_unloadedAccounts)
        accounts.push_back(fromJson(row));
    const auto owner = std::ranges::find(accounts, accountId, &ProviderAccount::id);
    return owner != accounts.end() && !owner->enabled && std::ranges::any_of(accounts, [&](const auto& other) {
        return other.enabled && replacesViewer(other, *owner);
    });
}

QVariantList ProviderRegistry::waitingAccounts() const
{
    QVariantList rows;
    for (const auto& row : m_unloadedAccounts) {
        const auto entry = fromJson(row);
        const auto name = entry.label.isEmpty() ? entry.module : entry.label;
        const auto source = entry.detail.isEmpty() ? entry.module : entry.detail;
        rows.append(QVariantMap { { QStringLiteral("id"), entry.id }, { QStringLiteral("viewer"), plainLine(name) },
            { QStringLiteral("label"), plainLine(name == source ? name : tr("%1 on %2").arg(name, source)) } });
    }
    return rows;
}

QString ProviderRegistry::keptAccountsNotice() const
{
    if (m_restoreFailed)
        return tr("Your saved accounts could not be read. They were left unchanged, and accounts added now are not "
                  "kept. Restart Spool to try again.");
    if (m_invalidAccountList)
        return tr("Your saved account list was damaged. Spool kept a copy. You can sign in again.");
    if (m_unloadedAccounts.empty())
        return {};
    return tr("%n saved accounts are waiting because their provider did not load. Add the provider again to get them "
              "back.",
        nullptr, static_cast<int>(m_unloadedAccounts.size()));
}

ProviderAccount *ProviderRegistry::account(const QString& id)
{
    const auto found = std::find_if(m_accounts.begin(), m_accounts.end(), [&](const auto& a) { return a.id == id; });
    return found == m_accounts.end() ? nullptr : &*found;
}

ScriptRuntime *ProviderRegistry::runtimeFor(ProviderModule& module)
{
    if (!module.runtime && !module.native) {
        const QUrl entry = module.file(module.manifest.entry);
        module.runtime = new ScriptRuntime(
            entry.isLocalFile() ? entry.toLocalFile() : entry.toString(), m_device, m_hooks, this, module.manifest.id);
        const QString id = module.manifest.id;
        connect(module.runtime, &ScriptRuntime::event, this, &ProviderRegistry::handleEvent);
        connect(module.runtime, &ScriptRuntime::interrupted, this, [this, id] { handleInterrupted(id); });
    }
    return module.runtime;
}

QCoro::Task<std::vector<ProviderAccount>> ProviderRegistry::withConfigurations(std::vector<ProviderAccount> accounts)
{
    const QPointer<ProviderRegistry> guard(this);
    // Configuration holds credentials, so it lives in the platform's
    // credential store; the keychain can block, so it is read off-thread.
    struct Loaded {
        std::vector<ProviderAccount> accounts;
        QSet<QString> unavailable;
    };
    auto loaded = co_await Async::background(
        [accounts = std::move(accounts), stored = m_storedSecrets]() mutable {
            Loaded result { std::move(accounts), {} };
            for (ProviderAccount& account : result.accounts) {
                const QJsonDocument configuration = QJsonDocument::fromJson(CredentialStore::load(account.id).toUtf8());
                // An empty object is valid provider configuration; only missing,
                // malformed, or non-object records are unavailable.
                if (configuration.isObject()) {
                    account.configuration = configuration.object().toVariantMap();
                    account.configuration.remove(CredentialVersion);
                } else
                    result.unavailable.insert(account.id);
                // A native source without setup may start without a record.
                // Its unchanged empty configuration must never become a write.
                stored->insert(account.id, secretOf(account.configuration));
            }
            return result;
        },
        &m_credentialPool);
    if (!guard)
        co_return {};
    for (const ProviderAccount& account : loaded.accounts) {
        const ProviderModule *source = module(account.module);
        const bool needsRecord = !source || !source->native || source->manifest.needsAccount();
        if (loaded.unavailable.contains(account.id) && needsRecord) {
            qWarning("providers: %s account has no readable configuration", qPrintable(account.module));
            m_unavailableConfigurations.insert(account.id);
            m_failedAccounts.insert(account.id);
        } else if (m_unavailableConfigurations.remove(account.id)) {
            // Readable again, for example after an install that failed before.
            m_failedAccounts.remove(account.id);
        }
    }
    co_return std::move(loaded.accounts);
}

QCoro::Task<void> ProviderRegistry::restore()
{
    QPointer<ProviderRegistry> guard(this);
    // Read before the list: an older list would call off a removal that
    // another window commits in between. This way the next start finishes it.
    auto pending = co_await m_database->pendingRemovals();
    if (!guard)
        co_return;
    const QVariantMap read = co_await m_database->loadValuesAsync({ kAccountsKey });
    if (!guard)
        co_return;
    co_await loadApprovals();
    if (!guard)
        co_return;
    const QString stored = read.value(kAccountsKey).toString();
    auto root = QJsonDocument::fromJson(stored.toUtf8()).object();
    m_restoreFailed = read.isEmpty() || root.value(QStringLiteral("format")).toInt(2) != 2;
    if (m_restoreFailed) {
        root = {};
    } else if (!stored.isEmpty() && !root.value(QStringLiteral("accounts")).isArray()) {
        // The same damage on a second launch needs no second copy. Never
        // replace the original if the copy could not be committed.
        const auto digest = QCryptographicHash::hash(stored.toUtf8(), QCryptographicHash::Sha256).toHex();
        const auto backup = kAccountsKey + QStringLiteral("/invalid/") + QString::fromLatin1(digest);
        auto saved = m_database->commitSetting(backup, stored);
        const bool copied = co_await qCoro(saved).result();
        if (!guard)
            co_return;
        m_restoreFailed = !copied;
        m_invalidAccountList = copied;
        root = {};
        pending = co_await m_database->pendingRemovals(); // with the copy's accounts
        if (!guard)
            co_return;
    }
    m_backupsReadable = pending.has_value();
    m_backupAccounts = pending ? pending->backedUp : BackupAccountOrigins();
    if (accountListUnreadable())
        reportProblem(keptAccountsNotice());
    m_accountListSaved = root.value(QStringLiteral("accounts")).isArray();
    m_savedList = std::make_shared<QJsonObject>(root);
    m_activationOptions = root.value(QStringLiteral("activationOptions")).toObject().toVariantMap();
    m_startupChoices = root.value(QStringLiteral("startup")).toObject().toVariantMap();
    m_networkProfiles = root.value(QStringLiteral("networkProfiles")).toObject().toVariantMap();
    m_networkEndpoints = root.value(QStringLiteral("networkEndpoints")).toObject().toVariantMap();
    // The account envelope remains format 2; only incompatible learned rows
    // are reset, leaving account metadata and credential restoration intact.
    const qsizetype savedProfiles = m_networkProfiles.size();
    for (auto it = m_networkProfiles.begin(); it != m_networkProfiles.end();) {
        if (!networkInteger(
                it.value().toMap().value(QStringLiteral("format")), kNetworkProfileFormat, kNetworkProfileFormat))
            it = m_networkProfiles.erase(it);
        else
            ++it;
    }
    if (m_networkProfiles.size() > 64) {
        const QString key = m_networkProfiles.firstKey();
        storeNetworkProfile(key, m_networkProfiles.value(key).toMap());
    }
    const bool prunedNetworkProfiles = m_networkProfiles.size() != savedProfiles;
    m_lanApprovedModules = root.value(QStringLiteral("lanApproved")).toVariant().toStringList();
    std::vector<ProviderAccount> accounts;
    m_savedAccountIds.clear();
    for (const QJsonValue& row : root.value(QStringLiteral("accounts")).toArray()) {
        ProviderAccount account = fromJson(row.toObject());
        m_savedAccountIds.insert(account.id);
        if (QUuid(account.id).isNull())
            continue;
        if (m_modules.contains(account.module)) {
            accounts.push_back(std::move(account));
        } else {
            qWarning("providers: keeping an account whose source did not load");
            m_unloadedAccounts.push_back(row.toObject());
        }
    }
    accounts = co_await withConfigurations(std::move(accounts));
    if (!guard)
        co_return;
    std::ranges::move(accounts, std::back_inserter(m_accounts));
    // One-time: carry over the Jellyfin sign-ins the native client kept, so
    // an upgrade signs nobody out.
    if (!m_restoreFailed && stored.isEmpty() && m_modules.contains(QStringLiteral("spool.jellyfin"))) {
        const QVariantList legacy = co_await m_database->loadLegacyAccountsAsync();
        if (!guard)
            co_return;
        QHash<QString, qint64> newestPerServer;
        for (const QVariant& value : legacy) {
            const QVariantMap row = value.toMap();
            const QString server = row.value(QStringLiteral("serverId")).toString();
            newestPerServer[server]
                = std::max(newestPerServer.value(server), row.value(QStringLiteral("lastUsed")).toLongLong());
        }
        for (const QVariant& value : legacy) {
            QVariantMap row = value.toMap();
            if (row.value(QStringLiteral("token")).toString().isEmpty())
                continue;
            ProviderAccount account;
            account.id = newAccountId();
            account.module = QStringLiteral("spool.jellyfin");
            account.group = row.value(QStringLiteral("serverId")).toString();
            account.key = row.value(QStringLiteral("userId")).toString() + QLatin1Char('@') + account.group;
            account.label = row.value(QStringLiteral("userName")).toString();
            account.detail = row.value(QStringLiteral("serverName")).toString();
            account.lastUsed = row.take(QStringLiteral("lastUsed")).toLongLong();
            account.enabled = account.lastUsed == newestPerServer.value(account.group);
            account.origins = { originOf(QUrl(row.value(QStringLiteral("server")).toString())) };
            account.configuration = row;
            m_accounts.push_back(std::move(account));
        }
        if (!m_accounts.empty())
            persist(true);
    }
    applyStartupChoices();
    updateOffline();
    m_restored = true;
    if (prunedNetworkProfiles)
        m_networkSaveTimer.start();
    transitionAll();
    // Accounts first: the shell picks its first route when restored changes,
    // from bindings on the account list.
    emit accountsChanged();
    if (pending && retainedAccountsKnown())
        for (const auto& id : pending->ids)
            finishRemoval(id, true);
    emit restoredChanged();
    if (!m_restoreFailed) {
        const auto watch = [this, notice = m_database->removalNotice()] {
            // Deleting or replacing the file drops its watch. Reattach before
            // reading so a removal during the gap cannot go unnoticed.
            if (!m_removalNotice.files().contains(notice)) {
                QFile file(notice);
                if (!file.exists() && file.open(QIODevice::NewOnly | QIODevice::WriteOnly))
                    file.close();
                if (!m_removalNotice.addPath(notice))
                    qWarning("providers: removals in other windows are noticed late");
            }
            readSavedAccounts();
        };
        connect(&m_removalNotice, &QFileSystemWatcher::fileChanged, this, watch);
        watch();
    }
    co_await startEnabled();
    if (guard)
        emit startupSourcesReady();
}

void ProviderRegistry::networkChanged(bool connected)
{
    HomeNetwork::networkChanged();
    if (connected) {
        m_loss.stop();
        setConnection(Connection::Connected);
    } else if (m_connection == Connection::Initial) {
        setConnection(Connection::Offline);
    } else if (m_connection == Connection::Connected && !m_loss.isActive()) {
        m_loss.start(3000);
    }
}

void ProviderRegistry::tryToConnect()
{
    if (offline())
        setConnection(Connection::Overridden);
}

void ProviderRegistry::setConnection(Connection next)
{
    const auto previous = std::exchange(m_connection, next);
    updateOffline();
    // What was tried in vain meanwhile gets its turn with the network.
    if (previous == Connection::Overridden && next == Connection::Connected && m_restored)
        resume();
}

void ProviderRegistry::updateOffline()
{
    // A server on this device needs no network.
    const bool offline
        = m_connection == Connection::Offline && std::ranges::none_of(m_accounts, [](const ProviderAccount& account) {
              return account.enabled && std::ranges::any_of(account.origins, onThisDevice);
          });
    if (std::exchange(m_offline, offline) == offline)
        return;
    emit offlineChanged();
    if (!m_restored)
        return;
    if (!offline) {
        resume();
        return;
    }
    // Retain account data, routes and queue ownership. Removing the
    // runtime instances also stops provider timers and sockets.
    const QStringList inUse = m_inUse ? m_inUse() : QStringList {};
    const auto ids = m_running.keys();
    for (const QString& id : ids) {
        const Running state = m_running.value(id);
        const auto *owner = module(state.module);
        if (owner && !owner->native && !state.draft && !inUse.contains(id))
            stopPublished(id);
    }
    transitionAll();
}

void ProviderRegistry::resume()
{
    Async::runScoped(this, startEnabled(), [] { }, [](const std::exception_ptr&) { }, "resume providers");
}

QCoro::Task<void> ProviderRegistry::startEnabled()
{
    QPointer<ProviderRegistry> guard(this);
    QHash<QString, QStringList> modules;
    for (const ProviderAccount& account : m_accounts) {
        if (account.enabled)
            modules[account.module].append(account.id);
    }
    std::vector<QCoro::Task<void>> startup;
    for (auto ids : modules) {
        std::stable_sort(ids.begin(), ids.end(),
            [this](const QString& a, const QString& b) { return account(a)->lastUsed > account(b)->lastUsed; });
        startup.push_back(startRestored(ids));
    }
    for (auto& pending : startup) {
        try {
            co_await std::move(pending);
        } catch (...) {
            // A failed account must not prevent other accounts' queue restoration.
        }
        if (!guard)
            co_return;
    }
}

QString ProviderRegistry::familyKey(const ProviderAccount& candidate) const
{
    // JSON encoding is injective even when opaque IDs contain punctuation.
    return QString::fromUtf8(
        QJsonDocument(QJsonArray { candidate.module, candidate.activationFamily }).toJson(QJsonDocument::Compact));
}

void ProviderRegistry::clearGrants(const QString& moduleId, const QString& family)
{
    for (auto it = m_familyEpochs.begin(); it != m_familyEpochs.end(); ++it) {
        const auto key = QJsonDocument::fromJson(it.key().toUtf8()).array();
        if (key.at(0).toString() == moduleId && (family.isEmpty() || key.at(1).toString() == family))
            ++it.value();
    }
    for (auto it = m_activationGrants.begin(); it != m_activationGrants.end();) {
        const auto key = QJsonDocument::fromJson(it.key().toUtf8()).array();
        if (key.at(0).toString() == moduleId && (family.isEmpty() || key.at(1).toString() == family))
            it = m_activationGrants.erase(it);
        else
            ++it;
    }
}

QString ProviderRegistry::profileSet(const ProviderAccount& candidate) const
{
    const bool family = !candidate.activationFamily.isEmpty();
    return QString::fromUtf8(
        QJsonDocument(QJsonArray { candidate.module, family ? QStringLiteral("family") : QStringLiteral("group"),
                          family                          ? candidate.activationFamily
                              : candidate.group.isEmpty() ? candidate.id
                                                          : candidate.group })
            .toJson(QJsonDocument::Compact));
}

bool ProviderRegistry::sameProfile(const ProviderAccount& a, const ProviderAccount& b) const
{
    return a.id == b.id
        || (a.module == b.module && !a.activationFamily.isEmpty() && a.activationFamily == b.activationFamily
            && a.activationIdentity == b.activationIdentity);
}

bool ProviderRegistry::startupDefault(const ProviderAccount& candidate) const
{
    const auto choice = m_startupChoices.value(profileSet(candidate)).toMap();
    if (choice.value(QStringLiteral("mode")).toString() != QStringLiteral("always"))
        return false;
    const QString pinned = choice.value(QStringLiteral("account")).toString();
    const auto found = std::find_if(
        m_accounts.cbegin(), m_accounts.cend(), [&](const ProviderAccount& entry) { return entry.id == pinned; });
    return found != m_accounts.cend() && sameProfile(*found, candidate);
}

// Startup choices decide which viewer each set opens before anything starts:
// a pinned profile replaces whoever was last selected, and a set that asks
// starts no one until a viewer is chosen.
void ProviderRegistry::applyStartupChoices(const QString& moduleId)
{
    for (auto it = m_startupChoices.begin(); it != m_startupChoices.end();) {
        if (!moduleId.isEmpty() && QJsonDocument::fromJson(it.key().toUtf8()).array().first() != moduleId) {
            ++it;
            continue;
        }
        const auto choice = it.value().toMap();
        const QString mode = choice.value(QStringLiteral("mode")).toString();
        const ProviderAccount *pinned = account(choice.value(QStringLiteral("account")).toString());
        const bool members = std::any_of(m_accounts.cbegin(), m_accounts.cend(),
            [&](const ProviderAccount& entry) { return profileSet(entry) == it.key(); });
        if (!members && std::ranges::any_of(m_unloadedAccounts, [&](const QJsonObject& row) {
                return profileSet(fromJson(row)) == it.key();
            })) {
            ++it;
            continue;
        }
        if (!members || (mode != QStringLiteral("ask") && mode != QStringLiteral("always"))
            || (mode == QStringLiteral("always") && (!pinned || profileSet(*pinned) != it.key()))) {
            it = m_startupChoices.erase(it);
            continue;
        }
        if (mode == QStringLiteral("ask"))
            m_awaitingChoice.insert(it.key());
        for (ProviderAccount& entry : m_accounts) {
            if (profileSet(entry) == it.key())
                entry.enabled = mode == QStringLiteral("always") && sameProfile(entry, *pinned);
        }
        ++it;
    }
    if (!m_startupChoices.isEmpty())
        persist();
}

QString ProviderRegistry::runtimeSourceId(const QString& sourceId) const
{
    return m_running.value(sourceId).runtimeId;
}

bool ProviderRegistry::lastUsedIdentity(const ProviderAccount& candidate) const
{
    // A person was last used when any of their servers was.
    qint64 latest = candidate.lastUsed;
    for (const auto& other : m_accounts) {
        if (sameProfile(other, candidate))
            latest = std::max(latest, other.lastUsed);
    }
    for (const auto& other : m_accounts) {
        if (other.module != candidate.module || sameProfile(other, candidate))
            continue;
        if (!other.activationFamily.isEmpty() && other.activationFamily != candidate.activationFamily)
            continue;
        if (other.lastUsed > latest)
            return false;
    }
    return true;
}

QCoro::Task<void> ProviderRegistry::startRestored(QStringList ids)
{
    // Home identities are decided newest-first, before another saved source
    // may reuse the in-memory authorization. Unrelated modules still start normally.
    QPointer<ProviderRegistry> guard(this);
    std::vector<QCoro::Task<void>> pending;
    for (const auto& id : ids) {
        if (!guard)
            co_return;
        if (const auto *entry = account(id); entry && entry->enabled) {
            if (grantedCapabilities(entry->module).contains(activationCapability))
                co_await start(id);
            else
                pending.push_back(start(id));
        }
    }
    for (auto& task : pending) {
        try {
            co_await std::move(task);
        } catch (...) {
        }
        if (!guard)
            co_return;
    }
}

void ProviderRegistry::commitSelection(const ProviderAccount& candidate)
{
    m_awaitingChoice.remove(profileSet(candidate));
    QStringList retired;
    QStringList revoked;
    for (auto& other : m_accounts) {
        if (replacesViewer(candidate, other)) {
            if (other.enabled)
                revoked.append(other.id);
            other.enabled = false;
            retired.append(other.id);
        }
    }
    // All of them, before any source goes.
    for (const auto& id : revoked)
        announceStop(id, AccountData::Suspend);
    for (const auto& id : retired)
        stop(id);
    // Those not in use were being asked about, or were still opening.
    transitionAll();
}

QCoro::Task<void> ProviderRegistry::start(
    QString accountId, QString reason, bool select, std::optional<ProviderAccount> replacement)
{
    const auto *saved = account(accountId);
    bool selected = false;
    QPointer<ProviderRegistry> selectionGuard(this);
    const auto selectionFinished = qScopeGuard([selectionGuard, accountId, select, &selected] {
        if (selectionGuard && select)
            emit selectionGuard->accountSelectionFinished(accountId, selected);
    });
    if ((!saved && !replacement) || m_preparing.contains(accountId) || removingAccount(accountId))
        co_return;
    ProviderAccount candidate = replacement ? *replacement : *saved;
    if (!m_modules.contains(candidate.module))
        co_return;
    const bool linked = reason == QStringLiteral("linked") && replacement.has_value();
    const bool hadAccount = saved != nullptr;
    if (saved) {
        candidate.activationFamily = saved->activationFamily;
        candidate.activationIdentity = saved->activationIdentity;
    }
    if (!select && !replacement && m_running.value(accountId).provider)
        co_return;
    ProviderModule& module = m_modules[candidate.module];
    // Asked for by hand, it is tried all the same.
    if (offline() && !module.native && !select)
        co_return;
    const bool replacesRecord = replacement && (select || (module.native && reason == QStringLiteral("settings")));
    if (m_unavailableConfigurations.contains(accountId) && (!replacesRecord || candidate.configuration.isEmpty())) {
        reportProblem(module.native ? folderReadError()
                                    : tr("Saved configuration for %1 is unavailable. Unlock your credential store "
                                         "and restart Spool, or sign in again.")
                                          .arg(candidate.label),
            !select);
        co_return;
    }
    m_failedAccounts.remove(accountId);
    m_lockedAccounts.remove(accountId);
    m_accountErrors.remove(accountId);
    const QString preparedId = QStringLiteral("prepare-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const quint64 generation = ++m_nextGeneration;
    Running prepared;
    prepared.module = candidate.module;
    prepared.runtimeId = preparedId;
    prepared.accountId = accountId;
    prepared.generation = generation;
    prepared.origins = candidate.origins;
    prepared.enableOnCommit = select || candidate.enabled;
    for (const QString& origin : module.manifest.origins)
        prepared.origins.append(QUrl(origin));
    prepared.declaredCapabilities = ProviderCapabilityContract::declarations(grantedCapabilities(candidate.module));
    if (!candidate.activationFamily.isEmpty() || prepared.declaredCapabilities.value(activationCapability).toBool())
        prepared.activationApproval = std::make_shared<std::atomic_bool>(false);
    const auto native = module.native;
    QPointer<ScriptRuntime> runtime(native ? nullptr : runtimeFor(module));
    QPointer<ProviderRegistry> guard(this);
    m_preparing.insert(accountId, preparedId);
    m_running.insert(preparedId, prepared);
    m_runtimeSources.insert(preparedId, preparedId);
    const auto current = [&] {
        return guard && m_preparing.value(accountId) == preparedId
            && m_running.value(preparedId).generation == generation && (native || runtime);
    };
    const auto cleanup = qScopeGuard([guard, preparedId, accountId] {
        if (guard && guard->m_running.contains(preparedId)) {
            guard->stop(preparedId);
            guard->transition(accountId);
        }
    });
    emit accountsChanged();
    transition(accountId);
    // Whoever hears of the start may give it up before anything opens.
    if (m_postponed)
        co_await Async::deferred(QtFuture::makeReadyVoidFuture());
    if (!current())
        co_return;
    QVariantMap description;
    QVariantMap created;
    QVariant grant;
    bool authorizedFamily = false;
    std::unique_ptr<Provider> nativeCandidate;
    try {
        if (!native) {
            const auto savedOptions = m_activationOptions.value(familyKey(candidate)).toMap();
            candidate.configuration.insert(savedOptions);
            created = co_await runtime->addSource(preparedId, candidate.configuration, prepared.origins,
                prepared.declaredCapabilities, false, prepared.activationApproval);
            if (!current())
                co_return;
            description = co_await runtime->call(preparedId, QStringLiteral("describe"));
            if (!current())
                co_return;
            readActivation(candidate, description);
            updateCapabilities(preparedId,
                description.contains(QStringLiteral("capabilities"))
                    ? ProviderCapabilityContract::decodeOffers(description.value(QStringLiteral("capabilities")))
                    : QVariantMap {});
            const bool hasFamily = !candidate.activationFamily.isEmpty();
            const bool requiresActivation
                = m_running.value(preparedId).capabilities.value(activationCapability).toBool();
            if (hasFamily && !requiresActivation)
                throw std::runtime_error("unsupported_capability");
            if (requiresActivation) {
                const quint64 epoch = hasFamily ? m_familyEpochs[familyKey(candidate)] : 0;
                // Metadata alone is not permission, but remembers the boundary even
                // when this source stays locked or a PIN is cancelled.
                if (auto *entry = account(accountId); hasFamily && entry && entry->activationFamily.isEmpty()) {
                    entry->activationFamily = candidate.activationFamily;
                    entry->activationIdentity = candidate.activationIdentity;
                    persist();
                }
                const auto options = m_activationOptions.value(familyKey(candidate)).toMap();
                if (options != savedOptions) {
                    candidate.configuration.insert(options);
                    m_running[preparedId].pendingConfiguration.clear();
                    m_running[preparedId].pendingEvents.clear();
                    m_running[preparedId].pendingOptions.clear();
                    runtime->removeSource(preparedId);
                    created = co_await runtime->addSource(preparedId, candidate.configuration, prepared.origins,
                        prepared.declaredCapabilities, false, prepared.activationApproval);
                    if (!current())
                        co_return;
                    description = co_await runtime->call(preparedId, QStringLiteral("describe"));
                    if (!current())
                        co_return;
                    readActivation(candidate, description);
                    updateCapabilities(preparedId,
                        description.contains(QStringLiteral("capabilities"))
                            ? ProviderCapabilityContract::decodeOffers(
                                  description.value(QStringLiteral("capabilities")))
                            : QVariantMap {});
                }
                if (!m_running.value(preparedId).capabilities.value(activationCapability).toBool())
                    throw std::runtime_error("unsupported_capability");
                const quint64 activationRevision
                    = m_running.value(preparedId).capabilityRevisions.value(activationCapability);
                const auto requireActivation = [&] {
                    if (!m_running.value(preparedId).capabilities.value(activationCapability).toBool()
                        || m_running.value(preparedId).capabilityRevisions.value(activationCapability)
                            != activationRevision)
                        throw std::runtime_error("unsupported_capability");
                };
                const QString activationScope = QUuid::createUuid().toString(QUuid::WithoutBraces);
                const quint64 activationCall = ++m_nextCapabilityCall;
                m_running[preparedId].capabilityCalls.insert(activationCall, { activationCapability, activationScope });
                const auto finishActivation = qScopeGuard([guard, preparedId, generation, activationCall] {
                    if (guard && guard->m_running.value(preparedId).generation == generation)
                        guard->m_running[preparedId].capabilityCalls.remove(activationCall);
                });
                const auto cached = m_activationGrants.value(familyKey(candidate));
                const bool family = hasFamily && cached.runtime == runtime && cached.generation != 0
                    && cached.identity == candidate.activationIdentity;
                const bool lastUsed = lastUsedIdentity(candidate);
                if (hasFamily && (reason == QStringLiteral("startup") || reason == QStringLiteral("restart"))
                    && !lastUsed && !family && !startupDefault(candidate)) {
                    m_lockedAccounts.insert(accountId);
                    co_return;
                }
                QVariantMap arguments { { QStringLiteral("reason"),
                                            linked                                    ? QStringLiteral("linked")
                                                : family                              ? QStringLiteral("family")
                                                : reason == QStringLiteral("restart") ? QStringLiteral("startup")
                                                                                      : reason },
                    { QStringLiteral("lastUsed"), lastUsed } };
                if (family && cached.value.isValid())
                    arguments.insert(QStringLiteral("grant"), cached.value);
                bool activated = false;
                for (int attempt = 0; attempt < 8; ++attempt) {
                    const auto result
                        = co_await runtime->call(preparedId, QStringLiteral("activate"), arguments, activationScope);
                    if (!current())
                        co_return;
                    requireActivation();
                    if (result.contains(QStringLiteral("pick"))) {
                        const QVariant picker = result.value(QStringLiteral("pick"));
                        if (picker.metaType().id() != QMetaType::QVariantMap)
                            throw std::runtime_error("invalid_activation");
                        // Background restore never interrupts Home with a profile/PIN
                        // chooser. Protected viewers stay locked until explicitly chosen.
                        if (reason == QStringLiteral("startup")) {
                            qInfo("providers: %s account waits to be unlocked", qPrintable(candidate.module));
                            m_lockedAccounts.insert(accountId);
                            co_return;
                        }
                        const auto answer = co_await pickResult(preparedId, picker.toMap(), true, activationScope);
                        if (!current())
                            co_return;
                        requireActivation();
                        if (!answer.submitted) {
                            m_lockedAccounts.insert(accountId);
                            co_return;
                        }
                        // No picker value can replace reason, identity, or proof.
                        arguments.insert(QStringLiteral("answers"), answer.values);
                        continue;
                    }
                    if (result.contains(QStringLiteral("grant"))) {
                        grant = result.value(QStringLiteral("grant"));
                        ProviderExtensionData::validateValue(grant, 16 * 1024, "invalid_activation");
                    }
                    activated = true;
                    break;
                }
                if (!activated)
                    throw std::runtime_error("invalid_activation");
                description = co_await runtime->call(preparedId, QStringLiteral("describe"));
                if (!current())
                    co_return;
                requireActivation();
                readActivation(candidate, description);
                if (hasFamily != !candidate.activationFamily.isEmpty()
                    || (hasFamily && m_familyEpochs.value(familyKey(candidate)) != epoch))
                    throw std::runtime_error("source_changed");
                updateCapabilities(preparedId,
                    description.contains(QStringLiteral("capabilities"))
                        ? ProviderCapabilityContract::decodeOffers(description.value(QStringLiteral("capabilities")))
                        : QVariantMap {});
                requireActivation();
                authorizedFamily = hasFamily;
            }
        } else {
            nativeCandidate.reset(native(accountId, candidate.configuration, this));
        }
    } catch (const std::exception& error) {
        if (!current())
            co_return;
        Diagnostics::userError(QString::fromUtf8(error.what()));
        Diagnostics::Report::recordProviderError(candidate.module, QString::fromUtf8(error.what()));
        const bool signIn = requiresSignIn(error);
        if (signIn)
            m_expired.insert(accountId);
        const QString message = activationError(error);
        m_accountErrors.insert(accountId, message);
        // A rejected PIN leaves the profile waiting for its unlock; anything
        // else is a failure to open it.
        if (!m_running.value(accountId).provider) {
            if (std::string_view(error.what()) == "invalid_pin")
                m_lockedAccounts.insert(accountId);
            else
                m_failedAccounts.insert(accountId);
        }
        // Keep a stable summary alongside the redacted diagnostic cause.
        qWarning("providers: %s account did not open (%s)", qPrintable(candidate.module),
            signIn ? "sign-in required" : "failed");
        // Explicit setup and switches report beside their actionable profile tile.
        if (!select)
            reportProblem(message, true);
        co_return;
    }
    if (!current())
        co_return;
    candidate.configuration.insert(m_running.value(preparedId).pendingConfiguration);
    if (select) {
        candidate.enabled = true;
        candidate.lastUsed = QDateTime::currentMSecsSinceEpoch();
        for (const auto& other : m_accounts)
            candidate.lastUsed = std::max(candidate.lastUsed, other.lastUsed + 1);
    }
    // A saved account's provider may correct the line sign-in stored. A
    // sign-in or reconnect keeps the line its own result gave.
    if (const QVariant detail = description.value(QStringLiteral("detail"));
        (!replacement || reason == QStringLiteral("restart")) && detail.metaType().id() == QMetaType::QString)
        candidate.detail = plainLine(detail.toString(), 256);
    if (select || authorizedFamily)
        commitSelection(candidate);
    stopPublished(accountId);
    if (!current())
        co_return;
    if (auto *entry = account(accountId)) {
        // The line was measured to the address the account had. At another
        // it has no number until a film or a test comes from there.
        if (replacesRecord && mayHaveMoved(entry->configuration, candidate.configuration))
            m_networkEndpoints.remove(accountId);
        const auto before = std::exchange(entry->configuration, candidate.configuration);
        *entry = candidate;
        followServer(*entry, before);
    } else {
        m_accounts.push_back(candidate);
    }
    Running active = m_running.take(preparedId);
    active.pastPlays = created.value(QStringLiteral("pastPlays")).toBool();
    m_preparing.remove(accountId);
    m_runtimeSources[preparedId] = accountId;
    const auto pendingEvents = std::move(active.pendingEvents);
    const auto pendingOptions = std::move(active.pendingOptions);
    active.pendingConfiguration.clear();
    if (active.activationApproval)
        active.activationApproval->store(true);
    active.provider = native ? nativeCandidate.release()
                             : new PortableProvider(this, accountId, candidate.label,
                                   capabilitiesOf(active.capabilities, active.pastPlays), description, this);
    m_running.insert(accountId, std::move(active));
    if (authorizedFamily) {
        clearGrants(candidate.module, candidate.activationFamily);
        m_activationGrants.insert(familyKey(candidate), { candidate.activationIdentity, runtime, generation, grant });
    }
    m_lockedAccounts.remove(accountId);
    m_unavailableConfigurations.remove(accountId);
    m_expired.remove(accountId);
    m_accountErrors.remove(accountId);
    if (replacesRecord)
        m_signedIn.insert(accountId);
    persist(true, {}, replacesRecord ? accountId : QString());
    emit sourceStarted(m_running[accountId].provider);
    transition(accountId);
    emit capabilitiesChanged(accountId);
    // Choosing a viewer brings their other servers in this family along,
    // authorized by the proof just granted rather than another prompt.
    QStringList siblings;
    if (select && authorizedFamily) {
        for (ProviderAccount& other : m_accounts) {
            if (other.id != accountId && sameProfile(other, candidate) && !m_running.value(other.id).provider
                && !m_preparing.contains(other.id)) {
                other.enabled = true;
                siblings.append(other.id);
            }
        }
        if (!siblings.isEmpty())
            persist();
    }
    emit accountsChanged();
    for (const QString& sibling : std::as_const(siblings))
        Async::runScoped(this, start(sibling), [] { }, [](const std::exception_ptr&) { }, "provider family");
    selected = select;
    if (linked || !hadAccount || (select && replacement))
        emit accountAdded(accountId);
    if (!pendingOptions.isEmpty())
        handleEvent(preparedId, QStringLiteral("activationConfiguration"),
            { { QStringLiteral("configuration"), pendingOptions } });
    for (const auto& event : pendingEvents)
        handleEvent(preparedId, event.first, event.second);
}

void ProviderRegistry::stopPublished(const QString& sourceId, bool signOut)
{
    const auto running = m_running.find(sourceId);
    if (running == m_running.end())
        return;
    const Running state = running.value();
    m_running.erase(running);
    if (state.activationApproval)
        state.activationApproval->store(false);
    // What a generation reported ends with it; a replacement already
    // starting keeps its own report.
    if (const auto reported = m_reportedIssues.constFind(state.accountId);
        reported != m_reportedIssues.cend() && reported->generation == state.generation)
        m_reportedIssues.erase(reported);
    if (state.provider)
        m_operationFailures.remove(state.accountId);
    m_runtimeSources.remove(state.runtimeId);
    if (m_preparing.value(state.accountId) == sourceId)
        m_preparing.remove(state.accountId);
    cancelNetworkConsent(sourceId);
    if (ScriptRuntime *runtime = m_modules.value(state.module).runtime) {
        // Only after the local removal commits may the old instance end the
        // server session.
        runtime->removeSource(state.runtimeId, signOut && state.provider);
    }
    emit contextSourceStopped(sourceId);
    emit capabilitiesChanged(sourceId);
    if (state.provider) {
        emit sourceStopped(sourceId);
        state.provider->shutdown();
        state.provider->deleteLater();
    }
    emit accountsChanged();
}

void ProviderRegistry::announceStop(const QString& sourceId, AccountData data)
{
    stopPublished(m_preparing.value(sourceId));
    if (data == AccountData::Keep || !account(sourceId))
        return;
    if (const auto running = m_running.find(sourceId); running != m_running.end())
        running->leaving = true;
    transition(sourceId, data);
}

void ProviderRegistry::stop(const QString& sourceId, AccountData data)
{
    announceStop(sourceId, data);
    stopPublished(sourceId);
}

void ProviderRegistry::stopForReplacement(const QString& sourceId)
{
    stopPublished(m_preparing.value(sourceId));
    const auto *entry = account(sourceId);
    if (!entry || !m_running.value(sourceId).provider) {
        stop(sourceId);
        return;
    }
    // Its viewer may have to prove who they are before the replacement opens.
    stop(sourceId, entry->activationFamily.isEmpty() ? AccountData::Hold : AccountData::Suspend);
}

void ProviderRegistry::restartModule(const QString& moduleId, bool retryInterrupted)
{
    if (!retryInterrupted)
        clearGrants(moduleId);
    for (const QString& id : m_running.keys()) {
        if (m_running.value(id).module == moduleId)
            stopForReplacement(id);
    }
    ProviderModule& module = m_modules[moduleId];
    auto *previous = std::exchange(module.runtime, nullptr);
    if (retryInterrupted && previous) {
        // Only retrying the same installed code may carry its in-memory
        // approvals into the replacement runtime.
        for (auto& grant : m_activationGrants) {
            if (grant.runtime == previous)
                grant.runtime = runtimeFor(module);
        }
    }
    delete previous;
    module.failed = false;
    transitionAll();
    QStringList ids;
    for (const ProviderAccount& account : m_accounts) {
        if (account.enabled && account.module == moduleId)
            ids.append(account.id);
    }
    std::stable_sort(ids.begin(), ids.end(),
        [this](const QString& a, const QString& b) { return account(a)->lastUsed > account(b)->lastUsed; });
    Async::runScoped(this, startRestored(ids), [] { }, [](const std::exception_ptr&) { }, "provider restart");
}

void ProviderRegistry::forgetRemovedOrigins(const AccountRemoval& removal, const QSet<QString>& live)
{
    QList<QUrl> removedOrigins, keptOrigins;
    const auto collect = [&](const ProviderAccount& entry) {
        (removal.ids.contains(entry.id) ? removedOrigins : keptOrigins).append(entry.origins);
        // Setup omits servers already declared by the provider.
        if (const auto *owner = module(entry.module); owner && live.contains(entry.id))
            for (const auto& origin : owner->manifest.origins)
                if (origin != QLatin1String("*"))
                    keptOrigins.append(QUrl(origin));
    };
    for (const auto& entry : m_accounts)
        collect(entry);
    for (const auto& row : m_unloadedAccounts)
        collect(fromJson(row));
    // Match retireAccounts for earlier sign-ins and the last removal.
    for (const auto& [id, copy] : std::as_const(m_backupAccounts).asKeyValueRange()) {
        const bool gone = live.isEmpty() || removal.ids.contains(id)
            || (!live.contains(id) && copy.identities.intersects(removal.identities));
        (gone ? removedOrigins : keptOrigins).append(copy.origins);
    }
    removedOrigins.removeIf([&](const auto& url) {
        return std::ranges::any_of(
            keptOrigins, [&](const auto& other) { return domainCovers(grantedDomain(other), url); });
    });
    if (!removedOrigins.isEmpty())
        emit accountOriginsRemoving(removedOrigins, keptOrigins);
}

QFuture<bool> ProviderRegistry::persist(
    bool credentials, std::shared_ptr<AccountRemoval> removal, const QString& signIn)
{
    if (m_restoreFailed)
        return {};
    // An intervening save must see either the committed removal or the
    // restored account. Never queue a second, speculative account list.
    // The continuation future can still be unstarted while SQLite is busy.
    if (m_removalSave) {
        m_saveAgain = true;
        return {};
    }
    auto startup = m_startupChoices;
    auto options = m_activationOptions;
    auto endpoints = m_networkEndpoints;
    const auto removed = removal ? removal->ids : QStringList {};
    const auto omit = [&](const ProviderAccount& entry) {
        if (!removed.contains(entry.id))
            return false;
        if (!entry.module.isEmpty() && !entry.key.isEmpty())
            removal->identities.insert({ entry.module, entry.key });
        retireProfile(entry, removed, startup, options, endpoints);
        return true;
    };
    QJsonArray rows;
    QSet<QString> ids;
    QHash<QString, QString> secrets;
    for (const ProviderAccount& account : m_accounts) {
        if (omit(account))
            continue;
        rows.append(toJson(account));
        ids.insert(account.id);
        // Never replace a temporarily unreadable keyring entry with {} when
        // another account starts, changes settings, or is removed.
        if (m_unavailableConfigurations.contains(account.id))
            continue;
        secrets.insert(account.id, secretOf(account.configuration));
    }
    for (const QJsonObject& row : m_unloadedAccounts) {
        if (!removed.isEmpty() && omit(fromJson(row)))
            continue;
        rows.append(row);
        ids.insert(row.value(QStringLiteral("id")).toString());
    }
    // An interrupted save can prompt again, but cannot leave trust behind
    // for a removed account. Other hosts may belong to no account at all.
    if (removal && retainedAccountsKnown())
        forgetRemovedOrigins(*removal, ids);
    const QJsonObject list { { QStringLiteral("format"), 2 }, { QStringLiteral("accounts"), rows },
        { QStringLiteral("activationOptions"), QJsonObject::fromVariantMap(options) },
        { QStringLiteral("startup"), QJsonObject::fromVariantMap(startup) },
        { QStringLiteral("networkProfiles"), QJsonObject::fromVariantMap(m_networkProfiles) },
        { QStringLiteral("networkEndpoints"), QJsonObject::fromVariantMap(endpoints) },
        { QStringLiteral("lanApproved"), QJsonArray::fromStringList(m_lanApprovedModules) } };
    const auto named = std::make_shared<QSet<QString>>();
    QFuture<bool> saved = m_database->updateSetting(
        kAccountsKey,
        [before = m_savedList, list, signedIn = m_signedIn, removing = bool(removal), named](
            const QString& stored) { return changedAccountList(stored, *before, list, signedIn, removing, *named); },
        removal);
    // The credential store follows the account list, never leads it: once
    // this save has run, a credential goes to an account that is on the saved
    // list at that moment, and is removed for one that is not. So a list that
    // was not saved (the disk filled, the session saves nothing) still lets
    // the accounts durable state holds take a new secret.
    // Runs where saved finishes, on the database thread, in commit order;
    // the destructor flushes the database before this pool goes.
    // The caller gets the commit's own answer, which nothing done about the
    // credentials can change: a removal acts on what the list now says.
    const QPointer<ProviderRegistry> guard(this);
    saved.then(QtFuture::Launch::Sync,
        [this, guard, credentials, before = m_savedList, list, named, secrets, removal, signIn, signedIn = m_signedIn](
            QFuture<bool> result) {
            const bool committed = result.result();
            if (committed)
                *before = list;
            if (committed)
                QMetaObject::invokeMethod(
                    this,
                    [this, named, signedIn, removal] {
                        m_signedIn.subtract(signedIn);
                        if (removal)
                            return;
                        savedAccounts(*named);
                        m_accountListSaved = true;
                        m_invalidAccountList = false;
                    },
                    Qt::QueuedConnection);
            if (!credentials)
                return;
            // The transaction also found earlier sign-ins in damaged copies.
            const QStringList removing = committed && removal ? removal->ids : QStringList {};
            if (secrets.isEmpty() && removing.isEmpty())
                return;
            // One thread, so saves land in the order they were made.
            Async::background(
                [this, guard, saving = secrets, removing, signedIn, signIn, known = m_storedSecrets]() mutable {
                    // A sign-in or an explicit folder selection replaces the
                    // whole record, even when it takes more than one try.
                    known->removeIf([&](const auto& entry) { return signedIn.contains(entry.key()); });
                    saving.removeIf([&](QHash<QString, QString>::iterator entry) {
                        return known->value(entry.key()) == entry.value();
                    });
                    m_secretsUnsaved = !saving.isEmpty();
                    if (saving.isEmpty() && removing.isEmpty())
                        return;
                    QStringList succeeded;
                    QStringList failed;
                    const bool reached = withCredentials([&](const auto& listed) {
                        for (auto it = saving.cbegin(); it != saving.cend(); ++it) {
                            if (!listed.contains(it.key()))
                                continue;
                            const auto secret = known->contains(it.key())
                                ? changedSecret(CredentialStore::load(it.key()), known->value(it.key()), it.value())
                                : it.value();
                            if (!secret.isEmpty() && CredentialStore::save(it.key(), secret, it.key() == signIn)) {
                                known->insert(it.key(), it.value());
                                succeeded.append(it.key());
                            } else {
                                failed.append(it.key());
                            }
                        }
                        for (const QString& id : removing) {
                            known->remove(id);
                            if (!listed.contains(id))
                                CredentialStore::remove(id);
                        }
                    });
                    if (!reached)
                        failed = saving.keys();
                    m_secretsUnsaved = !failed.isEmpty();
                    if (succeeded.isEmpty() && failed.isEmpty())
                        return;
                    QMetaObject::invokeMethod(
                        this,
                        [guard, succeeded = std::move(succeeded), failed = std::move(failed)] {
                            if (guard)
                                guard->handleCredentialSaveResults(succeeded, failed);
                        },
                        Qt::QueuedConnection);
                },
                &m_credentialPool);
        });
    return saved;
}

void ProviderRegistry::handleCredentialSaveResults(const QStringList& succeeded, const QStringList& failed)
{
    if (failed.isEmpty() && m_secretsLeft.isEmpty())
        m_credentialRetry.stop();
    else
        m_credentialRetry.start();
    bool changed = false;
    for (const QString& id : succeeded) {
        const auto *entry = account(id);
        if (entry && m_accountErrors.value(id) == credentialSaveError(module(entry->module))) {
            m_accountErrors.remove(id);
            changed = true;
        }
    }
    for (const QString& id : failed) {
        const ProviderAccount *entry = account(id);
        if (!entry)
            continue;
        qWarning("providers: failed to save %s account configuration", qPrintable(entry->module));
        const auto error = credentialSaveError(module(entry->module));
        if (m_accountErrors.value(id) != error) {
            m_accountErrors.insert(id, error);
            changed = true;
        }
    }
    if (changed)
        emit accountsChanged();
}

QVariantMap ProviderRegistry::playbackNetworkProfile(const QString& accountId, const QUrl& origin) const
{
    const QString key = origin.isEmpty() ? m_networkEndpoints.value(accountId).toString() : endpointKey(origin);
    const QVariantMap saved = m_networkProfiles.value(key).toMap();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const NetworkPoints points = networkPoints(saved, now);
    const QVariant selected = saved.value(QStringLiteral("last-selected-requests"));
    const bool recent
        = !points.isEmpty() && freshNetworkSample(saved.value(QStringLiteral("updated-at-ms")).toLongLong(), now);
    return { { QStringLiteral("format"), 3 },
        { QStringLiteral("last-selected-requests"), recent && networkInteger(selected, 1, 32) ? selected.toInt() : 1 },
        { QStringLiteral("transport-samples"), networkSamples(points) } };
}

int ProviderRegistry::networkKind()
{
    const auto *network = QNetworkInformation::instance();
    return network ? int(network->transportMedium()) : 0;
}

LinkEstimate ProviderRegistry::linkEstimate(const QString& accountId, const QUrl& origin) const
{
    const QString key = origin.isEmpty() ? m_networkEndpoints.value(accountId).toString() : endpointKey(origin);
    const QVariantMap saved = m_networkProfiles.value(key).toMap();
    // Another network is another line.
    if (!networkInteger(saved.value(QStringLiteral("format")), kNetworkProfileFormat, kNetworkProfileFormat)
        || saved.value(QStringLiteral("medium")).toInt() != networkMedium())
        return {};
    return LinkEstimate::restored(saved.value(QStringLiteral("link")).toMap(), QDateTime::currentMSecsSinceEpoch());
}

bool ProviderRegistry::updateLinkEstimate(
    const QString& accountId, const QUrl& origin, const std::function<bool(LinkEstimate&, qint64)>& change)
{
    const QUrl where = origin.isEmpty() ? lastPlaybackOrigin(accountId) : origin;
    const QString key = endpointKey(where);
    if (key.isEmpty() || !sourceRunning(accountId) || !accountOriginAllowed(accountId, where))
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    LinkEstimate link = linkEstimate(accountId, where);
    if (!change(link, now))
        return false;
    QVariantMap saved = m_networkProfiles.value(key).toMap();
    saved = { { QStringLiteral("format"), kNetworkProfileFormat },
        { QStringLiteral("last-selected-requests"), saved.value(QStringLiteral("last-selected-requests"), 1) },
        { QStringLiteral("updated-at-ms"), now },
        { QStringLiteral("transport-samples"), networkSamples(networkPoints(saved, now)) },
        { QStringLiteral("link"), link.saved() } };
    storeNetworkProfile(key, saved);
    if (!m_networkEndpoints.contains(accountId))
        rememberPlaybackOrigin(accountId, where);
    if (!m_networkSaveTimer.isActive())
        m_networkSaveTimer.start();
    return true;
}

qint64 ProviderRegistry::serverClockOffset(const QString& accountId) const
{
    const auto state = m_running.value(accountId);
    const ScriptRuntime *runtime = m_modules.value(state.module).runtime;
    return runtime ? runtime->serverClockOffset(state.runtimeId) : 0;
}

bool ProviderRegistry::needsPolling(const QString& accountId) const
{
    const auto state = m_running.value(accountId);
    const ScriptRuntime *runtime = m_modules.value(state.module).runtime;
    return runtime && !runtime->listening(state.runtimeId);
}

void ProviderRegistry::rememberPlaybackOrigin(const QString& accountId, const QUrl& origin)
{
    const QString key = endpointKey(origin);
    if (key.isEmpty() || !sourceRunning(accountId) || !accountOriginAllowed(accountId, origin))
        return;
    if (m_networkEndpoints.value(accountId).toString() != key) {
        m_networkEndpoints.insert(accountId, key);
        persist(false);
    }
}

// Only a digest of the origin is kept, so it is found again among the origins
// the account may reach: a play could only have come from one of those. A host
// covered only by a domain grant stays unnamed until this session plays.
QUrl ProviderRegistry::lastPlaybackOrigin(const QString& accountId) const
{
    const QString key = m_networkEndpoints.value(accountId).toString();
    const auto running = m_running.constFind(accountId);
    if (key.isEmpty() || !sourceRunning(accountId) || running->draft)
        return {};
    for (const QUrl& approved : running->origins) {
        if (endpointKey(approved) == key)
            return originOf(approved);
    }
    return {};
}

void ProviderRegistry::storeNetworkProfile(const QString& key, QVariantMap profile)
{
    profile.insert(QStringLiteral("medium"), networkMedium());
    m_networkProfiles.insert(key, std::move(profile));
    while (m_networkProfiles.size() > 64) {
        auto oldest = m_networkProfiles.begin();
        if (oldest.key() == key)
            ++oldest;
        for (auto it = m_networkProfiles.begin(); it != m_networkProfiles.end(); ++it)
            if (it.key() != key
                && it.value().toMap().value(QStringLiteral("updated-at-ms")).toLongLong()
                    < oldest.value().toMap().value(QStringLiteral("updated-at-ms")).toLongLong())
                oldest = it;
        m_networkFeedback.remove(oldest.key());
        m_networkPointSamples.remove(oldest.key());
        m_networkProfiles.erase(oldest);
    }
}

bool ProviderRegistry::updatePlaybackNetworkProfile(
    const QString& accountId, const QUrl& origin, const QVariantMap& metrics)
{
    const QString key = endpointKey(origin);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 observed = metrics.value(QStringLiteral("observed-at-ms")).toLongLong();
    const quint64 stream = metrics.value(QStringLiteral("stream-id")).toULongLong();
    const quint64 count = metrics.value(QStringLiteral("capacity-samples")).toULongLong();
    const int requests = metrics.value(QStringLiteral("selected-requests")).toInt();
    const auto previous = m_networkFeedback.value(key);
    if (key.isEmpty() || !sourceRunning(accountId) || !accountOriginAllowed(accountId, origin)
        || metrics.value(QStringLiteral("primary-origin-match")).metaType().id() != QMetaType::Bool
        || !metrics.value(QStringLiteral("primary-origin-match")).toBool()
        || !networkInteger(metrics.value(QStringLiteral("observed-at-ms")), now - 5 * 60 * 1000, now + 5000))
        return false;
    // The film is a measurement of the line too: what arrived, and what
    // arrived while it waited for data.
    updateLinkEstimate(accountId, origin, [&](LinkEstimate& link, qint64) {
        const auto rate = [&](const char *name) {
            const QVariant value = metrics.value(QLatin1String(name));
            return networkInteger(value, 1, 100'000'000'000) ? value.toLongLong() : 0;
        };
        if (const qint64 starved = rate("starved-bits-per-second"))
            return link.limited(starved, now);
        return link.delivered(rate("delivered-bits-per-second"), now);
    });
    if (!networkInteger(metrics.value(QStringLiteral("stream-id")), 1, std::numeric_limits<qint64>::max())
        || !networkInteger(metrics.value(QStringLiteral("capacity-samples")), 1, std::numeric_limits<qint64>::max())
        || stream < previous.first || (stream == previous.first && count <= previous.second)
        || !networkInteger(metrics.value(QStringLiteral("selected-requests")), 1, 32))
        return false;
    // Only what the transport saw at the primary origin enters here. What the
    // line carries is kept apart, in LinkEstimate.
    const QVariant input = metrics.value(QStringLiteral("transport-samples"));
    const QVariantList incoming = input.toList();
    if (input.metaType().id() != QMetaType::QVariantList || incoming.isEmpty() || incoming.size() > 64)
        return false;
    QVariantMap saved = m_networkProfiles.value(key).toMap();
    NetworkPoints points = networkPoints(saved, now);
    auto seen = stream == previous.first ? m_networkPointSamples.value(key) : QHash<QString, quint64>();
    QSet<QString> incomingKeys;
    bool changed = false;
    for (const QVariant& value : incoming) {
        QVariantMap point = networkSample(value, now);
        if (point.isEmpty() || point.value(QStringLiteral("updated-at-ms")).toLongLong() > observed + 5000)
            return false;
        const QString identity = networkProfileKey(point);
        if (incomingKeys.contains(identity))
            return false;
        incomingKeys.insert(identity);
        const quint64 samples = point.value(QStringLiteral("samples")).toULongLong();
        if (samples <= seen.value(identity))
            continue;
        // mpv has already combined the observations. Replace the old vote so
        // that a superseded winner cannot reappear when a new one is dropped.
        if (point.value(QStringLiteral("winner")).toInt()) {
            for (auto& old : points) {
                if (old.value(QStringLiteral("winner")).toInt() && demandBand(old) == demandBand(point)
                    && old.value(QStringLiteral("http-version")) == point.value(QStringLiteral("http-version")))
                    old.insert(QStringLiteral("winner"), 0);
            }
        }
        points.insert(identity, point);
        seen.insert(identity, samples);
        changed = true;
    }
    if (!changed)
        return false;
    boundNetworkPoints(points);
    for (auto it = seen.begin(); it != seen.end();) {
        if (!points.contains(it.key()))
            it = seen.erase(it);
        else
            ++it;
    }
    saved
        = { { QStringLiteral("format"), kNetworkProfileFormat }, { QStringLiteral("last-selected-requests"), requests },
              { QStringLiteral("updated-at-ms"), now }, { QStringLiteral("transport-samples"), networkSamples(points) },
              { QStringLiteral("link"), linkEstimate(accountId, origin).saved() } };
    storeNetworkProfile(key, saved);
    m_networkFeedback.insert(key, { stream, count });
    m_networkPointSamples.insert(key, seen);
    if (!m_networkSaveTimer.isActive())
        m_networkSaveTimer.start();
    return true;
}

bool ProviderRegistry::recordSpeedTest(const QString& accountId, const QVariantMap& result)
{
    const QVariant about = result.value(QStringLiteral("about-bitrate"));
    const QVariant atLeast = result.value(QStringLiteral("at-least-bitrate"));
    if (!networkInteger(about, 0, 100'000'000'000) || !networkInteger(atLeast, 1, 100'000'000'000)
        || about.toLongLong() > atLeast.toLongLong())
        return false;
    const QUrl origin(result.value(QStringLiteral("origin")).toString());
    if (!updateLinkEstimate(accountId, origin, [&](LinkEstimate& link, qint64 now) {
            link.tested(about.toLongLong(), atLeast.toLongLong(), now);
            return true;
        }))
        return false;
    // The address that was measured is the account's from now on, also when
    // its last film came from another: what is read for the account is then
    // what was measured, and says that it was.
    rememberPlaybackOrigin(accountId, origin);
    return true;
}

QCoro::Task<void> ProviderRegistry::install(ProviderPackageContents package, std::function<bool()> admission,
    std::function<void(qint64, qint64)> progress, quint64 expectedRevision, ProviderApproval approval)
{
    const QString root = m_installDirectory;
    if (root.isEmpty())
        throw std::runtime_error("installs_disabled");
    const QString id = package.manifest.id;
    if (expectedRevision && updateRevision(id) != expectedRevision)
        throw std::runtime_error("install_cancelled");
    // Admission spans the request: a newer install or removal supersedes this
    // one before its bytes can commit, while the turn below keeps commits and
    // directory removal in request order.
    const quint64 revision = ++m_installRevisions[id];
    QPromise<void> turn;
    turn.start();
    const QFuture<void> previous = std::exchange(m_installTails[id], turn.future());
    const auto releaseTurn = qScopeGuard([&turn] { turn.finish(); });
    const QPointer<ProviderRegistry> guard(this);
    if (previous.isValid())
        co_await qCoro(previous).result();
    if (!guard || (admission && !admission()))
        throw std::runtime_error("install_cancelled");
    if (const auto *existing = module(id); existing
        && (existing->native
            || ProviderPackage::compareVersions(package.manifest.version, existing->manifest.version) <= 0))
        throw std::runtime_error("install_version_not_newer");
    // Only inert files are written in the worker. Admission and activation
    // share the registry thread, so a concurrent replacement cannot slip
    // between the final revision check and publishing candidate code.
    auto staging = Async::background([package, root, progress = std::move(progress)] {
        QString error;
        auto staged = ProviderPackage::stage(package, root, &error, progress);
        if (!staged)
            throw std::runtime_error(error.toStdString());
        return staged;
    });
    auto staged = co_await Async::deferred(std::move(staging));
    if (!guard)
        throw std::runtime_error("install_cancelled");
    // Read before the source is there, so nobody can sign in to a second copy
    // of a kept account in between.
    const auto isKept = [&id](const QJsonObject& row) { return row.value(QStringLiteral("module")).toString() == id; };
    std::vector<ProviderAccount> returning;
    for (const QJsonObject& row : m_unloadedAccounts) {
        if (isKept(row))
            returning.push_back(fromJson(row));
    }
    if (!returning.empty())
        returning = co_await withConfigurations(std::move(returning));
    if (!guard)
        throw std::runtime_error("install_cancelled");
    // Windows may yield between rename attempts. Recheck before each retry.
    bool cancelled = false;
    const auto admitted = [&] {
        cancelled = !guard || m_installRevisions.value(id) != revision || m_installDirectory != root
            || (admission && !admission());
        return !cancelled;
    };
    if (!admitted())
        throw std::runtime_error("install_cancelled");
    QString error;
    const auto directory = co_await ProviderPackage::activate(*staged, &error, admitted);
    if (cancelled)
        throw std::runtime_error("install_cancelled");
    if (!directory)
        throw std::runtime_error(error.toStdString());
    const ScriptRuntime *before = m_modules.contains(id) ? m_modules[id].runtime : nullptr;
    // A capability the replaced release already had, required or approved,
    // needs no second approval when this one names it as optional.
    const QStringList held = grantedCapabilities(id);
    const QStringList declined = m_approvals.value(id).declined;
    Approval agreed { approval == ProviderApproval::Official, QStringList {}, {} };
    for (const QString& name : package.manifest.knownOptionalCapabilities()) {
        if (approval != ProviderApproval::None || held.contains(name))
            agreed.approved->append(name);
        else if (declined.contains(name))
            agreed.declined.append(name);
    }
    m_approvals.insert(id, agreed);
    saveApprovals();
    registerPackage(package.manifest, QUrl::fromLocalFile(*directory + QLatin1Char('/')), false);
    // Reading the credentials yielded to the viewer, who may have removed
    // one of the waiting accounts in the meantime.
    const auto kept = keptAccountIds();
    std::erase_if(returning, [&](const auto& entry) { return !kept.contains(entry.id); });
    std::erase_if(m_unloadedAccounts, isKept);
    // They come back as at a start, with the same answer to who is watching.
    const bool back = !returning.empty();
    std::ranges::move(returning, std::back_inserter(m_accounts));
    if (back)
        applyStartupChoices(id);
    if (before || m_modules[id].runtime || back)
        restartModule(id);
    emit modulesChanged();
    emit accountsChanged();
}

QCoro::Task<bool> ProviderRegistry::uninstall(QString moduleId)
{
    // A removal request retires older pending installs immediately, while the
    // turn keeps its directory removal behind any earlier commit and ahead of
    // any newer install's activation.
    ++m_installRevisions[moduleId];
    QPromise<void> turn;
    turn.start();
    const QFuture<void> previous = std::exchange(m_installTails[moduleId], turn.future());
    const auto releaseTurn = qScopeGuard([&turn] { turn.finish(); });
    const QPointer<ProviderRegistry> guard(this);
    if (previous.isValid())
        co_await qCoro(previous).result();
    if (guard && !m_transitions.isEmpty())
        co_await Async::deferred(QtFuture::makeReadyVoidFuture());
    if (!guard)
        co_return false;
    const ProviderModule *existing = module(moduleId);
    if (existing && ((existing->bundled && !existing->overridesBundled) || existing->native))
        co_return false;
    const bool hadBundled = existing && existing->overridesBundled;
    // Removing an update to a bundled source only changes its code.
    // An actual uninstall also signs out disabled and still waiting accounts.
    if (!hadBundled) {
        QStringList ids;
        for (const auto& entry : m_accounts) {
            if (entry.module == moduleId)
                ids.append(entry.id);
        }
        for (const auto& row : m_unloadedAccounts) {
            if (row.value(QStringLiteral("module")).toString() == moduleId)
                ids.append(row.value(QStringLiteral("id")).toString());
        }
        if (!ids.isEmpty() && !(co_await removeAccounts(ids, false)))
            co_return false;
        if (!guard)
            co_return false;
        existing = module(moduleId);
    }
    if (!existing)
        co_return false;
    clearGrants(moduleId);
    for (const QString& id : m_running.keys()) {
        if (m_running.value(id).module == moduleId)
            stopForReplacement(id);
    }
    delete std::exchange(m_modules[moduleId].runtime, nullptr);
    m_modules.remove(moduleId);
    m_approvals.remove(moduleId);
    saveApprovals();
    const QString directory = QDir(m_installDirectory).filePath(moduleId);
    co_await Async::deferred(Async::background([directory] { return QDir(directory).removeRecursively(); }));
    if (!guard)
        co_return false;
    if (hadBundled) {
        loadModules();
        restartModule(moduleId);
    }
    emit modulesChanged();
    emit accountsChanged();
    co_return true;
}

template <typename T, typename Call>
QCoro::Task<T> ProviderRegistry::guarded(QString sourceId, Call call, QString capability, QString scope, CallKind kind)
{
    const auto running = m_running.constFind(sourceId);
    ScriptRuntime *runtime = running == m_running.cend() ? nullptr : m_modules.value(running->module).runtime;
    if (!runtime)
        throw std::runtime_error("source_unavailable");
    if (!running->draft && !running->provider)
        throw std::runtime_error("source_unavailable");
    if (!capability.isEmpty() && !sourceHasCapability(sourceId, capability))
        throw std::runtime_error("unsupported_capability");
    const quint64 generation = running->generation;
    const QString runtimeId = running->runtimeId;
    QPointer<ProviderRegistry> guard(this);
    const quint64 revision = running->capabilityRevisions.value(capability);
    const quint64 callId = capability.isEmpty() ? 0 : ++m_nextCapabilityCall;
    if (callId)
        m_running[sourceId].capabilityCalls.insert(callId, { capability, scope });
    const auto cleanup = qScopeGuard([guard, sourceId, generation, callId] {
        if (guard) {
            auto current = guard->m_running.find(sourceId);
            if (current != guard->m_running.end() && current->generation == generation)
                current->capabilityCalls.remove(callId);
        }
    });
    std::optional<T> result;
    try {
        result = co_await call(runtime, runtimeId);
    } catch (const std::exception& error) {
        // A live runtime is not proof that its server is reachable or still
        // accepts these credentials. Surface each failure until recovery.
        Diagnostics::userError(QString::fromUtf8(error.what()));
        if (guard)
            Diagnostics::Report::recordProviderError(m_running.value(sourceId).module, QString::fromUtf8(error.what()));
        if (guard && m_running.value(sourceId).generation == generation) {
            if (requiresSignIn(error) && !m_expired.contains(sourceId)) {
                m_expired.insert(sourceId);
                m_accountErrors.insert(sourceId, activationError(error));
                if (const ProviderAccount *entry = account(sourceId))
                    reportProblem(tr("Sign in to %1 again").arg(entry->label), true, sourceId);
                emit accountsChanged();
                transition(sourceId);
            } else if (connectionFailure(error) && !m_failedAccounts.contains(sourceId)) {
                // A single endpoint can be broken. Only a read confirms that
                // the server still refuses requests, even after a failed save.
                if (std::string_view(error.what()).starts_with("http_5")) {
                    if (kind == CallKind::Local)
                        throw;
                    const bool repeated = std::exchange(m_running[sourceId].serverRefused, true);
                    if (!repeated || kind == CallKind::Write)
                        throw;
                }
                m_failedAccounts.insert(sourceId);
                const QString message = activationError(error);
                m_accountErrors.insert(sourceId, message);
                if (account(sourceId))
                    reportProblem(message, true, sourceId);
                emit accountsChanged();
                transition(sourceId);
            }
        }
        throw;
    }
    if (guard && scope == PlaybackPlaceScope && m_running.value(sourceId).generation != generation)
        co_return std::move(*result);
    if (!guard || m_running.value(sourceId).generation != generation)
        throw std::runtime_error("source_changed");
    if (!capability.isEmpty()
        && (m_running.value(sourceId).capabilityRevisions.value(capability) != revision
            || !sourceHasCapability(sourceId, capability)))
        throw std::runtime_error("unsupported_capability");
    if (kind != CallKind::Local)
        m_running[sourceId].serverRefused = false;
    if (kind != CallKind::Local && !m_expired.contains(sourceId) && m_failedAccounts.remove(sourceId)) {
        m_accountErrors.remove(sourceId);
        emit accountsChanged();
        transition(sourceId);
    }
    co_return std::move(*result);
}

std::function<QCoro::Task<void>(qint64, bool)> ProviderRegistry::reserveStop(const QString& sourceId, QVariantMap args)
{
    const auto state = m_running.value(sourceId);
    QPointer<ScriptRuntime> runtime = m_modules.value(state.module).runtime;
    if (!runtime || !state.provider || !hasCapability(sourceId, QStringLiteral("reporting")))
        return {};
    runtime->reserveStop(state.runtimeId);
    return [runtime, id = state.runtimeId, args = std::move(args)](
               qint64 ticks, bool failed) mutable -> QCoro::Task<void> {
        if (!runtime)
            throw std::runtime_error("source_changed");
        args.insert(QStringLiteral("positionTicks"), QString::number(ticks));
        args.insert(QStringLiteral("failed"), failed);
        if (failed)
            args.remove(QStringLiteral("transition"));
        co_await runtime->call(id, QStringLiteral("report"), std::move(args), LastStopScope);
    };
}

QCoro::Task<QVariantMap> ProviderRegistry::callSource(
    QString sourceId, QString operation, QVariantMap arguments, QString scope)
{
    if (operation == QStringLiteral("activate"))
        throw std::runtime_error("action_unavailable");
    const QString capability = ProviderCapabilityContract::operationCapability(operation);
    if (!capability.isEmpty() && !sourceHasCapability(sourceId, capability))
        throw std::runtime_error("unsupported_capability");
    if (!capability.isEmpty() && scope.isEmpty())
        scope = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const bool preferences = capability == QStringLiteral("playbackPreferences");
    const bool storage = capability == QStringLiteral("settingsStorage");
    bool cancelled = false;
    const auto cancellation = preferences || storage
        ? connect(this, &ProviderRegistry::sourceScopeCancelled, this,
              [&cancelled, sourceId, scope](const QString& id, const QString& ended) {
                  if (id == sourceId && (ended.isEmpty() || ended == scope))
                      cancelled = true;
              })
        : QMetaObject::Connection {};
    const auto disconnectCancellation = qScopeGuard([cancellation] { QObject::disconnect(cancellation); });
    const QPointer<ProviderRegistry> owner(this);
    const quint64 generation = m_running.value(sourceId).generation;
    const quint64 revision = m_running.value(sourceId).capabilityRevisions.value(capability);
    const auto requireCurrent = [owner, sourceId, capability, generation, revision, &cancelled] {
        if (cancelled)
            throw std::runtime_error("action_cancelled");
        if (!owner || owner->m_running.value(sourceId).generation != generation)
            throw std::runtime_error("source_changed");
        if (!capability.isEmpty()
            && (!owner->sourceHasCapability(sourceId, capability)
                || owner->m_running.value(sourceId).capabilityRevisions.value(capability) != revision))
            throw std::runtime_error("unsupported_capability");
    };
    ProviderExtensionData::StorageInfo info;
    if (preferences) {
        arguments = ProviderExtensionData::preferenceArguments(operation, arguments);
        if (operation == QStringLiteral("preferencesWrite")) {
            const auto current = co_await callSource(sourceId, QStringLiteral("preferencesRead"), {}, scope);
            requireCurrent();
            ProviderExtensionData::requireWritable(arguments.value(QStringLiteral("values")).toMap(), current);
        }
    } else if (storage) {
        // Validate locally before even discovering the backend limits.
        ProviderExtensionData::storageArguments(operation, arguments);
        if (operation != QStringLiteral("dataInfo")) {
            if (!m_running.value(sourceId).storageInfo) {
                co_await callSource(sourceId, QStringLiteral("dataInfo"), {}, scope);
                requireCurrent();
            }
            info = *m_running.value(sourceId).storageInfo;
            ProviderExtensionData::storageArguments(operation, arguments, &info);
        } else if (m_running.value(sourceId).storageInfo) {
            info = *m_running.value(sourceId).storageInfo;
            co_return QVariantMap { { QStringLiteral("maxBytes"), info.maxBytes },
                { QStringLiteral("maxDocuments"), info.maxDocuments },
                { QStringLiteral("conditionalWrites"), info.conditionalWrites } };
        }
    }
    // Local provider commands and storage limits say nothing about the server.
    // A server can refuse a save while still answering every read.
    CallKind kind = CallKind::Local;
    if (capability == QLatin1String("userState") || capability == QLatin1String("reporting")
        || operation == QLatin1String("preferencesWrite") || operation == QLatin1String("dataWrite")
        || operation == QLatin1String("dataDelete"))
        kind = CallKind::Write;
    else if ((!capability.isEmpty() && operation != QLatin1String("dataInfo"))
        || operation == QLatin1String("libraries") || operation == QLatin1String("resolve")
        || operation == QLatin1String("browseIndex") || operation == QLatin1String("filterOptions"))
        kind = CallKind::Read;
    QVariantMap result;
    try {
        result = co_await guarded<QVariantMap>(
            sourceId,
            [=](ScriptRuntime *runtime, const QString& runtimeId) {
                return runtime->call(runtimeId, operation, arguments, scope);
            },
            capability, scope, kind);
    } catch (const std::exception& error) {
        if (owner)
            recordOperation(sourceId, generation, operation, arguments, &error);
        throw;
    }
    requireCurrent();
    recordOperation(sourceId, generation, operation, arguments, nullptr);
    if (preferences)
        result = ProviderExtensionData::preferenceResult(operation, result);
    else if (storage) {
        result = ProviderExtensionData::storageResult(operation, result, info);
        if (operation == QStringLiteral("dataInfo"))
            m_running[sourceId].storageInfo = ProviderExtensionData::storageInfo(result);
    }
    co_return result;
}

QCoro::Task<ProviderMediaPage> ProviderRegistry::callSourceMediaPage(
    QString sourceId, QString operation, QVariantMap arguments, int maximumItems, QString scope)
{
    if (operation == QStringLiteral("activate"))
        throw std::runtime_error("action_unavailable");
    const QString capability = ProviderCapabilityContract::operationCapability(operation);
    // Preference and storage data must pass their bounded object validators.
    if (capability == QStringLiteral("playbackPreferences") || capability == QStringLiteral("settingsStorage"))
        throw std::runtime_error("unsupported_capability");
    if (!capability.isEmpty() && scope.isEmpty())
        scope = QUuid::createUuid().toString(QUuid::WithoutBraces);
    const QPointer<ProviderRegistry> owner(this);
    const quint64 generation = m_running.value(sourceId).generation;
    std::optional<ProviderMediaPage> page;
    try {
        page = co_await guarded<ProviderMediaPage>(
            sourceId,
            [=](ScriptRuntime *runtime, const QString& runtimeId) {
                return runtime->callMediaPage(runtimeId, operation, arguments, scope, maximumItems);
            },
            capability, scope);
    } catch (const std::exception& error) {
        if (owner)
            recordOperation(sourceId, generation, operation, arguments, &error);
        throw;
    }
    recordOperation(sourceId, generation, operation, arguments, nullptr);
    co_return std::move(*page);
}

QCoro::Task<MovieItem> ProviderRegistry::callSourceItem(
    QString sourceId, QString operation, QVariantMap arguments, QString scope)
{
    if (operation == QStringLiteral("activate"))
        throw std::runtime_error("action_unavailable");
    const QString capability = ProviderCapabilityContract::operationCapability(operation);
    if (capability == QStringLiteral("playbackPreferences") || capability == QStringLiteral("settingsStorage"))
        throw std::runtime_error("unsupported_capability");
    if (!capability.isEmpty() && scope.isEmpty())
        scope = QUuid::createUuid().toString(QUuid::WithoutBraces);
    co_return co_await guarded<MovieItem>(
        sourceId,
        [=](ScriptRuntime *runtime, const QString& runtimeId) {
            return runtime->callItem(runtimeId, operation, arguments, scope);
        },
        capability, scope);
}

QCoro::Task<std::vector<LiveProgramme>> ProviderRegistry::callSourceGuide(
    QString sourceId, QVariantMap arguments, QString scope)
{
    if (scope.isEmpty())
        scope = QUuid::createUuid().toString(QUuid::WithoutBraces);
    co_return co_await guarded<std::vector<LiveProgramme>>(
        sourceId,
        [=](ScriptRuntime *runtime, const QString& runtimeId) {
            return runtime->callGuide(runtimeId, QStringLiteral("guide"), arguments, scope);
        },
        QStringLiteral("liveTv"), scope);
}

bool ProviderRegistry::hasCapability(const QString& accountId, const QString& capability) const
{
    const auto running = m_running.constFind(accountId);
    return running != m_running.cend() && running->provider && !running->draft
        && running->capabilities.value(capability).toBool();
}

bool ProviderRegistry::sourceHasCapability(const QString& sourceId, const QString& capability) const
{
    const auto running = m_running.constFind(sourceId);
    if (running == m_running.cend())
        return false;
    // Login discovery uses declarations. Only the HTTP LAN probe continuation
    // requires its existing separate consent; UDP discovery keeps its policy.
    return running->draft ? (capability == QStringLiteral("discovery") || capability == QStringLiteral("lanProbe"))
            && running->declaredCapabilities.value(capability).toBool()
                          : hasCapability(sourceId, capability);
}

QVariantMap ProviderRegistry::capabilities(const QString& sourceId) const
{
    const auto running = m_running.constFind(sourceId);
    if (running == m_running.cend())
        return {};
    return running->draft                                                        ? running->declaredCapabilities
        : running->provider || m_preparing.value(running->accountId) == sourceId ? running->capabilities
                                                                                 : QVariantMap {};
}

void ProviderRegistry::updateCapabilities(const QString& sourceId, QVariantMap offers)
{
    auto running = m_running.find(sourceId);
    if (running == m_running.end() || running->draft)
        return;
    const QVariantMap effective = ProviderCapabilityContract::intersect(running->declaredCapabilities, offers);
    if (effective == running->capabilities)
        return;
    QStringList lost;
    for (auto it = running->capabilities.cbegin(); it != running->capabilities.cend(); ++it) {
        if (!effective.value(it.key()).toBool()) {
            lost.append(it.key());
            ++running->capabilityRevisions[it.key()];
        }
    }
    running->capabilities = effective;
    if (lost.contains(QStringLiteral("settingsStorage")))
        running->storageInfo.reset();
    QSet<QString> scopes;
    for (const CapabilityCall& call : running->capabilityCalls) {
        if (lost.contains(call.capability))
            scopes.insert(call.scope);
    }
    const QPointer<PortableProvider> provider = qobject_cast<PortableProvider *>(running->provider.data());
    const auto flags = capabilitiesOf(effective, running->pastPlays);
    const QPointer<ScriptRuntime> runtime = m_modules.value(running->module).runtime;
    const QString runtimeId = running->runtimeId;
    if (lost.contains(QStringLiteral("originGrants")))
        cancelNetworkConsent(sourceId);
    if (runtime) {
        for (const QString& scope : scopes)
            runtime->cancelScope(runtimeId, scope);
    }
    if (provider)
        provider->setCapabilities(flags);
    for (const QString& scope : scopes)
        emit sourceScopeCancelled(sourceId, scope);
    emit capabilitiesChanged(sourceId);
    emit accountsChanged();
}

void ProviderRegistry::cancelSourceScope(const QString& sourceId, const QString& scope)
{
    emit sourceScopeCancelled(sourceId, scope);
    cancelNetworkConsent(sourceId, scope);
    auto state = m_running.find(sourceId);
    if (state != m_running.end())
        ++state->networkRevision;
    cancelRuntimeScope(sourceId, scope);
}

void ProviderRegistry::cancelSourceReadScope(const QString& sourceId, const QString& scope)
{
    // Catalog reads cannot request origin consent. Cancelling them must not
    // invalidate an approval in progress for an unrelated operation.
    if (scope.isEmpty())
        return;
    emit sourceScopeCancelled(sourceId, scope);
    cancelRuntimeScope(sourceId, scope);
}

void ProviderRegistry::cancelRuntimeScope(const QString& sourceId, const QString& scope)
{
    const auto running = m_running.constFind(sourceId);
    if (running != m_running.cend()) {
        if (ScriptRuntime *runtime = m_modules.value(running->module).runtime)
            runtime->cancelScope(running->runtimeId, scope);
    }
}

bool ProviderRegistry::sourceRunning(const QString& sourceId) const
{
    const auto running = m_running.constFind(sourceId);
    return !removingAccount(sourceId) && running != m_running.cend() && (running->draft || running->provider);
}

int ProviderRegistry::inFlightOperations() const
{
    int total = 0;
    for (const auto& module : m_modules) {
        if (module.runtime)
            total += module.runtime->inFlightOperations();
    }
    return total;
}

bool ProviderRegistry::accountOriginAllowed(const QString& accountId, const QUrl& url) const
{
    const auto running = m_running.constFind(accountId);
    if (running == m_running.cend() || running->draft || !running->provider)
        return false;
    const auto candidate = checkedOrigin(url);
    if (candidate.isEmpty())
        return false;
    for (const QUrl& approved : running->origins) {
        if (approved.toString() == QStringLiteral("*"))
            continue;
        if (const QString domain = grantedDomain(approved); !domain.isEmpty()) {
            if (domainCovers(domain, candidate))
                return true;
            continue;
        }
        if (candidate == checkedOrigin(approved))
            return true;
    }
    return false;
}

void ProviderRegistry::handleEvent(const QString& runtimeId, const QString& type, const QVariantMap& payload)
{
    const QString sourceId = m_runtimeSources.value(runtimeId);
    auto state = m_running.find(sourceId);
    if (state == m_running.end())
        return;
    if (type == QStringLiteral("capabilitiesChanged")) {
        try {
            updateCapabilities(
                sourceId, ProviderCapabilityContract::decodeOffers(payload.value(QStringLiteral("capabilities"))));
        } catch (const std::exception&) {
            updateCapabilities(sourceId, {});
        }
        return;
    }
    // Health is kept even while the account is still starting.
    if (type == QStringLiteral("status")) {
        handleStatus(*state, payload);
        return;
    }
    if (!state->provider && !state->draft) {
        if (type == QStringLiteral("configuration")) {
            state->pendingConfiguration.insert(payload);
        } else if (type == QStringLiteral("activationConfiguration")) {
            try {
                state->pendingOptions.insert(activationOptions(payload.value(QStringLiteral("configuration"))));
            } catch (const std::exception&) {
            }
        } else if (state->pendingEvents.size() < 64) {
            state->pendingEvents.append({ type, payload });
        }
        return;
    }
    if (type == QStringLiteral("configuration")) {
        if (state->draft)
            state->pendingConfiguration.insert(payload);
        else
            updateConfiguration(sourceId, payload);
        return;
    }
    if (type == QStringLiteral("activationConfiguration")) {
        const auto *entry = account(sourceId);
        if (!entry || entry->activationFamily.isEmpty() || !hasCapability(sourceId, activationCapability))
            return;
        QVariantMap options;
        try {
            options = activationOptions(payload.value(QStringLiteral("configuration")));
        } catch (const std::exception&) {
            return;
        }
        const QString key = familyKey(*entry);
        auto combined = m_activationOptions.value(key).toMap();
        combined.insert(options);
        m_activationOptions.insert(key, combined);
        // Boolean-only, device-local provider options. Never grants or credentials.
        QStringList changedAccounts;
        for (auto& other : m_accounts) {
            if (familyKey(other) == key) {
                other.configuration.insert(options);
                changedAccounts.append(other.id);
            }
        }
        persist(true);
        for (const QString& id : std::as_const(changedAccounts))
            emit activationConfigurationChanged(id);
        return;
    }
    const QPointer<Provider> provider = state->provider;
    if (!provider)
        return;
    if (type == QStringLiteral("changed")) {
        const QString itemId = payload.value(QStringLiteral("itemId")).toString();
        const auto userState = decodeUserState(payload.value(QStringLiteral("userState")));
        if (userState && !itemId.isEmpty())
            emit provider->userStateChanged(itemId, *userState);
        else
            emit provider->contentChanged(itemId);
    } else
        emit provider->sourceEvent(type, payload);
}

void ProviderRegistry::handleInterrupted(const QString& moduleId)
{
    ProviderModule& module = m_modules[moduleId];
    module.failed = true;
    for (const QString& id : m_running.keys()) {
        if (m_running.value(id).module == moduleId) {
            const auto state = m_running.value(id);
            if (!state.accountId.isEmpty())
                m_failedAccounts.insert(state.accountId);
            stopForReplacement(id);
        }
    }
    transitionAll();
    reportProblem(tr("%1 stopped responding and was turned off.").arg(module.manifest.name), true);
    emit modulesChanged();
    emit accountsChanged();
}

QVariantList ProviderRegistry::modules() const
{
    QVariantList list;
    for (const ProviderModule& module : m_modules) {
        const auto count = std::count_if(m_accounts.begin(), m_accounts.end(),
            [&](const auto& account) { return account.module == module.manifest.id; });
        list.append(QVariantMap { { QStringLiteral("id"), module.manifest.id },
            { QStringLiteral("name"), module.manifest.name }, { QStringLiteral("summary"), module.manifest.summary },
            { QStringLiteral("version"), module.manifest.version },
            { QStringLiteral("publisher"), module.manifest.publisher },
            { QStringLiteral("homepage"), module.manifest.homepage },
            { QStringLiteral("iconUrl"), module.file(module.manifest.icon) },
            { QStringLiteral("bundled"), module.bundled && !module.overridesBundled },
            { QStringLiteral("removable"), !module.native && (!module.bundled || module.overridesBundled) },
            { QStringLiteral("needsAccount"), module.manifest.needsAccount() },
            { QStringLiteral("accountCount"), int(count) }, { QStringLiteral("failed"), module.failed },
            { QStringLiteral("awaitingCapabilities"), capabilitiesAwaitingApproval(module.manifest.id) },
            { QStringLiteral("unknownCapabilities"), module.manifest.unknownOptionalCapabilities() } });
    }
    std::sort(list.begin(), list.end(), [](const QVariant& a, const QVariant& b) {
        return a.toMap()
                   .value(QStringLiteral("name"))
                   .toString()
                   .localeAwareCompare(b.toMap().value(QStringLiteral("name")).toString())
            < 0;
    });
    return list;
}

QVariantList ProviderRegistry::accounts() const
{
    QVariantList list;
    for (const ProviderAccount& account : m_accounts) {
        const ProviderModule *owner = module(account.module);
        // Where the account's server is, for telling servers apart: what the
        // provider calls it, else the host and port of its configured address,
        // never the rest of the URL.
        const QUrl server(account.configuration.value(QStringLiteral("server")).toString(), QUrl::StrictMode);
        const QString named = account.configuration.value(QStringLiteral("serverAddress")).toString().left(128);
        const QString address = !named.isEmpty() ? named
            : server.isValid()
                && (server.scheme() == QLatin1String("http") || server.scheme() == QLatin1String("https"))
            ? server.host() + (server.port() > 0 ? QLatin1Char(':') + QString::number(server.port()) : QString())
            : QString();
        const QString set = profileSet(account);
        const auto startup = m_startupChoices.value(set).toMap();
        list.append(QVariantMap { { QStringLiteral("id"), account.id }, { QStringLiteral("moduleId"), account.module },
            { QStringLiteral("canChangeAddress"),
                !address.isEmpty() && account.activationFamily.isEmpty() && !account.group.isEmpty()
                    && account.configuration.value(QStringLiteral("serverId")).toString() == account.group },
            { QStringLiteral("address"), address }, { QStringLiteral("profileSet"), set },
            // One tile per person: an activation identity spans its servers.
            { QStringLiteral("profile"),
                std::find_if(m_accounts.cbegin(), m_accounts.cend(),
                    [&](const ProviderAccount& entry) { return sameProfile(entry, account); })
                    ->id },
            { QStringLiteral("profiles"), owner && owner->manifest.needsAccount() },
            { QStringLiteral("startupMode"), startup.value(QStringLiteral("mode")).toString() },
            { QStringLiteral("startupDefault"), startupDefault(account) },
            { QStringLiteral("onboarding"), m_onboarding.contains(account.id) },
            // The phase names only the first state that applies, and these overlap:
            // a retry is pending while its old sign-in still counts as refused,
            // and an account being removed keeps its connection state.
            { QStringLiteral("pending"), m_preparing.contains(account.id) },
            { QStringLiteral("removing"), m_removingAccounts.contains(account.id) },
            // Waiting for its PIN or other activation, not merely set aside.
            { QStringLiteral("locked"), m_lockedAccounts.contains(account.id) },
            { QStringLiteral("providerName"), owner ? owner->manifest.name : account.module },
            { QStringLiteral("iconUrl"), owner ? owner->file(owner->manifest.icon) : QUrl() },
            { QStringLiteral("label"), account.label }, { QStringLiteral("detail"), account.detail },
            { QStringLiteral("group"), account.group },
            { QStringLiteral("enabled"), account.enabled && !removingAccount(account.id) },
            { QStringLiteral("running"), bool(m_running.value(account.id).provider) },
            { QStringLiteral("pendingEnabled"),
                m_preparing.contains(account.id) && m_running.value(m_preparing.value(account.id)).enableOnCommit },
            { QStringLiteral("connectionState"),
                offline() && sourcePhase(account) == AccountPhase::Starting && !m_preparing.contains(account.id)
                    ? QStringLiteral("offline")
                    : connectionStateName(sourcePhase(account)) },
            { QStringLiteral("capabilities"), capabilities(account.id) },
            { QStringLiteral("needsSignIn"),
                m_expired.contains(account.id)
                    || (owner && owner->native && m_unavailableConfigurations.contains(account.id)) },
            { QStringLiteral("errorText"), m_accountErrors.value(account.id) },
            { QStringLiteral("hasSettings"), owner && owner->manifest.ui.contains(QStringLiteral("settings")) },
            { QStringLiteral("kind"), address.isEmpty() ? QStringLiteral("account") : QStringLiteral("server") },
            { QStringLiteral("issues"), accountIssues(account) } });
    }
    return list;
}

QString ProviderRegistry::accountScope(const QString& accountId)
{
    return QString(accountId).remove(QLatin1Char('-')).left(8);
}

QString ProviderRegistry::newAccountId(const std::function<QUuid()>& draw) const
{
    const QSet<QString> kept = keptAccountIds();
    for (;;) {
        const QString id = draw().toString(QUuid::WithoutBraces);
        // Waiting and still-removing accounts keep their IDs too.
        if (std::ranges::none_of(kept, [&](const QString& other) { return accountScope(other) == accountScope(id); }))
            return id;
    }
}

QVariantList ProviderRegistry::accountIssues(const ProviderAccount& account) const
{
    QVariantList issues;
    const ProviderModule *owner = module(account.module);
    if (m_expired.contains(account.id) || m_unavailableConfigurations.contains(account.id)) {
        if (owner && owner->native)
            issues.append(ProviderIssue::make(QStringLiteral("folders_unavailable"), QStringLiteral("error"),
                folderReadError(), {}, QStringLiteral("settings")));
        else if (m_unavailableConfigurations.contains(account.id))
            issues.append(ProviderIssue::make(QStringLiteral("credentials_unavailable"), QStringLiteral("error"),
                tr("Spool couldn’t read your sign-in. Unlock your credential store and try again or restart Spool."),
                {}, QStringLiteral("retry")));
        else
            issues.append(ProviderIssue::make(QStringLiteral("sign_in_required"), QStringLiteral("error"),
                tr("Sign in again to keep watching."), {}, QStringLiteral("signIn")));
    } else if (owner && owner->native && m_accountErrors.value(account.id) == credentialSaveError(owner)) {
        issues.append(ProviderIssue::make(QStringLiteral("folders_not_saved"), QStringLiteral("error"),
            credentialSaveError(owner), {}, QStringLiteral("settings")));
    } else if (owner && owner->failed) {
        issues.append(ProviderIssue::make(QStringLiteral("provider_stopped"), QStringLiteral("error"),
            tr("%1 stopped responding and was turned off.").arg(owner->manifest.name), {}, QStringLiteral("retry")));
    } else if (m_failedAccounts.contains(account.id)) {
        const QString reason = m_accountErrors.value(account.id);
        issues.append(ProviderIssue::make(QStringLiteral("connection_failed"), QStringLiteral("error"),
            reason.isEmpty() ? tr("Spool could not reach the server.") : reason, {}, QStringLiteral("retry")));
    }
    if (const QStringList details = failingOperations(account.id); !details.isEmpty())
        issues.append(ProviderIssue::make(QStringLiteral("libraries_failing"), QStringLiteral("warning"),
            tr("Some of this library isn’t loading."), details, QStringLiteral("retry")));
    for (const QVariant& reported : m_reportedIssues.value(account.id).issues) {
        const QString code = reported.toMap().value(QStringLiteral("code")).toString();
        if (std::none_of(issues.cbegin(), issues.cend(),
                [&](const QVariant& issue) { return issue.toMap().value(QStringLiteral("code")) == code; }))
            issues.append(reported);
    }
    return issues;
}

void ProviderRegistry::handleStatus(const Running& state, const QVariantMap& payload)
{
    if (state.draft || state.accountId.isEmpty() || !account(state.accountId))
        return;
    const auto issues = ProviderIssue::decodeIssues(payload.value(QStringLiteral("issues")));
    if (!issues)
        return;
    auto reported = m_reportedIssues.find(state.accountId);
    if (issues->isEmpty()) {
        if (reported == m_reportedIssues.end())
            return;
        const bool changed = !reported->issues.isEmpty();
        m_reportedIssues.erase(reported);
        if (changed)
            emit accountsChanged();
        return;
    }
    if (reported != m_reportedIssues.end() && reported->issues == *issues) {
        reported->generation = state.generation;
        return;
    }
    m_reportedIssues.insert(state.accountId, { state.generation, *issues });
    emit accountsChanged();
}

// One detail line per failing catalogue operation, named in plain words by
// its most recent failure.
QStringList ProviderRegistry::failingOperations(const QString& accountId) const
{
    const QList<OperationFailure> failures = m_operationFailures.value(accountId);
    QStringList details;
    for (const QString& operation : { QStringLiteral("libraries"), QStringLiteral("latest"), QStringLiteral("resume"),
             QStringLiteral("nextUp"), QStringLiteral("browse") }) {
        const auto latest = std::find_if(failures.crbegin(), failures.crend(),
            [&](const OperationFailure& failure) { return failure.operation == operation; });
        if (latest != failures.crend())
            details.append(catalogueOperationName(operation) + QStringLiteral(": ") + failureWords(latest->code));
    }
    return details;
}

// Failures are remembered per operation and library (latest and browse run
// once per library), so one library's success never hides another's failure.
void ProviderRegistry::recordOperation(const QString& sourceId, quint64 generation, const QString& operation,
    const QVariantMap& arguments, const std::exception *error)
{
    if (catalogueOperationName(operation).isEmpty())
        return;
    const auto running = m_running.constFind(sourceId);
    if (running == m_running.cend() || !running->provider || running->generation != generation)
        return;
    if (!error)
        emit catalogueRead(sourceId);
    // Sign-in and connection failures have issues of their own.
    if (error
        && (requiresSignIn(*error) || connectionFailure(*error) || healthNeutral(std::string_view(error->what()))))
        return;
    const QString parentId = arguments.value(QStringLiteral("parentId")).toString();
    if (!error && !m_operationFailures.contains(sourceId))
        return;
    QList<OperationFailure>& failures = m_operationFailures[sourceId];
    const QStringList before = failingOperations(sourceId);
    const auto same = std::find_if(failures.begin(), failures.end(), [&](const OperationFailure& failure) {
        return failure.operation == operation && failure.parentId == parentId;
    });
    if (same != failures.end())
        failures.erase(same);
    if (error) {
        failures.append({ operation, parentId, QString::fromUtf8(error->what()).left(64) });
        while (failures.size() > kMaxOperationFailures)
            failures.removeFirst();
    }
    if (failures.isEmpty())
        m_operationFailures.remove(sourceId);
    if (failingOperations(sourceId) != before)
        emit accountsChanged();
}

void ProviderRegistry::retryAccount(const QString& accountId)
{
    if (postponed([this, accountId] { retryAccount(accountId); }))
        return;
    const ProviderAccount *entry = account(accountId);
    if (!entry)
        return;
    if (m_operationFailures.remove(accountId))
        emit accountsChanged();
    const ProviderModule *owner = module(entry->module);
    if (owner && !owner->native && m_unavailableConfigurations.contains(accountId)) {
        Async::runScoped(
            this, withConfigurations({ *entry }),
            [this, accountId](std::vector<ProviderAccount> loaded) {
                auto *current = account(accountId);
                if (!current || loaded.empty() || removingAccount(accountId)
                    || m_unavailableConfigurations.contains(accountId))
                    return;
                current->configuration = std::move(loaded.front().configuration);
                retryAccount(accountId);
            },
            [](const std::exception_ptr&) {}, "retry saved sign-in");
        return;
    }
    if (owner && owner->failed) {
        restartModule(entry->module, true);
        return;
    }
    if (!entry->enabled) {
        useAccount(accountId);
        return;
    }
    restartAccount(accountId);
}

QUrl ProviderRegistry::componentUrl(const QString& moduleId, const QString& role) const
{
    const ProviderModule *owner = module(moduleId);
    return owner ? owner->file(owner->manifest.ui.value(role)) : QUrl();
}

ProviderUiContext *ProviderRegistry::createContext(
    const QString& sourceId, const QString& role, const QString& moduleId)
{
    const QUrl component = componentUrl(moduleId, role);
    if (component.isEmpty())
        return nullptr;
    auto *context = new ProviderUiContext(this, sourceId, moduleId, role, component);
    connect(this, &ProviderRegistry::contextSourceStopped, context, [context](const QString& id) {
        if (id == context->sourceId())
            context->close();
    });
    return context;
}

QObject *ProviderRegistry::beginSetup(const QString& moduleId, const QString& accountId, const QString& purpose)
{
    ProviderModule *owner = m_modules.contains(moduleId) ? &m_modules[moduleId] : nullptr;
    if (!owner)
        return nullptr;
    const ProviderAccount *existingAccount = accountId.isEmpty() ? nullptr : account(accountId);
    if (!accountId.isEmpty() && (!existingAccount || existingAccount->module != moduleId))
        return nullptr;
    QVariantMap setupContext;
    QVariantMap setupConfiguration;
    if (existingAccount) {
        // A granted domain names a set of hosts, never the account's server.
        const QList<QUrl>& origins = existingAccount->origins;
        const auto server = std::find_if(
            origins.cbegin(), origins.cend(), [](const QUrl& origin) { return grantedDomain(origin).isEmpty(); });
        setupContext = { { QStringLiteral("accountId"), accountId }, { QStringLiteral("purpose"), purpose },
            { QStringLiteral("serverId"), existingAccount->group },
            { QStringLiteral("changeAddress"), sourcePhase(*existingAccount) == AccountPhase::Failed },
            { QStringLiteral("serverName"), existingAccount->detail },
            { QStringLiteral("serverOrigin"), server == origins.cend() ? QString() : server->toString() } };
        setupConfiguration = { { QStringLiteral("setupContext"), setupContext },
            { QStringLiteral("setupAccount"), existingAccount->configuration } };
    }
    // What is already added from this provider, so its sign-in can say so
    // (a server already in Spool) instead of adding it twice. Identities
    // only; never another account's configuration.
    QVariantList existing;
    for (const ProviderAccount& added : m_accounts) {
        if (added.module == moduleId)
            existing.push_back(
                QVariantMap { { QStringLiteral("account"), added.key }, { QStringLiteral("group"), added.group },
                    { QStringLiteral("label"), added.label }, { QStringLiteral("detail"), added.detail } });
    }
    setupContext.insert(QStringLiteral("existing"), existing);
    setupConfiguration.insert(QStringLiteral("setupContext"), setupContext);
    if (!owner->manifest.needsAccount()) {
        const auto existing = std::find_if(
            m_accounts.begin(), m_accounts.end(), [&](const auto& account) { return account.module == moduleId; });
        const bool alreadyAdded = existing != m_accounts.end();
        const QString id = alreadyAdded
            ? existing->id
            : finishSetup({},
                  { { QStringLiteral("module"), moduleId }, { QStringLiteral("account"), QStringLiteral("default") },
                      { QStringLiteral("label"), owner->manifest.name } });
        if (alreadyAdded)
            useAccount(id);
        return nullptr;
    }
    const QString draftId = QStringLiteral("setup-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QList<QUrl> origins;
    // A login draft needs fresh approval for plain HTTP, even when the
    // installed package or a saved account already has that permission.
    for (const QString& origin : owner->manifest.origins) {
        const QUrl url(origin);
        if (url.scheme() != QStringLiteral("http"))
            origins.append(url);
    }
    if (existingAccount) {
        for (const QUrl& origin : existingAccount->origins) {
            if (origin.scheme() != QStringLiteral("http") && !origins.contains(origin))
                origins.append(origin);
        }
    }
    Running draft;
    draft.module = moduleId;
    draft.runtimeId = draftId;
    draft.generation = ++m_nextGeneration;
    draft.origins = origins;
    draft.draft = true;
    draft.setupConfiguration = setupConfiguration;
    m_running.insert(draftId, draft);
    shareApprovedServers();
    m_runtimeSources.insert(draftId, draftId);
    m_running[draftId].declaredCapabilities = ProviderCapabilityContract::declarations(grantedCapabilities(moduleId));
    if (!owner->native) {
        Async::runScoped(
            this,
            runtimeFor(*owner)->addSource(
                draftId, setupConfiguration, origins, m_running[draftId].declaredCapabilities, true),
            [](QVariantMap) {},
            [this, draftId](const std::exception_ptr&) {
                stop(draftId);
                reportProblem(tr("This provider could not start"));
            },
            "provider setup");
    }
    auto *context = createContext(draftId, QStringLiteral("login"), moduleId);
    if (context && !accountId.isEmpty()) {
        // This draft has its own source, but holds the saved viewer's sign-in.
        connect(
            this, &ProviderRegistry::accountChanged, context, [context, accountId](const AccountTransition& change) {
                if (change.accountId == accountId && change.data == AccountData::Forget)
                    context->close();
            });
    }
    if (context)
        context->setArguments({ { QStringLiteral("setupContext"), setupContext } });
    return context;
}

QCoro::Task<void> ProviderRegistry::allowSetupOrigin(QString draftId, QUrl url)
{
    const auto running = m_running.find(draftId);
    if (running == m_running.end() || !running->draft)
        throw std::runtime_error("origin_denied");
    const QUrl origin = grantOrigin(url);
    if (running->origins.contains(origin))
        co_return;
    cancelNetworkConsent(draftId);
    const quint64 generation = running->generation;
    const quint64 revision = running->networkRevision;
    QPointer<ProviderRegistry> guard(this);
    const auto current = [&] {
        return guard && m_running.value(draftId).generation == generation
            && m_running.value(draftId).networkRevision == revision;
    };
    bool asked = false;
    if (origin.scheme() == QStringLiteral("http")) {
        auto location = HomeNetwork::locate(origin, HomeNetwork::Purpose::SignIn);
        const auto place = co_await qCoro(location).result();
        if (!current())
            throw std::runtime_error("source_changed");
        asked = place != HomeNetwork::Place::Home;
        if (asked && !co_await requestNetworkConsent(draftId, {}, QStringLiteral("signIn"), origin))
            throw std::runtime_error("origin_denied");
        if (!current())
            throw std::runtime_error("source_changed");
    }
    ScriptRuntime *runtime = m_modules.value(m_running.value(draftId).module).runtime;
    if (!runtime)
        throw std::runtime_error("source_unavailable");
    // Keep provider-private link/member/session state in the same draft closure.
    // The grant remains unusable until this context survives the worker round trip.
    auto approval = std::make_shared<std::atomic_bool>(false);
    co_await runtime->grantOrigins(draftId, { origin }, approval);
    if (!current())
        throw std::runtime_error("source_changed");
    approval->store(true);
    if (!m_running[draftId].origins.contains(origin))
        m_running[draftId].origins.append(origin);
    if (asked)
        m_running[draftId].askedOrigins.append(origin);
    shareApprovedServers();
}

// Pictures are fetched by an address that no longer names its account.
void ProviderRegistry::shareApprovedServers()
{
    QList<QUrl> servers;
    QList<std::pair<QString, QList<QUrl>>> domains;
    const auto add = [&servers, &domains](const QList<QUrl>& origins) {
        std::ranges::copy_if(origins, std::back_inserter(servers), [](const QUrl& origin) {
            return origin.toString() != QStringLiteral("*") && grantedDomain(origin).isEmpty();
        });
        // An approved domain may belong to anyone. Only an account's own
        // server in it can tell whether its other hosts stand at home.
        for (const QUrl& origin : origins) {
            const QString domain = grantedDomain(origin);
            if (domain.isEmpty())
                continue;
            QList<QUrl> own;
            std::ranges::copy_if(origins, std::back_inserter(own), [&domain](QUrl server) {
                if (!grantedDomain(server).isEmpty())
                    return false;
                server.setScheme(QStringLiteral("https"));
                return registrableDomain(server) == domain;
            });
            if (!own.isEmpty() && !domains.contains(std::pair(domain, own)))
                domains.append({ domain, own });
        }
    };
    for (const ProviderAccount& account : m_accounts)
        add(account.origins);
    for (const Running& running : std::as_const(m_running))
        add(running.origins);
    HomeNetwork::setApprovedServers(servers, [domains](const QUrl& url) {
        QList<QUrl> own;
        for (const auto& [domain, siblings] : domains) {
            if (domainCovers(domain, url))
                own.append(siblings);
        }
        return own;
    });
}

QCoro::Task<bool> ProviderRegistry::requestNetworkConsent(
    QString sourceId, QString scope, QString kind, QUrl origin, bool leadsHome)
{
    // One host prompt at a time. A competing request never replaces what the
    // viewer is considering, and absence of a shell cannot imply approval.
    if (m_consentPromise)
        co_return false;
    const auto running = m_running.constFind(sourceId);
    if (running == m_running.cend())
        co_return false;
    const ProviderModule *owner = module(running->module);
    const ProviderAccount *entry = account(sourceId);
    auto promise = std::make_shared<QPromise<bool>>();
    promise->start();
    auto future = promise->future();
    m_consentPromise = promise;
    m_consentSource = sourceId;
    m_consentScope = scope;
    m_networkConsent = { { QStringLiteral("id"), QUuid::createUuid().toString(QUuid::WithoutBraces) },
        { QStringLiteral("kind"), kind },
        { QStringLiteral("provider"), owner ? owner->manifest.name : running->module },
        { QStringLiteral("account"), entry ? plainLine(entry->label) : QString() },
        { QStringLiteral("origin"), origin.toString(QUrl::FullyEncoded) },
        { QStringLiteral("domain"), grantedDomain(origin) },
        { QStringLiteral("unencrypted"), origin.scheme() == QStringLiteral("http") },
        { QStringLiteral("leadsHome"), leadsHome } };
    emit networkConsentChanged();
    co_return co_await qCoro(future).result();
}

void ProviderRegistry::resolveNetworkConsent(const QString& requestId, bool approved)
{
    if (!m_consentPromise || m_networkConsent.value(QStringLiteral("id")).toString() != requestId)
        return;
    const auto promise = std::exchange(m_consentPromise, {});
    m_networkConsent.clear();
    m_consentSource.clear();
    m_consentScope.clear();
    emit networkConsentChanged();
    promise->addResult(approved);
    promise->finish();
}

void ProviderRegistry::cancelNetworkConsent(const QString& sourceId, const QString& scope)
{
    if (m_consentPromise && m_consentSource == sourceId && (scope.isEmpty() || m_consentScope == scope))
        resolveNetworkConsent(m_networkConsent.value(QStringLiteral("id")).toString(), false);
}

QCoro::Task<void> ProviderRegistry::requestMediaOrigin(QString accountId, QUrl url)
{
    const QUrl origin = grantOrigin(url);
    const auto running = m_running.constFind(accountId);
    if (running == m_running.cend() || running->draft || !running->provider)
        throw std::runtime_error("source_unavailable");
    // A provider allowed any origin at install (`*`) plays from public HTTPS
    // hosts. Never asked: a local-network host for an account whose own server
    // is not on one, plain HTTP for an account that only speaks HTTPS, or any
    // origin for a provider that cannot be granted one.
    bool any = false;
    bool lan = false;
    bool plain = false;
    for (const QUrl& approved : running->origins) {
        any = any || approved.toString() == QStringLiteral("*");
        lan = lan || HomeNetwork::localHost(approved);
        plain = plain || approved.scheme() == QStringLiteral("http");
    }
    if (any && origin.scheme() == QStringLiteral("https") && !HomeNetwork::localHost(origin))
        co_return;
    if ((HomeNetwork::localHost(origin) && !lan) || (origin.scheme() == QStringLiteral("http") && !plain)
        || !hasCapability(accountId, QStringLiteral("originGrants")))
        throw std::runtime_error("origin_denied");
    // A name can lead to the local network too. The same rule holds for it,
    // but an own server may be known by a name as well. Over HTTPS the name
    // must be proven: a router cannot answer for it.
    if (origin.scheme() == QStringLiteral("http") && !HomeNetwork::localHost(origin) && !m_ownPlayerConfiguration) {
        const quint64 generation = running->generation;
        const quint64 revision = running->networkRevision;
        const QPointer<ProviderRegistry> guard(this);
        auto film = HomeNetwork::locate(url, HomeNetwork::Purpose::Playback);
        QList<QFuture<HomeNetwork::Place>> servers;
        if (!lan) {
            for (const QUrl& approved : running->origins) {
                if (approved.toString() != QStringLiteral("*") && grantedDomain(approved).isEmpty())
                    servers.append(HomeNetwork::locate(approved, HomeNetwork::Purpose::Playback));
            }
        }
        const HomeNetwork::Place place = co_await qCoro(film).result();
        for (auto& server : servers) {
            if (lan || place != HomeNetwork::Place::Home)
                break;
            lan = co_await qCoro(server).result() == HomeNetwork::Place::Home;
        }
        if (!guard || m_running.value(accountId).generation != generation
            || m_running.value(accountId).networkRevision != revision)
            throw std::runtime_error("source_changed");
        if (place == HomeNetwork::Place::Home && !lan)
            throw std::runtime_error("origin_denied");
    }
    co_await requestAccountOrigin(std::move(accountId), url, {}, true);
}

QCoro::Task<QUrl> ProviderRegistry::requestAccountOrigin(QString accountId, QUrl url, QString scope, bool domain)
{
    QUrl origin = grantOrigin(url);
    const auto running = m_running.constFind(accountId);
    if (running == m_running.cend() || running->draft || !running->provider
        || !hasCapability(accountId, QStringLiteral("originGrants")))
        throw std::runtime_error("unsupported_capability");
    // A registrable domain and its servers where one exists: never a bare
    // public suffix, an address, plain HTTP or a local-network name.
    if (const QString registrable = domain && !HomeNetwork::localHost(origin) ? registrableDomain(origin) : QString();
        !registrable.isEmpty())
        origin = domainGrant(registrable);
    // A domain request is settled only by the domain's own entry: an exact
    // grant for this host must not pass for the domain.
    if (running->origins.contains(origin) || (grantedDomain(origin).isEmpty() && accountOriginAllowed(accountId, url)))
        co_return origin;
    const quint64 generation = running->generation;
    const quint64 revision = running->networkRevision;
    const quint64 capabilityRevision = running->capabilityRevisions.value(QStringLiteral("originGrants"));
    QPointer<ProviderRegistry> guard(this);
    const QString kind = grantedDomain(origin).isEmpty() ? QStringLiteral("origin") : QStringLiteral("domain");
    bool leadsHome = false;
    if (origin.scheme() == QStringLiteral("http") && !HomeNetwork::localHost(origin) && !m_ownPlayerConfiguration) {
        auto host = HomeNetwork::locate(origin, HomeNetwork::Purpose::Playback);
        leadsHome = co_await qCoro(host).result() == HomeNetwork::Place::Home;
        if (!guard || m_running.value(accountId).generation != generation
            || m_running.value(accountId).networkRevision != revision)
            throw std::runtime_error("source_changed");
    }
    if (!co_await requestNetworkConsent(accountId, scope, kind, origin, leadsHome))
        throw std::runtime_error("origin_denied");
    if (!guard || m_running.value(accountId).generation != generation
        || m_running.value(accountId).networkRevision != revision)
        throw std::runtime_error("source_changed");
    if (!hasCapability(accountId, QStringLiteral("originGrants"))
        || m_running.value(accountId).capabilityRevisions.value(QStringLiteral("originGrants")) != capabilityRevision)
        throw std::runtime_error("unsupported_capability");
    ScriptRuntime *runtime = m_modules.value(m_running.value(accountId).module).runtime;
    // Worker installation is provisional: neither source nor operation hosts
    // can use these origins until the owning context and offer survive the
    // return trip. Approval and persistence then commit without a suspension.
    auto approval = std::make_shared<std::atomic_bool>(false);
    co_await runtime->grantOrigins(runtimeSourceId(accountId), { origin }, approval);
    if (!guard || m_running.value(accountId).generation != generation
        || m_running.value(accountId).networkRevision != revision)
        throw std::runtime_error("source_changed");
    if (!hasCapability(accountId, QStringLiteral("originGrants"))
        || m_running.value(accountId).capabilityRevisions.value(QStringLiteral("originGrants")) != capabilityRevision)
        throw std::runtime_error("unsupported_capability");
    ProviderAccount *entry = account(accountId);
    if (!entry)
        throw std::runtime_error("source_changed");
    approval->store(true);
    if (!entry->origins.contains(origin))
        entry->origins.append(origin);
    if (!m_running[accountId].origins.contains(origin))
        m_running[accountId].origins.append(origin);
    shareApprovedServers();
    persist();
    co_return origin;
}

QCoro::Task<void> ProviderRegistry::allowLanDiscovery(QString draftId, QString scope)
{
    const auto running = m_running.constFind(draftId);
    if (running == m_running.cend() || !running->draft
        || !running->declaredCapabilities.value(QStringLiteral("lanProbe")).toBool())
        throw std::runtime_error("unsupported_capability");
    if (running->lanConsent)
        co_return;
    const quint64 generation = running->generation;
    const quint64 revision = running->networkRevision;
    QPointer<ProviderRegistry> guard(this);
    const QString moduleId = running->module;
    if (!m_lanApprovedModules.contains(moduleId)) {
        if (!co_await requestNetworkConsent(draftId, scope, QStringLiteral("lan")))
            throw std::runtime_error("discovery_denied");
        if (!guard)
            co_return;
        m_lanApprovedModules.append(moduleId);
        persist();
    }
    if (!guard || m_running.value(draftId).generation != generation
        || m_running.value(draftId).networkRevision != revision)
        throw std::runtime_error("source_changed");
    ScriptRuntime *runtime = m_modules.value(m_running.value(draftId).module).runtime;
    co_await runtime->allowLanDiscovery(draftId);
    if (!guard || m_running.value(draftId).generation != generation
        || m_running.value(draftId).networkRevision != revision)
        throw std::runtime_error("source_changed");
    m_running[draftId].lanConsent = true;
}

void ProviderRegistry::cancelLanDiscovery(const QString& draftId, const QString& scope)
{
    auto running = m_running.find(draftId);
    if (running == m_running.end() || !running->draft)
        return;
    running->lanConsent = false;
    cancelSourceScope(draftId, scope);
    if (ScriptRuntime *runtime = m_modules.value(running->module).runtime)
        runtime->cancelLanDiscovery(draftId);
}

QString ProviderRegistry::finishSetup(const QString& draftId, const QVariantMap& result)
{
    const Running draft = m_running.value(draftId);
    return draft.draft || draftId.isEmpty() ? admit(draft, result, newAccountId()) : QString {};
}

QString ProviderRegistry::admit(const Running& draft, const QVariantMap& result, const QString& newId)
{
    const QString moduleId = draft.draft ? draft.module : result.value(QStringLiteral("module")).toString();
    const QString key = result.value(QStringLiteral("account")).toString().left(256);
    if (!m_modules.contains(moduleId) || key.isEmpty())
        return {};
    const QVariantMap context = draft.setupConfiguration.value(QStringLiteral("setupContext")).toMap();
    if (context.value(QStringLiteral("purpose")).toString() == QStringLiteral("reconnect")) {
        const ProviderAccount *target = account(context.value(QStringLiteral("accountId")).toString());
        if (!target || target->module != moduleId || target->key != key
            || target->group != result.value(QStringLiteral("group")).toString()) {
            reportProblem(tr("Sign in as the saved profile on its original server."));
            return {};
        }
    }
    const auto existing = std::find_if(m_accounts.begin(), m_accounts.end(),
        [&](const auto& account) { return account.module == moduleId && account.key == key; });
    // Signing in again keeps working: the account and its credential stay in step.
    if (const QString unsaved = m_database->unsavedReason(); existing == m_accounts.end() && !unsaved.isEmpty()) {
        reportProblem(tr("Account not added. %1").arg(unsaved));
        return {};
    }
    ProviderAccount candidate = existing == m_accounts.end() ? ProviderAccount {} : *existing;
    if (candidate.id.isEmpty())
        candidate.id = newId;
    candidate.module = moduleId;
    candidate.key = key;
    candidate.group = result.value(QStringLiteral("group")).toString().left(256);
    candidate.label = plainLine(result.value(QStringLiteral("label")).toString(), 128);
    candidate.detail = plainLine(result.value(QStringLiteral("detail")).toString(), 256);
    candidate.configuration = result.value(QStringLiteral("configuration")).toMap();
    candidate.configuration.insert(draft.pendingConfiguration);
    candidate.origins = draft.origins;
    auto selected = serverOrigins(candidate.configuration);
    // What was tried for another server goes, and what else this one needs stays.
    if (!selected.isEmpty() && candidate.origins.contains(selected.first())) {
        QList<QUrl> others = draft.askedOrigins;
        addNamedOrigins(candidate.configuration, others);
        for (const auto& origin : std::as_const(others)) {
            if (!selected.contains(origin))
                selected.append(origin);
        }
        selected.removeIf([&](const QUrl& origin) { return !candidate.origins.contains(origin); });
        if (context.value(QStringLiteral("purpose")).toString() == QStringLiteral("reconnect")) {
            auto previous = serverOrigins(existing->configuration);
            if (previous.isEmpty())
                previous.append(context.value(QStringLiteral("serverOrigin")).toUrl());
            for (const auto& origin : existing->origins) {
                if (!previous.contains(origin) && !selected.contains(origin))
                    selected.append(origin);
            }
        }
        candidate.origins = std::move(selected);
    }
    for (const QString& origin : m_modules[moduleId].manifest.origins)
        candidate.origins.removeAll(QUrl(origin));
    const QString id = candidate.id;
    if (removingAccount(id))
        return {};
    // Checked again in its own turn, when the login screen and what it was
    // allowed are gone and the account may be too.
    if (postponed([this, draft, result, newId] { admit(draft, result, newId); }))
        return id;
    if (existing == m_accounts.end()) {
        m_onboarding.insert(id);
        ProviderAccount pending = candidate;
        pending.configuration.clear();
        pending.enabled = false;
        m_accounts.push_back(std::move(pending));
    }
    emit accountSetupStarted(id);
    transition(id);
    Async::runScoped(
        this, start(id, draft.draft ? QStringLiteral("linked") : QStringLiteral("switch"), true, candidate), [] { },
        [](const std::exception_ptr&) { }, "provider link");
    return id;
}

void ProviderRegistry::updateConfiguration(const QString& accountId, const QVariantMap& changes)
{
    ProviderAccount *entry = account(accountId);
    if (!entry || !m_running.value(accountId).provider)
        return;
    const auto before = entry->configuration;
    entry->configuration.insert(changes);
    followServer(*entry, before);
    persist(true);
}

// A server has several addresses, and a relay carries far less than the direct
// one. When the provider changes the address, the next film goes by what is
// known of the new one. Media on a host of its own stays where it was.
void ProviderRegistry::followServer(const ProviderAccount& entry, const QVariantMap& before)
{
    const QUrl was = serverOrigins(before).value(0), now = serverOrigins(entry.configuration).value(0);
    const QString key = m_networkEndpoints.value(entry.id).toString();
    if (now.isEmpty() || was == now || key.isEmpty() || key != endpointKey(was))
        return;
    m_networkEndpoints.insert(entry.id, endpointKey(now));
    emit lineChanged(entry.id);
}

void ProviderRegistry::restartAccount(const QString& accountId, const QVariantMap& changes)
{
    if (postponed([this, accountId, changes] { restartAccount(accountId, changes); }))
        return;
    ProviderAccount *entry = account(accountId);
    if (!entry)
        return;
    const ProviderModule *owner = module(entry->module);
    // Only a folder selection replaces the whole record. An ordinary
    // settings patch must preserve a sign-in renewed in another window.
    const bool folders = owner && owner->native && !changes.value(QStringLiteral("folders")).toStringList().isEmpty();
    ProviderAccount candidate = *entry;
    if (folders)
        candidate.configuration = changes;
    else
        candidate.configuration.insert(changes);
    if (!entry->enabled) {
        if (!owner || !owner->native)
            return;
        entry->configuration = candidate.configuration;
        if (folders) {
            m_unavailableConfigurations.remove(accountId);
            m_failedAccounts.remove(accountId);
            m_signedIn.insert(accountId);
        }
        persist(true);
        transition(accountId);
        emit accountsChanged();
        return;
    }
    clearGrants(entry->module, entry->activationFamily);
    Async::runScoped(
        this, start(accountId, folders ? QStringLiteral("settings") : QStringLiteral("restart"), false, candidate),
        [] { }, [](const std::exception_ptr&) { }, "provider restart");
}

void ProviderRegistry::endContext(const QString& sourceId)
{
    const auto running = m_running.constFind(sourceId);
    if (running == m_running.cend() || !running->draft)
        return;
    stop(sourceId);
}

QObject *ProviderRegistry::openSettings(const QString& accountId)
{
    const ProviderAccount *entry = account(accountId);
    const ProviderModule *owner = entry ? module(entry->module) : nullptr;
    if (!entry || (!m_running.value(accountId).provider && !(owner && owner->native)))
        return nullptr;
    auto *context = createContext(accountId, QStringLiteral("settings"), entry->module);
    if (context && owner && owner->native)
        context->setArguments({ { QStringLiteral("configuration"), entry->configuration },
            { QStringLiteral("nativeProvider"), QVariant::fromValue(m_running.value(accountId).provider.data()) } });
    return context;
}

QObject *ProviderRegistry::openPicker(const QString& accountId, const QVariantMap& arguments)
{
    const ProviderAccount *entry = account(accountId);
    ProviderUiContext *context = entry && m_running.value(accountId).provider
        ? createContext(accountId, QStringLiteral("picker"), entry->module)
        : nullptr;
    if (context)
        context->setArguments(arguments);
    return context;
}

QCoro::Task<ProviderRegistry::PickerResult> ProviderRegistry::pickResult(
    QString sourceId, QVariantMap arguments, bool activation, QString scope)
{
    ProviderUiContext *context = nullptr;
    if (activation) {
        const auto state = m_running.constFind(sourceId);
        if (state != m_running.cend() && !state->draft && !state->provider
            && m_preparing.value(state->accountId) == sourceId) {
            context = createContext(sourceId, QStringLiteral("picker"), state->module);
            if (context)
                context->setArguments(arguments);
        }
    } else {
        context = qobject_cast<ProviderUiContext *>(openPicker(sourceId, arguments));
    }
    if (!context)
        throw std::runtime_error("picker_unavailable");
    if (!scope.isEmpty()) {
        connect(this, &ProviderRegistry::sourceScopeCancelled, context,
            [context, sourceId, scope](const QString& cancelledSource, const QString& cancelledScope) {
                if (sourceId == cancelledSource && (cancelledScope.isEmpty() || cancelledScope == scope))
                    context->close();
            });
    }
    QTimer::singleShot(0, this, [this, context = QPointer<ProviderUiContext>(context)] {
        if (context && !context->closed())
            emit componentRequested(context);
    });
    const auto [result, cancelled] = co_await qCoro(context, &ProviderUiContext::finished);
    if (activation && !cancelled)
        ProviderExtensionData::validateValue(result, 16 * 1024, "invalid_activation");
    co_return PickerResult { !cancelled, cancelled ? QVariantMap {} : result };
}

QCoro::Task<QVariantMap> ProviderRegistry::pick(QString accountId, QVariantMap arguments, QString scope)
{
    const auto result = co_await pickResult(accountId, arguments, false, scope);
    co_return result.submitted ? result.values : QVariantMap {};
}

void ProviderRegistry::useAccount(const QString& accountId)
{
    if (postponed([this, accountId] { useAccount(accountId); }))
        return;
    const auto *chosen = account(accountId);
    if (!chosen || removingAccount(accountId))
        return;
    if (m_expired.contains(accountId)) {
        reportProblem(tr("Sign in to %1 again").arg(chosen->label));
        emit accountSelectionFinished(accountId, false);
        return;
    }
    if (m_running.value(accountId).provider && !m_failedAccounts.contains(accountId)) {
        ProviderAccount selected = *chosen;
        selected.enabled = true;
        selected.lastUsed = QDateTime::currentMSecsSinceEpoch();
        for (const auto& other : m_accounts)
            selected.lastUsed = std::max(selected.lastUsed, other.lastUsed + 1);
        commitSelection(selected);
        if (auto *entry = account(accountId))
            *entry = selected;
        persist();
        emit accountsChanged();
        emit accountSelectionFinished(accountId, true);
        return;
    }
    Async::runScoped(
        this, start(accountId, QStringLiteral("switch"), true), [] { }, [](const std::exception_ptr&) { },
        "provider activation");
}

void ProviderRegistry::setAccountEnabled(const QString& accountId, bool enabled)
{
    if (postponed([this, accountId, enabled] { setAccountEnabled(accountId, enabled); }))
        return;
    if (removingAccount(accountId))
        return;
    if (enabled) {
        useAccount(accountId);
        return;
    }
    if (ProviderAccount *entry = account(accountId)) {
        const bool wasEnabled = std::exchange(entry->enabled, false);
        clearGrants(entry->module, entry->activationFamily);
        stop(accountId, wasEnabled ? AccountData::Suspend : AccountData::Keep);
        transition(accountId);
        persist();
        emit accountsChanged();
    }
}

void ProviderRegistry::forgetAccount(const QString& accountId, bool signOut)
{
    ProviderAccount gone;
    if (const auto *entry = account(accountId)) {
        gone = *entry;
    } else {
        const auto waiting = std::ranges::find_if(m_unloadedAccounts,
            [&](const auto& row) { return row.value(QStringLiteral("id")).toString() == accountId; });
        if (waiting == m_unloadedAccounts.end())
            return;
        gone = fromJson(*waiting);
    }
    clearGrants(gone.module, gone.activationFamily);
    std::erase_if(m_accounts, [&](const auto& entry) { return entry.id == accountId; });
    std::erase_if(
        m_unloadedAccounts, [&](const auto& row) { return row.value(QStringLiteral("id")).toString() == accountId; });

    retireProfile(gone, {}, m_startupChoices, m_activationOptions, m_networkEndpoints);
    auto kept = m_accounts;
    for (const auto& row : m_unloadedAccounts)
        kept.push_back(fromJson(row));
    forgetUnusedServers(m_networkProfiles, m_networkEndpoints, kept);
    const auto unused = [this](const auto& entry) { return !m_networkProfiles.contains(entry.key()); };
    m_networkFeedback.removeIf(unused);
    m_networkPointSamples.removeIf(unused);
    if (!m_startupChoices.contains(profileSet(gone)))
        m_awaitingChoice.remove(profileSet(gone));
    m_failedAccounts.remove(accountId);
    m_accountErrors.remove(accountId);
    m_lockedAccounts.remove(accountId);
    m_expired.remove(accountId);
    m_onboarding.remove(accountId);
    m_unavailableConfigurations.remove(accountId);
    // The source outlives the account by one report: where playback stopped.
    // Even a stopped or waiting account can own saved queue entries.
    transition(accountId, AccountData::Forget);
    stopPublished(accountId, signOut);
}

void ProviderRegistry::retireProfile(const ProviderAccount& gone, const QStringList& removed, QVariantMap& startup,
    QVariantMap& options, QVariantMap& endpoints) const
{
    // A pinned startup profile moves to the same person on another server.
    const QString set = profileSet(gone);
    QString replacement;
    bool members = false;
    const auto check = [&](const ProviderAccount& entry) {
        if (removed.contains(entry.id))
            return;
        members |= profileSet(entry) == set;
        if (sameProfile(entry, gone) && replacement.isEmpty())
            replacement = entry.id;
    };
    for (const auto& entry : m_accounts)
        check(entry);
    for (const auto& row : m_unloadedAccounts)
        check(fromJson(row));
    auto choice = startup.value(set).toMap();
    if (!members) {
        startup.remove(set);
        options.remove(familyKey(gone));
    } else if (choice.value(QStringLiteral("account")).toString() == gone.id) {
        if (replacement.isEmpty())
            startup.remove(set);
        else {
            choice.insert(QStringLiteral("account"), replacement);
            startup.insert(set, choice);
        }
    }
    endpoints.remove(gone.id);
}

QCoro::Task<bool> ProviderRegistry::removeAccounts(QStringList ids, bool signOut)
{
    const QPointer<ProviderRegistry> guard(this);
    // Serialize removals, so each save knows which other profiles still
    // share its server. Keep the original account live until its save lands.
    QPromise<void> turn;
    turn.start();
    const auto previous = std::exchange(m_removalTail, turn.future());
    const auto release = qScopeGuard([&turn] { turn.finish(); });
    if (previous.isValid() && !previous.isFinished())
        co_await qCoro(previous).result();
    if (!guard)
        co_return false;
    const auto kept = keptAccountIds();
    ids.removeIf([&](const auto& id) { return !kept.contains(id); });
    if (ids.isEmpty())
        co_return true;
    if (m_restoreFailed || !m_database->unsavedReason().isEmpty()) {
        reportProblem(
            tr("Account not removed. ") + (m_restoreFailed ? keptAccountsNotice() : m_database->unsavedReason()));
        co_return false;
    }
    for (const auto& id : ids) {
        m_removingAccounts.insert(id);
        if (const auto prepared = m_preparing.value(id); !prepared.isEmpty())
            stopPublished(prepared);
        transition(id, AccountData::Hide);
    }
    emit accountsChanged();
    auto staged = std::make_shared<AccountRemoval>(ids);
    // The database thread can still copy these lists after it has answered.
    // Only read them here: a detach would move them while it does, or leave a
    // loop with its begin in one buffer and its end in another.
    const std::shared_ptr<const AccountRemoval> removal = staged;
    m_removalSave = persist(true, std::move(staged));
    auto saved = *m_removalSave;
    // The worker can answer a rejected write before this resumes, and QCoro
    // then never suspends: the whole commit or rollback would land inside the
    // caller's removeAccount(). Resume through the event loop so a staged
    // removal is always its own turn, as an install activation already is.
    const bool committed = co_await Async::deferred(saved);
    if (!guard)
        co_return false;
    if (committed) {
        // Publish the whole committed list before notifying observers.
        savedAccounts(removal->live);
        // The removal read every damaged copy, even if this launch could not.
        m_backupAccounts = removal->backedUp;
        if (!m_backupsReadable)
            forgetRemovedOrigins(*removal, m_savedAccountIds);
        m_backupsReadable = true;
        m_accountListSaved = true;
        m_invalidAccountList = false;
        // Include earlier sign-ins named only in damaged copies.
        for (const auto& id : removal->ids) {
            forgetAccount(id, signOut);
            finishRemoval(id, false);
        }
        if (removal->live.isEmpty())
            emit lastAccountRemoved();
    } else {
        reportProblem(tr("The account could not be removed. Try again."));
    }
    m_removingAccounts.clear();
    m_removalSave = {};
    emit accountsChanged();
    if (!committed) {
        for (const auto& id : ids)
            transition(id);
        readSavedAccounts();
    }
    if (std::exchange(m_saveAgain, false))
        persist(true);
    co_return committed;
}

void ProviderRegistry::removeAccount(const QString& accountId)
{
    if (postponed([this, accountId] { removeAccount(accountId); }))
        return;
    if (removingAccount(accountId) || !keptAccountIds().contains(accountId))
        return;
    Async::runScoped(
        this, removeAccounts({ accountId }, true), [](bool) { }, [](const std::exception_ptr&) { }, "remove account");
}

void ProviderRegistry::cancelActivation(const QString& accountId)
{
    if (postponed([this, accountId] { cancelActivation(accountId); }))
        return;
    const QString prepared = m_preparing.value(accountId);
    if (prepared.isEmpty())
        return;
    stopPublished(prepared);
    transition(accountId);
}

bool ProviderRegistry::setStartupChoice(const QString& accountId, const QString& mode)
{
    const ProviderAccount *entry = account(accountId);
    // Only the authorized, active viewer can become the one opened unasked.
    if (!entry || (mode != QStringLiteral("ask") && mode != QStringLiteral("always") && mode != QStringLiteral("last"))
        || (mode == QStringLiteral("always")
            && (!entry->enabled || !m_running.value(accountId).provider || m_expired.contains(accountId)
                || m_removingAccounts.contains(accountId))))
        return false;
    QVariantMap choice { { QStringLiteral("mode"), mode } };
    if (mode == QStringLiteral("always"))
        choice.insert(QStringLiteral("account"), accountId);
    if (mode == QStringLiteral("last"))
        m_startupChoices.remove(profileSet(*entry));
    else
        m_startupChoices.insert(profileSet(*entry), choice);
    m_onboarding.remove(accountId);
    persist();
    emit accountsChanged();
    return true;
}

void ProviderRegistry::finishOnboarding(const QString& accountId)
{
    if (m_onboarding.remove(accountId))
        emit accountsChanged();
}

QVariantMap ProviderRegistry::activationConfiguration(const QString& accountId) const
{
    if (!hasCapability(accountId, activationCapability))
        return {};
    const auto entry = std::find_if(m_accounts.cbegin(), m_accounts.cend(),
        [&](const ProviderAccount& account) { return account.id == accountId; });
    if (entry == m_accounts.cend() || entry->activationFamily.isEmpty())
        return {};
    return m_activationOptions.value(familyKey(*entry)).toMap();
}

} // namespace Spool
