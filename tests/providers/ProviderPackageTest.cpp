#include "provider/ProviderPackage.h"
#include "ProviderFixture.h"
#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#ifdef Q_OS_WIN
#include <QTimer>
#include <qt_windows.h>
#endif

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <utility>
#include <vector>

namespace {

using SpoolTests::require;

using ProviderFixture::Entries;
using ProviderFixture::makeTar;
using ProviderFixture::makeZstd;

QByteArray manifest(const char *id = "spool.test", const char *version = "1.0.0")
{
    return QStringLiteral(R"({"format": 3, "capabilities": [], "id": "%1", "name": "Test", "version": "%2",
        "entry": "logic/provider.mjs", "icon": "assets/icon.svg", "ui": {"login": "ui/Login.qml"},
        "actions": [{"id": "rename", "label": "Rename"}]})")
        .arg(QLatin1String(id), QLatin1String(version))
        .toUtf8();
}

Entries validEntries(const char *version = "1.0.0")
{
    return { { "manifest.json", manifest("spool.test", version) }, { "logic/", {} },
        { "logic/provider.mjs", "export function createSource() { return {}; }" },
        { "ui/Login.qml", "import QtQuick\nItem {}\n" }, { "assets/icon.svg", "<svg/>" } };
}

bool rejects(const QByteArray& archive, const char *expected = nullptr)
{
    QString error;
    const auto package = Spool::ProviderPackage::read(archive, &error);
    if (package)
        return false;
    if (expected && !error.contains(QLatin1String(expected))) {
        std::cerr << "unexpected error: " << error.toStdString() << '\n';
        return false;
    }
    return true;
}

} // namespace

