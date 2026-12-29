#include "app/LocalizationManager.h"
#include "app/SettingsSchema.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QLocale>
#include <QPointer>
#include <QProcess>
#include <QQmlEngine>
#include <QSettings>
#include <QTemporaryDir>
#include <QTranslator>

#include <cstring>

using Spool::LocalizationManager;
using SpoolTests::require;

namespace {

// Makes installation and removal observable even though the English catalogs
// intentionally translate most strings to their source spelling.
class BaselineTranslator final : public QTranslator {
public:
    bool isEmpty() const override
    {
        return false;
    }

    QString translate(const char *context, const char *source, const char *, int) const override
    {
        if (context && source && std::strcmp(context, "app") == 0 && std::strcmp(source, "Home") == 0)
            return QStringLiteral("catalog removed");
        return {};
    }
};

void shippedCatalogsLoad()
{
    LocalizationManager manager;
    require(manager.availableLocales()
            == QStringList { QStringLiteral("system"), QStringLiteral("en-AU"), QStringLiteral("en-GB"),
                QStringLiteral("en-US") },
        "supported choices must match the shipped catalogs");
    for (const QString& tag : manager.availableLocales()) {
        if (tag == QLatin1String("system"))
            continue;
        const QString qtName = QString(tag).replace(QLatin1Char('-'), QLatin1Char('_'));
        const QString path = QStringLiteral(":/i18n/spool_%1.qm").arg(qtName);
        require(QFile::exists(path), "supported catalog resource is missing");
        QTranslator translator;
        require(translator.load(path), "supported catalog resource is invalid or empty");
        require(!translator.isEmpty(), "supported catalog contains no translations");
        require(translator.language() == qtName, "catalog declares the wrong locale");
        require(translator.translate("app", "Home") == QLatin1String("Home"), "navigation translation is missing");
        require(translator.translate("app", "Spool") == QLatin1String("Spool"), "product translation is missing");
        require(translator.translate("PlayerSeekBar", "Ends at %1") == QLatin1String("Ends at %1"),
            "current QML translation or its placeholder is missing");
    }
}

void catalogsCountAndSpell()
{
    const struct {
        const char *context;
        const char *source;
        const char *one;
        const char *two;
    } counts[] = {
        { "SettingsPage", "%n downloads · Play downloads offline", "1 download · Play downloads offline",
            "2 downloads · Play downloads offline" },
        { "SettingsPage", "%n accounts", "1 account", "2 accounts" },
        { "AddProviderPage", "%n accounts added · Add another", "1 account added · Add another",
            "2 accounts added · Add another" },
        { "SettingsSyncPage", "This removes %n chains from this device.", "This removes 1 chain from this device.",
            "This removes 2 chains from this device." },
        { "Spool::FilterCatalog", "Skipped %n catalog chains this version of Spool cannot use.",
            "Skipped 1 catalog chain this version of Spool cannot use.",
            "Skipped 2 catalog chains this version of Spool cannot use." },
        { "Spool::SettingsSyncController",
            "This account has no room for another device’s output chains (it keeps %n documents). They stay on this "
            "device.",
            "This account has no room for another device’s output chains (it keeps 1 document). They stay on this "
            "device.",
            "This account has no room for another device’s output chains (it keeps 2 documents). They stay on this "
            "device." },
        { "SourceActions", "Remove %1 and its %n profiles from Spool on this device? %2",
            "Remove %1 and its 1 profile from Spool on this device? %2",
            "Remove %1 and its 2 profiles from Spool on this device? %2" },
        { "SourceActions", "Remove %1 and its %n accounts from Spool on this device? %2",
            "Remove %1 and its 1 account from Spool on this device? %2",
            "Remove %1 and its 2 accounts from Spool on this device? %2" },
        { "SourceActions", "Remove %1 from Spool on this device? This signs out %n accounts. %2",
            "Remove %1 from Spool on this device? This signs out 1 account. %2",
            "Remove %1 from Spool on this device? This signs out 2 accounts. %2" },
        { "GroupMenu", "%n people", "1 person", "2 people" },
        { "Spool::PlayQueueOutlineModel", "%n earlier episodes", "1 earlier episode", "2 earlier episodes" },
        { "Spool::PlayQueueOutlineModel", "%n more episodes", "1 more episode", "2 more episodes" },
    };
    LocalizationManager manager;
    for (const QString& tag : manager.availableLocales()) {
        if (tag == QLatin1String("system"))
            continue;
        manager.setLocale(tag);
        for (const auto& row : counts) {
            require(QCoreApplication::translate(row.context, row.source, nullptr, 1) == QString::fromUtf8(row.one)
                    && QCoreApplication::translate(row.context, row.source, nullptr, 2) == QString::fromUtf8(row.two),
                "a count is missing its singular or plural form");
        }
        const bool us = tag == QLatin1String("en-US");
        require(Spool::settingText("Accent colour") == QLatin1String(us ? "Accent color" : "Accent colour")
                && QCoreApplication::translate("ItemContextMenu", "Add favourite")
                    == QLatin1String(us ? "Add favorite" : "Add favourite")
                && QCoreApplication::translate("Spool::ProviderStore", "Provider inspection cancelled")
                    == QLatin1String(us ? "Provider inspection canceled" : "Provider inspection cancelled")
                && QCoreApplication::translate("ProviderActionPicker", "Cancelling keeps your current account active.")
                    == QLatin1String(us ? "Canceling keeps your current account active."
                                        : "Cancelling keeps your current account active."),
            "a build mixes British and American spelling");
        for (const auto& spec : Spool::settingSpecs()) {
            const QString title = Spool::settingText(spec.title);
            require(!title.contains(QLatin1String(us ? "colour" : "color"), Qt::CaseInsensitive),
                "a setting is spelt for another country");
        }
    }
}

void unnamedSystemLanguage()
{
    LocalizationManager manager;
    const QLocale::Language language = QLocale::system().language();
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    require(language == QLocale::C, "the test did not get the C locale it asked for");
#endif
    const QString label = manager.displayNameFor(QStringLiteral("system"));
    if (language == QLocale::C || language == QLocale::AnyLanguage)
        require(label == QLatin1String("System default"), "the C locale was shown as a language");
    else
        require(label == QStringLiteral("System (%1)").arg(QLocale::languageToString(language)),
            "the system language is not named");
}

void localeTagsNormalize()
{
    LocalizationManager manager;
    const struct {
        const char *input;
        const char *expected;
    } cases[] = {
        { "en-US", "en-US" },
        { "en_US", "en-US" },
        { "en-GB", "en-GB" },
        { "en_GB", "en-GB" },
        { "EN-gb", "en-GB" },
        { "en-Latn-GB", "en-GB" },
        { "en", "en-US" },
        { "en-AU", "en-AU" },
        { "en_AU", "en-AU" },
        { "en-CA", "en-US" },
        { "fr-FR", "en-US" },
        { "invalid", "en-US" },
        { "C", "en-US" },
        { "", "en-US" },
    };
    for (const auto& row : cases) {
        // Empty/invalid input must not inherit the last process-default locale.
        manager.setLocale(QStringLiteral("en-GB"));
        manager.setLocale(QString::fromLatin1(row.input));
        const QString expected = QString::fromLatin1(row.expected);
        const auto system = QLocale::system();
        const auto clock = system.language() == QLocale::C ? QLocale(expected) : system;
        require(manager.shortTimeFormat() == clock.timeFormat(QLocale::ShortFormat),
            "the guide and player use the system clock pattern independently of the catalog");
        require(manager.currentLocale() == expected, "locale tag did not resolve to a supported canonical tag");
        require(manager.bcp47Locale() == expected, "protocol locale differs from the selected locale");
        require(!manager.useSystemLocale(), "explicit locale selection retained system mode");
        require(QLocale().name() == QLocale(expected).name(), "process locale differs from the selected locale");
        require(QSettings().value(QStringLiteral("i18n/locale")).toString() == expected,
            "persisted locale is not canonical");
    }
}

void persistedAndSystemLocalesResolve()
{
    const QLocale us(QStringLiteral("en_US")), british(QStringLiteral("en_GB"));
    require(LocalizationManager::formattingLocale(british, us) == british,
        "English texts retain the British system clock and dates");
    for (const auto& system : { QLocale::c(), QLocale(QStringLiteral("ar_EG")), QLocale(QStringLiteral("ja_JP")) }) {
        const auto chosen = LocalizationManager::formattingLocale(system, us);
        require(chosen.toString(QTime(21, 45), QLocale::ShortFormat) == us.toString(QTime(21, 45), QLocale::ShortFormat)
                && chosen.toString(QDate(2026, 12, 8), QLocale::ShortFormat)
                    == us.toString(QDate(2026, 12, 8), QLocale::ShortFormat),
            "a system without English uses the clock and dates of the English texts");
    }
    for (const QString& saved : { QStringLiteral("en_GB"), QStringLiteral("en_AU"), QStringLiteral("fr-FR"), QString(),
             QStringLiteral("system") }) {
        QSettings().setValue(QStringLiteral("i18n/locale"), saved);
        LocalizationManager manager;
        const bool system = saved.isEmpty() || saved == QLatin1String("system");
        const QString selected = system ? QLocale::system().name() : saved;
        const QString expected = selected == QLatin1String("en_GB") ? QStringLiteral("en-GB")
            : selected == QLatin1String("en_AU")                    ? QStringLiteral("en-AU")
                                                                    : QStringLiteral("en-US");
        require(manager.currentLocale() == expected, "startup did not resolve the stored/system locale");
        require(manager.useSystemLocale() == system, "startup selected the wrong system mode");
        if (system)
            require(QLocale() == LocalizationManager::formattingLocale(QLocale::system(), QLocale(expected)),
                "startup uses the regional formats for the selected texts");
    }
}

void switchingSignalsAndLifetime()
{
    BaselineTranslator baseline;
    require(QCoreApplication::installTranslator(&baseline), "baseline translator was not installed");
    const auto home = [] { return QCoreApplication::translate("app", "Home"); };
    require(home() == QLatin1String("catalog removed"), "a previous manager left its translator installed");
    for (int iteration = 0; iteration < 32; ++iteration) {
        QObject owner;
        auto *manager = new LocalizationManager(&owner);
        QPointer<LocalizationManager> lifetime(manager);
        int signalCount = 0;
        QObject::connect(manager, &LocalizationManager::localeChanged, &owner, [&] {
            ++signalCount;
            require(home() == QLatin1String("Home"), "signal preceded translator installation");
            const QString saved = QSettings().value(QStringLiteral("i18n/locale")).toString();
            require(saved == (manager->useSystemLocale() ? QStringLiteral("system") : manager->currentLocale()),
                "signal preceded settings persistence");
        });
        {
            QQmlEngine engine;
            manager->attachToEngine(&engine);
            require(engine.uiLanguage() == manager->currentLocale(), "engine did not receive the initial locale");
            for (const QString& tag : { QStringLiteral("en-GB"), QStringLiteral("en_US"), QStringLiteral("en-AU"),
                     QStringLiteral("en-US") }) {
                const int before = signalCount;
                manager->setLocale(tag);
                require(signalCount == before + 1, "locale request must emit exactly one notification");
                require(engine.uiLanguage() == manager->currentLocale(), "engine locale was not updated");
                require(home() == QLatin1String("Home"), "switch removed the active translator");
            }
        }
        // The QML engine can be destroyed before its localization manager.
        manager->setLocale(QStringLiteral("en-GB"));
        const int before = signalCount;
        manager->setLocale(QStringLiteral("system"));
        require(signalCount == before + 1 && manager->useSystemLocale(), "system mode did not notify exactly once");
        const QString expected = QLocale::system().name() == QLatin1String("en_GB") ? QStringLiteral("en-GB")
            : QLocale::system().name() == QLatin1String("en_AU")                    ? QStringLiteral("en-AU")
                                                                                    : QStringLiteral("en-US");
        require(manager->currentLocale() == expected, "system selection did not use the supported fallback");
        require(QLocale() == LocalizationManager::formattingLocale(QLocale::system(), QLocale(expected)),
            "switching back to System restores the viewer’s clock");
        manager->useSystemDefault();
        require(signalCount == before + 2, "direct system selection did not notify exactly once");
        delete manager;
        require(lifetime.isNull(), "manager was not released");
        require(owner.children().isEmpty(), "manager retained owned objects after destruction");
        require(home() == QLatin1String("catalog removed"), "manager left a translator installed after destruction");
    }
    require(QCoreApplication::removeTranslator(&baseline), "baseline translator could not be removed");
}

} // namespace

