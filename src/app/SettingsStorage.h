#pragma once

#include <QCoroTask>
#include <QString>
#include <QVariant>

#include <memory>
#include <optional>

namespace Spool {
class ProviderRegistry;

class SettingsStorage {
public:
    struct Limits {
        qsizetype maximumBytes;
        bool conditionalWrites;
        // Documents the app may keep; providers that do not say allow one.
        qsizetype maximumDocuments = 1;
    };
    struct Document {
        QVariant payload;
        QString revision;
    };

    virtual ~SettingsStorage() = default;
    virtual bool available(const QString& account) const = 0;
    virtual QCoro::Task<Limits> limits(QString account) = 0;
    virtual QCoro::Task<std::optional<Document>> read(QString account, QString key) = 0;
    // A supplied empty revision requests create-if-absent.
    virtual QCoro::Task<void> write(
        QString account, QString key, QVariant payload, std::optional<QString> revision = std::nullopt)
        = 0;
    virtual QCoro::Task<void> remove(QString account, QString key) = 0;
};

std::unique_ptr<SettingsStorage> providerSettingsStorage(ProviderRegistry& registry, QString scope);
}