SPOOL_TEST_MAIN("provider-package-unpack")
{
    QCoreApplication app(argc, argv);
    using namespace Spool;

    QString error;
    const auto package = ProviderPackage::read(makeZstd(makeTar(validEntries())), &error);
    require(package.has_value(), "a valid package is read");
    require(package->manifest.id == QStringLiteral("spool.test") && package->manifest.version == QStringLiteral("1.0.0")
            && package->manifest.entry == QStringLiteral("logic/provider.mjs"),
        "manifest identity and entry are read");
    require(package->manifest.needsAccount(), "a login screen means the provider needs an account");
    require(package->manifest.actions.size() == 1, "valid item actions are retained");
    require(package->files.size() == 4 && !package->files.contains(QStringLiteral("logic/")),
        "files are read and directories are not files");
    const auto withCapabilities = [](const QVariant& capabilities) {
        QJsonObject root = QJsonDocument::fromJson(manifest()).object();
        root.insert(QStringLiteral("capabilities"), QJsonValue::fromVariant(capabilities));
        return QJsonDocument(root).toJson();
    };
    const QStringList declarations { QStringLiteral("search"), QStringLiteral("speedTest"),
        QStringLiteral("suggestions"), QStringLiteral("settingsStorage") };
    const auto declared = ProviderManifest::parse(withCapabilities(declarations), &error);
    require(declared && declared->capabilities == declarations,
        "known optional and baseline capabilities are package declarations");
    const QList<QVariant> malformed { QVariant(), QVariantMap {}, true, QStringLiteral("speedTest"),
        QVariantList { "unknown" }, QVariantList { "search", "search" }, QVariantList { "search", 1 },
        QVariantList { true }, QVariantList { QVariantMap {} }, QVariantList { QString(129, 'x') } };
    for (const QVariant& capabilities : malformed)
        require(!ProviderManifest::parse(withCapabilities(capabilities)), "malformed capability declarations reject");
    for (const QString& obsolete : { QStringLiteral("api"), QStringLiteral("extensions") }) {
        QJsonObject root = QJsonDocument::fromJson(manifest()).object();
        root.insert(obsolete, obsolete == QStringLiteral("api") ? QJsonValue("0.2") : QJsonValue(QJsonObject {}));
        require(!ProviderManifest::parse(QJsonDocument(root).toJson()),
            "obsolete negotiation fields cannot enter current packages");
    }
    QJsonObject missing = QJsonDocument::fromJson(manifest()).object();
    missing.remove(QStringLiteral("capabilities"));
    require(!ProviderManifest::parse(QJsonDocument(missing).toJson()), "capability declarations are explicit");

    const auto withField = [](const QString& key, const QJsonValue& value) {
        QJsonObject object = QJsonDocument::fromJson(manifest()).object();
        object.insert(key, value);
        return ProviderManifest::parse(QJsonDocument(object).toJson());
    };
    const auto origins = withField(
        "origins", QJsonArray { "https://example.invalid:443", "https://example.invalid", "http://[::1]:9000", "*" });
    require(origins && origins->origins == QStringList { "https://example.invalid", "http://[::1]:9000", "*" },
        "inspection displays the same canonical origins used by the runtime");
    for (const QJsonValue& value :
        { QJsonValue("*"), QJsonValue(QJsonArray { 42 }), QJsonValue(QJsonArray { "https://example.invalid/path" }),
            QJsonValue(QJsonArray { "https://example.invalid?scope=demo" }),
            QJsonValue(QJsonArray { "https://example.invalid#section" }),
            QJsonValue(QJsonArray { "http://viewer@example.invalid" }), QJsonValue(QJsonArray { "file:///tmp" }),
            QJsonValue(QJsonArray { "https://example.invalid:0" }) })
        require(!withField("origins", value), "ill-typed and ambiguous origin declarations are rejected");
    require(!withField("homepage", "file:///tmp") && !withField("summary", true) && !withField("publisher", 123)
            && !withField("name", QStringLiteral("Test") + QChar(0x202e))
            && !withField("version", QString(61, QLatin1Char('9')) + QStringLiteral(".0.0"))
            && !withField("version", "1.0.0-.") && !withField("icon", "assets/icon.svg?extra"),
        "manifest text, URLs, and version components are validated before review");
    require(!withField("ui", "ui/Login.qml") && !withField("ui", QJsonObject { { "login", 42 } })
            && !withField("ui", QJsonObject { { "wizard", "ui/../Wizard.qml" } })
            && !withField("ui", QJsonObject { { "wizard", "ui/Wizard.mjs" } }),
        "a UI role's file is checked whether or not this host mounts the role");
    const auto newerScreens
        = withField("ui", QJsonObject { { "login", "ui/Login.qml" }, { "wizard", "ui/Wizard.qml" } });
    require(newerScreens && newerScreens->ui == QMap<QString, QString> { { "login", "ui/Login.qml" } },
        "a screen only a newer host mounts is ignored");
    const auto optional = withField("optionalCapabilities", QJsonArray { "liveTv", "fromANewerHost" });
    require(optional && optional->capabilities.isEmpty()
            && optional->knownOptionalCapabilities() == QStringList { "liveTv" }
            && optional->unknownOptionalCapabilities() == QStringList { "fromANewerHost" },
        "optional capabilities may name what only a newer host has");
    require(withField("optionalCapabilities", QJsonArray {}).has_value(), "an empty optional list is valid");
    for (const QJsonValue& value : { QJsonValue("liveTv"), QJsonValue(QJsonObject {}), QJsonValue(QJsonValue::Null),
             QJsonValue(QJsonArray { "liveTv", "liveTv" }), QJsonValue(QJsonArray { "liveTv", 1 }),
             QJsonValue(QJsonArray { "Live TV" }) })
        require(!withField("optionalCapabilities", value), "a malformed optional list refuses the package");
    QJsonObject twice = QJsonDocument::fromJson(manifest()).object();
    twice.insert("capabilities", QJsonArray { "liveTv" });
    twice.insert("optionalCapabilities", QJsonArray { "liveTv" });
    require(!ProviderManifest::parse(QJsonDocument(twice).toJson()), "a capability is either required or optional");
    const QJsonObject action { { "id", "rename" }, { "label", "Rename" } };
    require(!withField("actions", QJsonArray { action, action })
            && !withField("actions", QJsonArray { QJsonObject { { "id", "rename" } } })
            && !withField("actions",
                QJsonArray { QJsonObject { { "id", "rename" }, { "label", "Rename" }, { "types", "Movie" } } }),
        "malformed and duplicate action declarations reject the manifest");
    require(!ProviderManifest::parse(manifest() + QByteArray(ProviderManifest::maxBytes, ' ')),
        "manifest parsing has a dedicated size limit");

    // Several raw blocks, as a zstd encoder emits for incompressible input.
    Entries large = validEntries();
    QByteArray noise(300 * 1024, '\0');
    for (qsizetype i = 0; i < noise.size(); ++i)
        noise[i] = char((i * 2654435761u) >> 13);
    large.push_back({ "assets/noise.txt", noise });
    const auto multiBlock = ProviderPackage::read(makeZstd(makeTar(large)));
    require(multiBlock && multiBlock->files.value(QStringLiteral("assets/noise.txt")) == noise,
        "multi-block frames decompress exactly");

    // The pinned package: compressed blocks from the zstd CLI, which the raw
    // blocks makeZstd writes never reach. Found through the lock so a new pin
    // cannot leave this reading a file that is no longer there.
    QFile lock(SpoolTests::fixturePath("providers/lock.json"));
    require(lock.open(QIODevice::ReadOnly), "providers/lock.json is readable");
    const QString archive = QJsonDocument::fromJson(lock.readAll())
                                .object()
                                .value(QStringLiteral("providers"))
                                .toArray()
                                .at(0)
                                .toObject()
                                .value(QStringLiteral("archive"))
                                .toString();
    QFile bundled(SpoolTests::fixturePath("providers/") + archive);
    require(!archive.isEmpty() && bundled.open(QIODevice::ReadOnly), "the pinned provider archive is present");
    const auto pinned = ProviderPackage::read(bundled.readAll(), &error);
    require(pinned && pinned->manifest.id == QStringLiteral("spool.jellyfin"),
        "the pinned Jellyfin package decompresses and validates");

    require(rejects(QByteArrayLiteral("PK\x03\x04not zstd")), "zip archives are refused");
    QByteArray truncated = makeZstd(makeTar(validEntries()));
    truncated.chop(700);
    require(rejects(truncated), "truncated frames are refused");
    const QByteArray validFrame = makeZstd(makeTar(validEntries()));
    require(rejects(validFrame + '\0', "not a valid zstd"), "trailing bytes after the compressed frame are refused");
    require(rejects(validFrame + validFrame, "not a valid zstd"), "concatenated compressed frames are refused");
    QByteArray badHeader = makeTar(validEntries());
    badHeader[0] = 'M';
    require(rejects(makeZstd(badHeader), "Corrupt archive header"), "corrupt tar checksum is refused");
    require(rejects(makeZstd(makeTar(validEntries()).left(513)), "Truncated archive"),
        "a complete compressed frame with a partial tar file is refused");

    Entries fileLimit = validEntries();
    for (int index = 0; index < 508; ++index)
        fileLimit.emplace_back("data/" + QByteArray::number(index) + ".txt", QByteArray {});
    const auto largest = ProviderPackage::read(makeZstd(makeTar(fileLimit)));
    require(largest && largest->files.size() == 512, "exactly 512 files fit alongside directory entries");
    fileLimit.emplace_back("data/extra.txt", QByteArray {});
    require(rejects(makeZstd(makeTar(fileLimit)), "Package is too large"), "one extra file exceeds the file ceiling");

    const auto withEntry = [](QByteArray name, QByteArray data) {
        Entries entries = validEntries();
        entries.push_back({ std::move(name), std::move(data) });
        return makeZstd(makeTar(entries));
    };
    require(rejects(withEntry("../evil.mjs", "x"), "Forbidden path"), "path traversal is refused");
    require(rejects(withEntry("/etc/evil.mjs", "x"), "Forbidden path"), "absolute paths are refused");
    require(rejects(withEntry("logic/.hidden.mjs", "x"), "Forbidden path"), "hidden files are refused");
    require(rejects(withEntry("payload.exe", "x"), "Forbidden path"), "executable extensions are refused");
    require(rejects(withEntry("logic/native.js",
                        QByteArray("\x7f"
                                   "ELF\x02\x01",
                            6)),
                "Native binaries"),
        "native binaries are refused whatever their name");
    require(rejects(withEntry("ui/Page.qml", "import QtQuick\nItem {\n    WorkerScript { source: \"w.mjs\" }\n}"),
                "Worker scripts"),
        "a page cannot start a JavaScript engine that Spool does not prepare");
    require(ProviderPackage::read(
                withEntry("ui/Page.qml",
                    "import QtQuick\n// WorkerScript { source: \"old.js\" }\n/* before:\nWorkerScript {\n} */\n"
                    "Item { property string note: \"WorkerScript { }\" }"))
                .has_value(),
        "a comment or a string about a worker does not stop an installation");
    require(rejects(withEntry("LOGIC/provider.mjs", "x"), "Duplicate path"), "case-folded duplicates are refused");
    require(rejects(withEntry("LOGIC/another.mjs", "x"), "Duplicate path"),
        "different casing of an implicit parent directory is refused");
    require(rejects(withEntry("assets/icon.svg/readme.txt", "text"), "Duplicate path"),
        "a regular file cannot also be a directory");
    require(rejects(withEntry("assets/part./readme.txt", "text"), "Forbidden path")
            && rejects(withEntry("assets/CON.txt", "text"), "Forbidden path")
            && rejects(withEntry("assets/caption?.txt", "text"), "Forbidden path"),
        "nonportable filesystem names are refused before staging");
    require(rejects(withEntry("assets/big.txt", QByteArray(8 * 1024 * 1024 + 1, 'x')), "too large"),
        "regular entries have an independent byte limit");
    require(rejects(QByteArray(ProviderPackage::maxArchiveBytes + 1, 'x'), "too large"),
        "compressed input size is checked before decoding");
    Entries directories = validEntries();
    for (int i = 0; i < 1024; ++i)
        directories.push_back({ "empty-" + QByteArray::number(i) + "/", {} });
    require(rejects(makeZstd(makeTar(directories)), "too many archive entries"),
        "directory headers count toward the archive-entry limit");
    QByteArray singleTerminator = makeTar(validEntries());
    singleTerminator.chop(512);
    require(rejects(makeZstd(singleTerminator), "terminator"), "both tar end blocks are required");
    const QByteArray validArchive = makeZstd(makeTar(validEntries()));
    require(rejects(validArchive + validArchive), "extra zstd frames are rejected");
    require(rejects(makeZstd(makeTar({ { "manifest.json", manifest() }, { "logic/link.mjs", {} } }, '2')),
                "Links and special files"),
        "symlinks are refused");

    Entries missingUi = validEntries();
    missingUi.erase(missingUi.begin() + 3);
    require(rejects(makeZstd(makeTar(missingUi)), "names a missing file"), "every named file must exist");
    require(rejects(makeZstd(makeTar({ { "logic/provider.mjs", "x" } })), "not a JSON object"),
        "a package without a manifest is refused");
    Entries oldFormat = validEntries();
    oldFormat.front().second.replace("\"format\": 3", "\"format\": 2");
    require(rejects(makeZstd(makeTar(oldFormat)), "different version of Spool"), "old manifest formats are refused");
    Entries badId = validEntries();
    badId.front().second = manifest("Not An Id");
    require(rejects(makeZstd(makeTar(badId)), "invalid one"), "malformed ids are refused");

    require(ProviderPackage::compareVersions(QStringLiteral("1.10.0"), QStringLiteral("1.9.9")) > 0,
        "versions compare numerically");
    require(ProviderPackage::compareVersions(QStringLiteral("1.0.0-beta"), QStringLiteral("1.0.0")) < 0,
        "a pre-release sorts before its release");
    require(ProviderPackage::compareVersions(QStringLiteral("1.0"), QStringLiteral("1.0.0")) == 0,
        "missing components are zero");
    require(ProviderManifest::parse(manifest("spool.test", "9223372036854775808.0.0")).has_value(),
        "the manifest accepts decimal version components beyond the native integer range");
    require(ProviderPackage::compareVersions(QStringLiteral("1.2147483648.0"), QStringLiteral("1.2147483647.9")) > 0,
        "large version components do not wrap around at the signed integer boundary");
    require(ProviderPackage::compareVersions(
                QStringLiteral("9223372036854775808.0.0"), QStringLiteral("09223372036854775808.0.0"))
            == 0,
        "numeric version ordering preserves leading zero equivalence for large components");

    QTemporaryDir root;
    require(root.isValid(), "temporary directory created");
    auto mismatched = *package;
    mismatched.manifest.version = QStringLiteral("2.0.0");
    require(!ProviderPackage::stage(mismatched, root.path(), &error)
            && QDir(root.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty(),
        "direct staging rejects a mismatched manifest before touching its destination");
    auto oversized = *package;
    const QByteArray largeFile(8 * 1024 * 1024, 'x');
    for (int i = 0; i < 4; ++i)
        oversized.files.insert(QStringLiteral("assets/part%1.txt").arg(i), largeFile);
    require(!ProviderPackage::stage(oversized, root.path(), &error) && error.contains("too large"),
        "staging enforces the aggregate payload limit");

#ifdef Q_OS_UNIX
    QTemporaryDir linked;
    const QString providerPath = root.filePath(QStringLiteral("spool.test"));
    require(linked.isValid() && QFile::link(linked.path(), providerPath), "a directory link fixture is available");
    require(!ProviderPackage::stage(*package, root.path()) && ProviderPackage::installedVersions(root.path()).isEmpty()
            && QDir(linked.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty(),
        "linked provider directories are neither written nor inventoried");
    require(QFile::remove(providerPath), "directory link fixture is removed");
#endif
    const auto installed = ProviderPackage::install(*package, root.path(), &error);
    require(installed && QFile::exists(QDir(*installed).filePath(QStringLiteral("logic/provider.mjs"))),
        "a package installs into its version directory");
#ifdef Q_OS_WIN
    QDir provider(root.filePath(QStringLiteral("spool.test")));
    const QString marker = QDir(*installed).filePath(QStringLiteral("old.txt"));
    for (bool release : { true, false }) {
        require(QFile(marker).open(QIODevice::WriteOnly), "mark the installed copy");
        auto staged = ProviderPackage::stage(*package, root.path(), &error);
        require(bool(staged), "stage a replacement");
        const auto stages = provider.entryList({ QStringLiteral(".staging-*") }, QDir::Dirs | QDir::Hidden);
        require(stages.size() == 1, "one replacement is staged");
        const auto path = QDir::toNativeSeparators(provider.filePath(stages.front() + QStringLiteral("/manifest.json")))
                              .toStdWString();
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file != INVALID_HANDLE_VALUE, "hold a staged file without delete sharing");
        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, [&] {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        });
        if (release)
            timer.start(200);
        const auto result = QCoro::waitFor(ProviderPackage::activate(*staged, &error));
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
        require(result.has_value() == release && QFile::exists(marker) == !release,
            "a transient lock allows replacement and a persistent lock preserves the installed copy");
    }
    const auto backup = QStringLiteral(".replaced-0123456789abcdef0123456789abcdef-1.0.0");
    require(provider.rename(QStringLiteral("1.0.0"), backup), "leave a backup as after an interrupted rollback");
    const auto savedManifest = provider.filePath(backup + QStringLiteral("/manifest.json"));
    const auto heldManifest = root.filePath(QStringLiteral("held.json"));
    require(QFile::rename(savedManifest, heldManifest) && ProviderPackage::installedVersions(root.path()).isEmpty()
            && provider.exists(backup),
        "a partially removed backup stays out of the inventory");
    require(QFile::rename(heldManifest, savedManifest), "restore the backup manifest");
    require(ProviderPackage::installedVersions(root.path()).value(QStringLiteral("spool.test")) == *installed
            && QFile::exists(marker),
        "the next inventory restores the previous package");
    require(provider.mkdir(backup) && ProviderPackage::install(*package, root.path(), &error) == installed
            && !QFile::exists(marker) && !provider.exists(backup),
        "a leftover backup neither blocks another replacement nor survives it");

    const QString component(120, QLatin1Char('x'));
    const auto deep = root.filePath(component + QLatin1Char('/') + component);
    require(ProviderPackage::install(*package, deep, &error).has_value()
            && ProviderPackage::install(*package, deep, &error).has_value(),
        "packages install and replace beyond MAX_PATH");
#endif
    const auto newer = ProviderPackage::read(makeZstd(makeTar(validEntries("1.1.0"))));
    const auto upgraded = ProviderPackage::install(*newer, root.path(), &error);
    require(upgraded && !QFile::exists(*installed), "installing a newer version removes the older one");
    const QStringList leftovers
        = QDir(root.filePath(QStringLiteral("spool.test"))).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    require(leftovers == QStringList { QStringLiteral("1.1.0") }, "no staging directory is left behind");
    require(ProviderPackage::installedVersions(root.path()).value(QStringLiteral("spool.test")) == *upgraded,
        "the installed version is found again");

    std::cout << "provider package test ok\n";
    return 0;
}