SPOOL_TEST_MAIN("localization-manager")
{
    // Read once, before the application: a system that names no language.
    const auto expectedClock = qgetenv("SPOOL_TEST_CLOCK");
    if (expectedClock.isEmpty()) {
        qputenv("LC_ALL", "C.UTF-8");
        qunsetenv("LC_TIME");
    }
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    require(directory.isValid(), "temporary settings directory was not created");
    QCoreApplication::setOrganizationName(QStringLiteral("SpoolTests"));
    QCoreApplication::setApplicationName(QStringLiteral("LocalizationManager"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory.path());
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (!expectedClock.isEmpty()) {
        LocalizationManager manager;
        manager.setLocale(QStringLiteral("en-US"));
        return manager.shortTimeFormat() == QLocale(QString::fromLatin1(expectedClock)).timeFormat(QLocale::ShortFormat)
            ? EXIT_SUCCESS
            : EXIT_FAILURE;
    }
    // Qt reads the locale once per process. Match the C LANG set at startup.
    struct Clock {
        const char *lang, *all, *time, *expected;
    };
    const Clock clocks[] = { { "C.UTF-8", "", "de_DE.UTF-8", "de_DE" }, { "C.UTF-8", "", "en_GB.UTF-8", "en_GB" },
        { "C.UTF-8", "de_DE.UTF-8", "en_US.UTF-8", "de_DE" }, { "C.UTF-8", "", "", "en_US" }, { "", "", "", "en_US" } };
    for (const auto& [lang, all, time, expected] : clocks) {
        auto env = QProcessEnvironment::systemEnvironment();
        const auto set = [&](const QString& name, const char *value) {
            if (*value)
                env.insert(name, value);
            else
                env.remove(name);
        };
        set("LANG", lang);
        set("LC_ALL", all);
        set("LC_TIME", time);
        env.insert("SPOOL_TEST_CLOCK", expected);
        QProcess child;
        child.setProcessEnvironment(env);
        child.start(QCoreApplication::applicationFilePath(), { "--child", "localization-manager" });
        require(child.waitForFinished() && child.exitStatus() == QProcess::NormalExit && child.exitCode() == 0,
            qPrintable(QStringLiteral("US English clock for LANG=%1 LC_ALL=%2 LC_TIME=%3").arg(lang, all, time)));
    }
#endif
    shippedCatalogsLoad();
    catalogsCountAndSpell();
    unnamedSystemLanguage();
    localeTagsNormalize();
    persistedAndSystemLocalesResolve();
    switchingSignalsAndLifetime();
    return EXIT_SUCCESS;
}
