#include "ProviderPackage.h"
#include "ProviderCapabilityContract.h"

#include <zstd.h>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStringDecoder>
#include <QTemporaryDir>
#include <QUrl>
#include <QUuid>

#ifdef Q_OS_WIN
#include <QCoroTimer>
#include <qt_windows.h>
#endif

#include <algorithm>
#include <stdexcept>
#include <string>

namespace Spool {

namespace {
    constexpr qsizetype kMaxExpandedBytes = 32 * 1024 * 1024;
    constexpr qsizetype kMaxFileBytes = 8 * 1024 * 1024;
    constexpr int kMaxFiles = 512;
    constexpr int kMaxTarEntries = 1024;

    bool fail(QString *error, const QString& message)
    {
        if (error)
            *error = message;
        return false;
    }

    bool validVersion(const QString& version)
    {
        static const QRegularExpression pattern(
            QStringLiteral(R"(\A[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z]+(?:\.[0-9A-Za-z]+)*)?\z)"));
        return version.size() <= 64 && pattern.match(version).hasMatch();
    }

    bool validComponent(const QString& part)
    {
        static const QRegularExpression reserved(
            QStringLiteral(R"(\A(?:con|conin\$|conout\$|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³])(?:\.|\z))"),
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression forbidden(QStringLiteral(R"([\\:"<>|?*#%\p{Cc}\p{Cf}])"));
        return !part.isEmpty() && !part.startsWith(QLatin1Char('.')) && !part.endsWith(QLatin1Char('.'))
            && !part.endsWith(QLatin1Char(' ')) && !reserved.match(part).hasMatch()
            && !forbidden.match(part).hasMatch();
    }

    bool validId(const QString& id)
    {
        static const QRegularExpression pattern(QStringLiteral(R"(\A[a-z][a-z0-9]*(?:[.-][a-z0-9]+)+\z)"));
        return id.size() <= 128 && pattern.match(id).hasMatch() && validComponent(id);
    }

    bool validPath(const QString& path, bool directory = false)
    {
        static const QSet<QString> extensions { QStringLiteral("mjs"), QStringLiteral("js"), QStringLiteral("qml"),
            QStringLiteral("json"), QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("svg"),
            QStringLiteral("webp"), QStringLiteral("ttf"), QStringLiteral("otf"), QStringLiteral("txt"),
            QStringLiteral("md"), QStringLiteral("map") };
        if (path.size() > 200)
            return false;
        for (const QString& part : path.split(QLatin1Char('/'))) {
            if (!validComponent(part))
                return false;
        }
        if (directory)
            return true;
        const QFileInfo info(path);
        return extensions.contains(info.suffix().toLower()) || info.fileName() == QStringLiteral("LICENSE")
            || info.fileName() == QStringLiteral("NOTICE");
    }

    struct PackagePaths {
        struct Node {
            QString path;
            bool directory;
            bool explicitEntry;
        };
        QHash<QString, Node> nodes;

        bool insert(const QString& path, bool directory)
        {
            qsizetype end = 0;
            do {
                end = path.indexOf(QLatin1Char('/'), end);
                const bool leaf = end < 0;
                const QString part = leaf ? path : path.first(end++);
                const bool isDirectory = !leaf || directory;
                const QString key = part.toCaseFolded().normalized(QString::NormalizationForm_C);
                auto found = nodes.find(key);
                if (found == nodes.end())
                    nodes.insert(key, { part, isDirectory, leaf });
                else if (found->path != part || found->directory != isDirectory || (leaf && found->explicitEntry))
                    return false;
                else if (leaf)
                    found->explicitEntry = true;
            } while (end >= 0);
            return true;
        }
    };

    bool nativeBinary(const QByteArray& data)
    {
        return data.startsWith("\x7f"
                               "ELF")
            || data.startsWith("MZ") || data.startsWith(QByteArray("\0asm", 4)) || data.startsWith("\xca\xfe\xba\xbe")
            || data.startsWith("\xce\xfa\xed\xfe") || data.startsWith("\xcf\xfa\xed\xfe");
    }

    // A page's WorkerScript runs in an engine of its own, out of reach of
    // removeWeakCollections(). Only an object that begins a line counts: a
    // comment or a string about one must not stop an installation.
    bool startsWorker(const QString& name, const QByteArray& data)
    {
        static const QRegularExpression comment(
            QStringLiteral(R"(/\*.*?(?:\*/|\z))"), QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression worker(
            QStringLiteral(R"(^[ \t]*WorkerScript\s*\{)"), QRegularExpression::MultilineOption);
        return name.endsWith(QStringLiteral(".qml"), Qt::CaseInsensitive) && data.contains("WorkerScript")
            && worker.match(QString::fromUtf8(data).remove(comment)).hasMatch();
    }

    std::optional<qint64> octal(const char *field, int length)
    {
        qint64 value = 0;
        int i = 0;
        while (i < length && field[i] == ' ')
            ++i;
        const int firstDigit = i;
        for (; i < length && field[i] >= '0' && field[i] <= '7'; ++i)
            value = value * 8 + (field[i] - '0');
        if (i == firstDigit || !std::all_of(field + i, field + length, [](char c) { return c == '\0' || c == ' '; }))
            return std::nullopt;
        return value;
    }

    bool readTar(const QByteArray& tar, QMap<QString, QByteArray>& files, QString *error)
    {
        qsizetype offset = 0;
        qsizetype expanded = 0;
        int entries = 0;
        bool rootEntry = false;
        PackagePaths paths;
        QStringDecoder decoder(
            QStringDecoder::Utf8, QStringConverter::Flag::Stateless | QStringConverter::Flag::ConvertInitialBom);
        while (offset + 512 <= tar.size()) {
            const char *header = tar.constData() + offset;
            const auto zero = [](char c) { return c == 0; };
            if (std::all_of(header, header + 512, zero))
                return (tar.size() - offset >= 1024 && tar.size() % 512 == 0
                           && std::all_of(header, tar.constEnd(), zero))
                    || fail(error, QCoreApplication::translate("ProviderPackage", "Invalid archive terminator"));
            if (++entries > kMaxTarEntries)
                return fail(
                    error, QCoreApplication::translate("ProviderPackage", "Package has too many archive entries"));
            if (QByteArrayView(header + 257, 8) != QByteArrayView("ustar\00000", 8)
                && QByteArrayView(header + 257, 8) != QByteArrayView("ustar  \0", 8))
                return fail(
                    error, QCoreApplication::translate("ProviderPackage", "Package must contain a ustar archive"));
            qint64 checksum = 0;
            for (int i = 0; i < 512; ++i)
                checksum += (i >= 148 && i < 156) ? ' ' : static_cast<unsigned char>(header[i]);
            const auto stored = octal(header + 148, 8);
            const auto size = octal(header + 124, 12);
            if (!stored || *stored != checksum || !size || *size < 0)
                return fail(error, QCoreApplication::translate("ProviderPackage", "Corrupt archive header"));
            const QString prefix = decoder(QByteArrayView(header + 345, qstrnlen(header + 345, 155)));
            QString name = decoder(QByteArrayView(header, qstrnlen(header, 100)));
            if (decoder.hasError())
                return fail(error, QCoreApplication::translate("ProviderPackage", "Invalid UTF-8 in package path"));
            if (!prefix.isEmpty())
                name = prefix + QLatin1Char('/') + name;
            const char type = header[156];
            const bool directory = type == '5';
            if (!directory && type != '0' && type != '\0')
                return fail(
                    error, QCoreApplication::translate("ProviderPackage", "Links and special files are not allowed"));
            offset += 512;
            if (directory && *size != 0)
                return fail(error, QCoreApplication::translate("ProviderPackage", "Corrupt directory entry"));
            if (directory && name == QStringLiteral("./")) {
                if (std::exchange(rootEntry, true))
                    return fail(
                        error, QCoreApplication::translate("ProviderPackage", "Duplicate root directory in package"));
                continue;
            }
            if (name.startsWith(QStringLiteral("./")))
                name.remove(0, 2);
            if (directory && name.endsWith(QLatin1Char('/')))
                name.chop(1);
            if (!validPath(name, directory))
                return fail(error, QCoreApplication::translate("ProviderPackage", "Forbidden path in package"));
            if (!paths.insert(name, directory))
                return fail(error,
                    QCoreApplication::translate(
                        "ProviderPackage", "Duplicate path or conflicting directory in package"));
            if (directory)
                continue;
            if (*size > kMaxFileBytes || (expanded += *size) > kMaxExpandedBytes || files.size() >= kMaxFiles)
                return fail(error, QCoreApplication::translate("ProviderPackage", "Package is too large"));
            if (offset + *size > tar.size())
                return fail(error, QCoreApplication::translate("ProviderPackage", "Truncated archive"));
            QByteArray data = tar.mid(offset, *size);
            if (nativeBinary(data))
                return fail(error, QCoreApplication::translate("ProviderPackage", "Native binaries are not allowed"));
            if (startsWorker(name, data))
                return fail(error, QCoreApplication::translate("ProviderPackage", "Worker scripts are not allowed"));
            files.insert(name, std::move(data));
            offset += (*size + 511) / 512 * 512;
        }
        return fail(error, QCoreApplication::translate("ProviderPackage", "Truncated archive"));
    }

    bool webUrl(const QUrl& url)
    {
        return url.isValid() && (url.scheme() == QLatin1String("https") || url.scheme() == QLatin1String("http"))
            && !url.host().isEmpty() && !url.authority().contains(QLatin1Char('@'))
            && !url.host().contains(QLatin1Char('*')) && url.port() != 0;
    }

    bool displayText(const QString& text, qsizetype limit)
    {
        static const QRegularExpression controls(
            QStringLiteral(R"([\p{Cc}\p{Zl}\p{Zp}\x{061c}\x{200e}\x{200f}\x{202a}-\x{202e}\x{2066}-\x{2069}])"));
        return text.size() <= limit && !controls.match(text).hasMatch();
    }

    std::optional<ProviderManifest> manifestFor(const QMap<QString, QByteArray>& files, QString *error)
    {
        const auto manifest = ProviderManifest::parse(files.value(QStringLiteral("manifest.json")), error);
        if (!manifest)
            return std::nullopt;
        QStringList required { manifest->entry };
        required += manifest->ui.values();
        if (!manifest->icon.isEmpty())
            required.append(manifest->icon);
        for (const QString& path : std::as_const(required)) {
            if (!files.contains(path)) {
                fail(error, QStringLiteral("manifest.json names a missing file"));
                return std::nullopt;
            }
        }
        return manifest;
    }

#ifdef Q_OS_WIN
    std::wstring extendedPath(const QString& path)
    {
        // Staging and destination paths are absolute under the canonical install root.
        const auto native = QDir::toNativeSeparators(path);
        const auto prefix = QStringLiteral(R"(\\?\)");
        if (native.startsWith(prefix))
            return native.toStdWString();
        if (native.startsWith(QStringLiteral(R"(\\)")))
            return (prefix + QStringLiteral(R"(UNC\)") + native.sliced(2)).toStdWString();
        return (prefix + native).toStdWString();
    }

    QStringList packageBackups(const QDir& providerDir)
    {
        return providerDir.entryList(
            { QStringLiteral(".replaced-*") }, QDir::Dirs | QDir::Hidden | QDir::NoSymLinks, QDir::Time);
    }
#endif

    QCoro::Task<bool> renamePackage(const QString& from, const QString& to, const std::function<bool()>& admitted)
    {
#ifdef Q_OS_WIN
        const auto source = extendedPath(from);
        const auto target = extendedPath(to);
        // A scanner can hold a freshly written file without delete sharing.
        int delay = 10;
        int remaining = 2000;
        while (!MoveFileW(source.c_str(), target.c_str())) {
            const DWORD code = GetLastError();
            if (!remaining
                || (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION)) {
                qWarning("providers: package rename failed (Win32 error %lu)", code);
                co_return false;
            }
            const int wait = std::min(delay, remaining);
            co_await QCoro::sleepFor(std::chrono::milliseconds(wait));
            if (admitted && !admitted())
                co_return false;
            remaining -= wait;
            delay = std::min(delay * 2, 250);
        }
        co_return true;
#else
        Q_UNUSED(admitted)
        co_return QDir().rename(from, to);
#endif
    }

    bool realDirectory(const QString& path)
    {
        const QFileInfo info(path);
        return !info.isSymLink() && !info.isJunction() && info.isDir() && info.canonicalFilePath() == path;
    }

    bool createPackageDirectories(const QString& staging, const QString& relative)
    {
        QString parent = staging;
        if (!realDirectory(parent))
            return false;
        const auto parts = relative.split(QLatin1Char('/'));
        for (auto it = parts.cbegin(); it != parts.cend() - 1; ++it) {
            const QDir directory(parent);
            directory.mkdir(*it);
            parent = directory.filePath(*it);
            if (!realDirectory(parent))
                return false;
        }
        return true;
    }
} // namespace

QStringList ProviderManifest::knownOptionalCapabilities() const
{
    QStringList names = optionalCapabilities;
    names.removeIf([](const QString& name) { return !ProviderCapabilityContract::known(name); });
    return names;
}

QStringList ProviderManifest::unknownOptionalCapabilities() const
{
    QStringList names = optionalCapabilities;
    names.removeIf(&ProviderCapabilityContract::known);
    return names;
}

std::optional<ProviderManifest> ProviderManifest::parse(const QByteArray& json, QString *error)
{
    if (json.size() > maxBytes) {
        fail(error, QStringLiteral("manifest.json is too large"));
        return std::nullopt;
    }
    const QJsonDocument document = QJsonDocument::fromJson(json);
    const QJsonObject root = document.object();
    if (!document.isObject()) {
        fail(error, QStringLiteral("manifest.json is not a JSON object"));
        return std::nullopt;
    }
    if (!root.value(QStringLiteral("format")).isDouble() || root.value(QStringLiteral("format")).toDouble() != 3
        || root.contains(QStringLiteral("api")) || root.contains(QStringLiteral("extensions"))) {
        fail(error,
            QCoreApplication::translate("ProviderPackage", "This provider was built for a different version of Spool"));
        return std::nullopt;
    }
    ProviderManifest manifest;
    for (const auto& [key, target] : { std::pair { "id", &manifest.id }, { "name", &manifest.name },
             { "version", &manifest.version }, { "publisher", &manifest.publisher }, { "summary", &manifest.summary },
             { "icon", &manifest.icon }, { "entry", &manifest.entry }, { "homepage", &manifest.homepage } }) {
        const QJsonValue value = root.value(QLatin1String(key));
        if (!value.isUndefined() && !value.isString()) {
            fail(error, QCoreApplication::translate("ProviderPackage", "manifest.json has an invalid text field"));
            return std::nullopt;
        }
        *target = value.toString();
    }
    if (!validId(manifest.id) || !validVersion(manifest.version) || manifest.name.trimmed().isEmpty()
        || !displayText(manifest.name, 64) || !displayText(manifest.summary, 120)
        || !displayText(manifest.publisher, 256) || !validPath(manifest.entry)
        || !manifest.entry.endsWith(QStringLiteral(".mjs")) || (!manifest.icon.isEmpty() && !validPath(manifest.icon))
        || (!manifest.homepage.isEmpty()
            && (!displayText(manifest.homepage, 2048) || !webUrl(QUrl(manifest.homepage, QUrl::StrictMode))))) {
        fail(error, QStringLiteral("manifest.json is missing a required field or has an invalid one"));
        return std::nullopt;
    }
    const QJsonValue declared = root.value(QStringLiteral("capabilities"));
    if (!declared.isArray() || declared.toArray().size() > ProviderCapabilityContract::capabilityCount()) {
        fail(error, QStringLiteral("manifest.capabilities is invalid (invalid_capabilities)"));
        return std::nullopt;
    }
    for (const QJsonValue& value : declared.toArray()) {
        if (!value.isString()) {
            fail(error, QStringLiteral("manifest.capabilities is invalid (invalid_capabilities)"));
            return std::nullopt;
        }
        manifest.capabilities.append(value.toString());
    }
    try {
        ProviderCapabilityContract::declarations(manifest.capabilities);
    } catch (const std::runtime_error&) {
        fail(error, QStringLiteral("manifest.capabilities is invalid (invalid_capabilities)"));
        return std::nullopt;
    }
    const QJsonValue optional = root.value(QStringLiteral("optionalCapabilities"));
    const QJsonArray optionalNames = optional.toArray();
    bool validOptional = optional.isUndefined() || optional.isArray();
    for (const QJsonValue& value : optionalNames) {
        validOptional = validOptional && value.isString();
        manifest.optionalCapabilities.append(value.toString());
    }
    try {
        ProviderCapabilityContract::validateOptional(manifest.optionalCapabilities, manifest.capabilities);
    } catch (const std::runtime_error&) {
        validOptional = false;
    }
    if (!validOptional) {
        fail(error, QStringLiteral("manifest.optionalCapabilities is invalid (invalid_capabilities)"));
        return std::nullopt;
    }
    const QJsonValue origins = root.value(QStringLiteral("origins"));
    if (!origins.isUndefined() && (!origins.isArray() || origins.toArray().size() > 128)) {
        fail(error, QStringLiteral("manifest.origins is invalid"));
        return std::nullopt;
    }
    for (const QJsonValue& value : origins.toArray()) {
        QString origin = value.toString();
        if (origin != QLatin1String("*")) {
            QUrl url(origin, QUrl::StrictMode);
            if (!value.isString() || !displayText(origin, 512) || !webUrl(url) || !url.path().isEmpty()
                || url.hasQuery() || url.hasFragment()) {
                fail(error, QStringLiteral("manifest.origins must name HTTP(S) origins or *"));
                return std::nullopt;
            }
            if (url.port() == (url.scheme() == QLatin1String("https") ? 443 : 80))
                url.setPort(-1);
            origin = url.toString(QUrl::FullyEncoded);
        }
        if (!manifest.origins.contains(origin))
            manifest.origins.append(origin);
    }
    const QJsonValue uiValue = root.value(QStringLiteral("ui"));
    if (!uiValue.isUndefined() && !uiValue.isObject()) {
        fail(error, QStringLiteral("manifest.ui is invalid"));
        return std::nullopt;
    }
    const QJsonObject ui = uiValue.toObject();
    for (auto it = ui.begin(); it != ui.end(); ++it) {
        const QString path = it.value().toString();
        if (!validPath(path) || !path.endsWith(QStringLiteral(".qml"))) {
            fail(error, QStringLiteral("manifest.ui names an invalid file"));
            return std::nullopt;
        }
        // A screen only a newer host mounts does not stop this one.
        if (it.key() != QLatin1String("login") && it.key() != QLatin1String("settings")
            && it.key() != QLatin1String("picker")) {
            qInfo("providers: %s: ignoring unknown ui role %s", qPrintable(manifest.id),
                ProviderCapabilityContract::wellFormed(it.key()) ? qPrintable(it.key()) : "(malformed)");
            continue;
        }
        manifest.ui.insert(it.key(), path);
    }
    const QJsonValue actions = root.value(QStringLiteral("actions"));
    if (!actions.isUndefined() && (!actions.isArray() || actions.toArray().size() > 128)) {
        fail(error, QStringLiteral("manifest.actions is invalid"));
        return std::nullopt;
    }
    QSet<QString> actionIds;
    for (const QJsonValue& value : actions.toArray()) {
        const QJsonObject action = value.toObject();
        const QString id = action.value(QStringLiteral("id")).toString();
        const QString label = action.value(QStringLiteral("label")).toString();
        const QJsonValue icon = action.value(QStringLiteral("icon"));
        const QJsonValue enabled = action.value(QStringLiteral("enabled"));
        const QJsonValue reason = action.value(QStringLiteral("reason"));
        const QJsonValue types = action.value(QStringLiteral("types"));
        if (id.trimmed().isEmpty() || !displayText(id, 128) || actionIds.contains(id) || label.trimmed().isEmpty()
            || !displayText(label, 128)
            || (!icon.isUndefined() && (!icon.isString() || !displayText(icon.toString(), 128)))
            || (!enabled.isUndefined() && !enabled.isBool())
            || (!reason.isUndefined() && (!reason.isString() || !displayText(reason.toString(), 256)))
            || (!types.isUndefined() && (!types.isArray() || types.toArray().size() > 64))) {
            fail(error, QStringLiteral("manifest.actions contains an invalid or duplicate action"));
            return std::nullopt;
        }
        for (const QJsonValue& type : types.toArray()) {
            if (!type.isString() || type.toString().isEmpty() || !displayText(type.toString(), 64)) {
                fail(error, QStringLiteral("manifest.actions contains an invalid item type"));
                return std::nullopt;
            }
        }
        actionIds.insert(id);
        manifest.actions.append(action.toVariantMap());
    }
    return manifest;
}

namespace ProviderPackage {

    std::optional<ProviderPackageContents> read(const QByteArray& archive, QString *error)
    {
        if (archive.isEmpty() || archive.size() > maxArchiveBytes) {
            fail(error, QCoreApplication::translate("ProviderPackage", "Package is empty or too large"));
            return std::nullopt;
        }
        // The expanded tar holds every file plus a header per file and padding.
        const size_t ceiling = kMaxExpandedBytes + (kMaxTarEntries + 2) * 1024;
        const auto declared = ZSTD_getFrameContentSize(archive.constData(), archive.size());
        const size_t frameSize = ZSTD_findFrameCompressedSize(archive.constData(), archive.size());
        if (declared == ZSTD_CONTENTSIZE_ERROR || ZSTD_isError(frameSize) || frameSize != size_t(archive.size())
            || (declared != ZSTD_CONTENTSIZE_UNKNOWN && declared > ceiling)) {
            fail(error,
                QCoreApplication::translate(
                    "ProviderPackage", "Package is not a valid zstd-compressed provider archive"));
            return std::nullopt;
        }
        const size_t capacity = declared == ZSTD_CONTENTSIZE_UNKNOWN ? ceiling : static_cast<size_t>(declared);
        QByteArray tar(static_cast<qsizetype>(capacity), Qt::Uninitialized);
        const size_t written = ZSTD_decompress(tar.data(), capacity, archive.constData(), archive.size());
        if (ZSTD_isError(written)) {
            fail(error,
                QCoreApplication::translate(
                    "ProviderPackage", "Package is not a valid zstd-compressed provider archive"));
            return std::nullopt;
        }
        tar.truncate(static_cast<qsizetype>(written));

        ProviderPackageContents package;
        if (!readTar(tar, package.files, error))
            return std::nullopt;
        const auto manifest = manifestFor(package.files, error);
        if (!manifest)
            return std::nullopt;
        package.manifest = *manifest;
        return package;
    }

    StagedPackage::~StagedPackage()
    {
        if (!m_path.isEmpty() && realDirectory(m_path))
            QDir(m_path).removeRecursively();
    }

    std::shared_ptr<StagedPackage> stage(const ProviderPackageContents& package, const QString& root, QString *error,
        const std::function<void(qint64, qint64)>& progress)
    {
        const auto abandon = [error](const QString& message) -> std::shared_ptr<StagedPackage> {
            fail(error, message);
            return {};
        };
        const auto manifest = manifestFor(package.files, error);
        if (!manifest)
            return {};
        if (*manifest != package.manifest)
            return abandon(QCoreApplication::translate("ProviderPackage", "Package manifest does not match its files"));
        if (package.files.size() > kMaxFiles)
            return abandon(QCoreApplication::translate("ProviderPackage", "Package is too large"));
        PackagePaths paths;
        qint64 total = 0;
        for (auto it = package.files.cbegin(); it != package.files.cend(); ++it) {
            if (!validPath(it.key()) || !paths.insert(it.key(), false) || nativeBinary(it.value()))
                return abandon(QCoreApplication::translate("ProviderPackage", "Package contains an invalid file"));
            if (it.value().size() > kMaxFileBytes || (total += it.value().size()) > kMaxExpandedBytes)
                return abandon(QCoreApplication::translate("ProviderPackage", "Package is too large"));
        }

        if (root.isEmpty() || !QDir().mkpath(root))
            return abandon(
                QCoreApplication::translate("ProviderPackage", "Could not create the provider installation directory"));
        const QFileInfo rootInfo(root);
        if (rootInfo.isSymLink() || rootInfo.isJunction() || rootInfo.canonicalFilePath().isEmpty())
            return abandon(QCoreApplication::translate("ProviderPackage", "Invalid provider installation directory"));
        const QDir installDir(rootInfo.canonicalFilePath());
        const QDir providerDir(installDir.filePath(manifest->id));
        installDir.mkdir(manifest->id);
        if (!realDirectory(providerDir.path()))
            return abandon(QCoreApplication::translate("ProviderPackage", "Invalid provider directory"));
        const QString target = providerDir.filePath(manifest->version);
        QTemporaryDir temporary(providerDir.filePath(QStringLiteral(".staging-XXXXXX")));
        if (!temporary.isValid() || !realDirectory(temporary.path()))
            return abandon(
                QCoreApplication::translate("ProviderPackage", "Could not create a private staging directory"));
        auto staged = std::shared_ptr<StagedPackage>(new StagedPackage(temporary.path(), target, manifest->version));
        temporary.setAutoRemove(false);

        qint64 written = 0;
        if (progress)
            progress(0, total);
        for (auto it = package.files.cbegin(); it != package.files.cend(); ++it) {
            if (!createPackageDirectories(staged->m_path, it.key()))
                return abandon(
                    QCoreApplication::translate("ProviderPackage", "Could not create a package file directory"));
            QSaveFile file(QDir(staged->m_path).filePath(it.key()));
            if (!file.open(QIODevice::WriteOnly) || file.write(it.value()) != it.value().size() || !file.commit())
                return abandon(QCoreApplication::translate("ProviderPackage", "Could not write a package file"));
            if (progress)
                progress(written += it.value().size(), total);
        }
        return staged;
    }

    QCoro::Task<std::optional<QString>> activate(StagedPackage& staged, QString *error, std::function<bool()> admitted)
    {
        if (staged.m_path.isEmpty() || !realDirectory(staged.m_path)) {
            fail(error, QCoreApplication::translate("ProviderPackage", "Package staging is unavailable"));
            co_return std::nullopt;
        }
        const QDir providerDir(QFileInfo(staged.m_target).path());
        QString backup
            = providerDir.filePath(QStringLiteral(".replaced-") + QUuid::createUuid().toString(QUuid::Id128));
#ifdef Q_OS_WIN
        backup += QLatin1Char('-') + staged.m_version;
        const auto leftovers = packageBackups(providerDir);
#endif
        const QFileInfo destination(staged.m_target);
        if (destination.isSymLink() || destination.isJunction()
            || (destination.exists() && !realDirectory(staged.m_target))) {
            fail(error, QCoreApplication::translate("ProviderPackage", "Invalid installed package directory"));
            co_return std::nullopt;
        }
        const bool replacing = destination.exists();
        if (replacing && !(co_await renamePackage(staged.m_target, backup, admitted))) {
            fail(error, QCoreApplication::translate("ProviderPackage", "Could not preserve the installed package"));
            co_return std::nullopt;
        }
        if (!(co_await renamePackage(staged.m_path, staged.m_target, admitted))) {
            if (replacing)
                co_await renamePackage(backup, staged.m_target, {});
            fail(error, QCoreApplication::translate("ProviderPackage", "Could not activate the staged package"));
            co_return std::nullopt;
        }
        staged.m_path.clear();
        if (replacing)
            QDir(backup).removeRecursively();
#ifdef Q_OS_WIN
        for (const auto& name : leftovers) {
            const auto path = providerDir.filePath(name);
            if (realDirectory(path))
                QDir(path).removeRecursively();
        }
#endif
        // Uncommitted stages belong to their transactions, never to this one.
        for (const QString& other : providerDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
            const QString path = providerDir.filePath(other);
            if (other != staged.m_version && validVersion(other) && realDirectory(path))
                QDir(path).removeRecursively();
        }
        co_return staged.m_target;
    }

    std::optional<QString> install(const ProviderPackageContents& package, const QString& root, QString *error)
    {
        auto staged = stage(package, root, error);
        return staged ? QCoro::waitFor(activate(*staged, error)) : std::nullopt;
    }

    QMap<QString, QString> installedVersions(const QString& root)
    {
        QMap<QString, QString> result;
        const QFileInfo rootInfo(root);
        const QString canonicalRoot = rootInfo.canonicalFilePath();
        if (root.isEmpty() || rootInfo.isSymLink() || rootInfo.isJunction() || canonicalRoot.isEmpty())
            return {};
        const QDir base(canonicalRoot);
        constexpr auto directories = QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks;
        for (const QString& id : base.entryList(directories)) {
            QDir providerDir(base.filePath(id));
            if (!validId(id) || !realDirectory(providerDir.path()))
                continue;
            QString newest;
            for (const QString& version : providerDir.entryList(directories)) {
                if (validVersion(version) && realDirectory(providerDir.filePath(version))
                    && (newest.isEmpty() || compareVersions(version, newest) > 0))
                    newest = version;
            }
#ifdef Q_OS_WIN
            // A failed rollback leaves the previous copy under its versioned backup name.
            if (newest.isEmpty()) {
                static const QRegularExpression pattern(QStringLiteral(R"(\A\.replaced-[0-9a-f]{32}-(.+)\z)"));
                for (const QString& backup : packageBackups(providerDir)) {
                    const QString version = pattern.match(backup).captured(1);
                    const auto path = providerDir.filePath(backup);
                    const QFileInfo manifest(QDir(path).filePath(QStringLiteral("manifest.json")));
                    if (validVersion(version) && realDirectory(path) && manifest.isFile() && !manifest.isSymLink()
                        && providerDir.rename(backup, version)) {
                        newest = version;
                        break;
                    }
                }
            }
#endif
            if (!newest.isEmpty())
                result.insert(id, providerDir.filePath(newest));
        }
        return result;
    }

    int compareVersions(const QString& left, const QString& right)
    {
        const auto split = [](const QString& version) {
            const qsizetype dash = version.indexOf(QLatin1Char('-'));
            return std::pair { version.left(dash < 0 ? version.size() : dash).split(QLatin1Char('.')),
                dash < 0 ? QString() : version.mid(dash + 1) };
        };
        const auto [leftCore, leftPre] = split(left);
        const auto [rightCore, rightPre] = split(right);
        const auto significantDigits = [](const QStringList& components, qsizetype index) {
            QStringView digits
                = index < components.size() ? QStringView(components.at(index)).trimmed() : QStringView {};
            if (std::any_of(digits.begin(), digits.end(),
                    [](QChar digit) { return digit < QLatin1Char('0') || digit > QLatin1Char('9'); }))
                return QStringView {};
            while (digits.startsWith(QLatin1Char('0')))
                digits = digits.sliced(1);
            return digits;
        };
        for (qsizetype i = 0; i < std::max(leftCore.size(), rightCore.size()); ++i) {
            const QStringView a = significantDigits(leftCore, i);
            const QStringView b = significantDigits(rightCore, i);
            if (a.size() != b.size())
                return a.size() < b.size() ? -1 : 1;
            if (a != b)
                return a < b ? -1 : 1;
        }
        if (leftPre == rightPre)
            return 0;
        if (leftPre.isEmpty() || rightPre.isEmpty())
            return leftPre.isEmpty() ? 1 : -1;
        return leftPre < rightPre ? -1 : 1;
    }

} // namespace ProviderPackage
} // namespace Spool
