#include "SettingsStorage.h"

#include <algorithm>

#include "../provider/ProviderRegistry.h"

namespace Spool {
namespace {
    class ProviderSettingsStorage final : public SettingsStorage {
    public:
        ProviderSettingsStorage(ProviderRegistry& registry, QString scope)
            : m_registry(registry)
            , m_scope(std::move(scope))
        {
        }

        bool available(const QString& account) const override
        {
            return m_registry.hasCapability(account, QStringLiteral("settingsStorage"));
        }

        QCoro::Task<Limits> limits(QString account) override
        {
            const auto result = co_await m_registry.callSource(account, QStringLiteral("dataInfo"), {}, m_scope);
            co_return Limits { result.value(QStringLiteral("maxBytes")).toInt(),
                result.value(QStringLiteral("conditionalWrites")).toBool(),
                std::max(1, result.value(QStringLiteral("maxDocuments"), 1).toInt()) };
        }

        QCoro::Task<std::optional<Document>> read(QString account, QString key) override
        {
            QVariantMap arguments { { QStringLiteral("key"), std::move(key) } };
            const auto result = co_await m_registry.callSource(account, QStringLiteral("dataRead"), arguments, m_scope);
            if (!result.value(QStringLiteral("found")).toBool())
                co_return std::nullopt;
            co_return Document { result.value(QStringLiteral("value")),
                result.value(QStringLiteral("revision")).toString() };
        }

        QCoro::Task<void> write(
            QString account, QString key, QVariant payload, std::optional<QString> revision) override
        {
            QVariantMap arguments { { QStringLiteral("key"), std::move(key) },
                { QStringLiteral("value"), std::move(payload) } };
            if (revision)
                arguments.insert(QStringLiteral("expectedRevision"),
                    revision->isEmpty() ? QVariant::fromValue(nullptr) : QVariant(*revision));
            co_await m_registry.callSource(account, QStringLiteral("dataWrite"), arguments, m_scope);
        }

        QCoro::Task<void> remove(QString account, QString key) override
        {
            QVariantMap arguments { { QStringLiteral("key"), std::move(key) } };
            co_await m_registry.callSource(account, QStringLiteral("dataDelete"), arguments, m_scope);
        }

    private:
        ProviderRegistry& m_registry;
        QString m_scope;
    };
}

std::unique_ptr<SettingsStorage> providerSettingsStorage(ProviderRegistry& registry, QString scope)
{
    return std::make_unique<ProviderSettingsStorage>(registry, std::move(scope));
}
}
