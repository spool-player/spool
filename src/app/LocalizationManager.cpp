#include "LocalizationManager.h"
#include "SettingsSchema.h"

#include <QCoreApplication>
#include <QDebug>
#include <QLocale>
#include <QSettings>

namespace Spool {

namespace {
    constexpr auto kSettingsKey = "i18n/locale";

    QString supportedLocale(const QString& localeTag)
    {
        if (localeTag.isEmpty())
            return QStringLiteral("en-US");
        const QString name = QLocale(localeTag).name();
        if (name == QLatin1String("en_AU"))
            return QStringLiteral("en-AU");
        return name == QLatin1String("en_GB") ? QStringLiteral("en-GB") : QStringLiteral("en-US");
    }
}

LocalizationManager::LocalizationManager(QObject *parent)
    : QObject(parent)
{
    QSettings settings;
    const QString persisted = settings.value(QLatin1String(kSettingsKey)).toString();
    if (persisted.isEmpty() || persisted == QLatin1String("system")) {
        m_useSystem = true;
        applyLocale(QLocale::system().bcp47Name());
    } else {
        m_useSystem = false;
        applyLocale(persisted);
    }
}

QString LocalizationManager::shortTimeFormat() const
{
    const auto system = QLocale::system();
    if (system.language() != QLocale::C)
        return system.timeFormat(QLocale::ShortFormat);
    // Startup sets LANG to C for the player. Qt can still have a regional
    // clock even when it reports C for the system language.
    for (const char *key : { "LC_ALL", "LC_TIME" }) {
        const QLocale clock(qEnvironmentVariable(key));
        if (clock.language() != QLocale::C)
            return clock.timeFormat(QLocale::ShortFormat);
    }
    return QLocale(m_currentLocale).timeFormat(QLocale::ShortFormat);
}

QString LocalizationManager::currentLocale() const
{
    return m_currentLocale;
}

QString LocalizationManager::bcp47Locale() const
{
    return m_currentLocale;
}

QStringList LocalizationManager::availableLocales() const
{
    QStringList locales;
    const auto& spec = *findSettingSpec(QLatin1String(kSettingsKey));
    for (qsizetype i = 0; i < spec.choiceCount; ++i)
        locales.append(QLatin1String(spec.choices[i].value));
    return locales;
}

void LocalizationManager::attachToEngine(QQmlEngine *engine)
{
    m_engine = engine;
    if (m_engine)
        m_engine->setUiLanguage(m_currentLocale);
}

void LocalizationManager::setLocale(const QString& localeTag)
{
    if (localeTag == QLatin1String("system")) {
        useSystemDefault();
        return;
    }
    m_useSystem = false;
    const QString normalized = supportedLocale(localeTag);
    QSettings().setValue(QLatin1String(kSettingsKey), normalized);
    applyLocale(normalized);
}

void LocalizationManager::useSystemDefault()
{
    m_useSystem = true;
    QSettings().setValue(QLatin1String(kSettingsKey), QStringLiteral("system"));
    applyLocale(QLocale::system().bcp47Name());
}

QString LocalizationManager::displayNameFor(const QString& localeTag) const
{
    if (localeTag == QLatin1String("system")) {
        // The C and POSIX locales name no language.
        const QLocale::Language language = QLocale::system().language();
        return language == QLocale::C || language == QLocale::AnyLanguage
            ? tr("System default")
            : tr("System (%1)").arg(QLocale::languageToString(language));
    }
    return QLocale(localeTag).nativeLanguageName();
}

QLocale LocalizationManager::formattingLocale(const QLocale& system, const QLocale& texts)
{
    // Keep regional overrides such as a 24-hour clock, but never mix
    // scripts or month names from another language into the catalog.
    return system.language() == texts.language() ? system : texts;
}

void LocalizationManager::applyLocale(const QString& localeTag)
{
    const QString normalized = supportedLocale(localeTag);
    const QLocale locale(normalized);
    QLocale::setDefault(m_useSystem ? formattingLocale(QLocale::system(), locale) : locale);

    qApp->removeTranslator(&m_translator);
    const QString resourcePath = QStringLiteral(":/i18n/spool_%1.qm").arg(locale.name());
    if (m_translator.load(resourcePath)) {
        qApp->installTranslator(&m_translator);
    } else {
        qWarning() << "i18n: could not load shipped catalog" << resourcePath;
    }

    m_currentLocale = normalized;
    if (m_engine)
        m_engine->setUiLanguage(m_currentLocale);
    emit localeChanged();
}

} // namespace Spool
