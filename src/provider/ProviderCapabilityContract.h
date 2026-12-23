#pragma once

#include <QStringList>
#include <QVariantMap>

namespace Spool::ProviderCapabilityContract {

// This host's set of capability names is closed: a package requiring any other
// is refused. Optional declarations and account offers may name more, up to
// maximumNames; what this host does not know is dropped. Malformed
// declarations and offers throw invalid_capabilities.
inline constexpr qsizetype maximumNames = 64;
qsizetype capabilityCount();
bool known(const QString& name);
// The syntax of a capability name, known or not.
bool wellFormed(const QString& name);
// Approved without a record: installs older than approval records had these.
bool knownBeforeApprovalRecords(const QString& name);
// Declarations are true flags.
QVariantMap declarations(const QStringList& names);
void validateOptional(const QStringList& optional, const QStringList& required);
// The offers for names this host knows; those must be actual booleans.
QVariantMap decodeOffers(const QVariant& value);
QVariantMap intersect(const QVariantMap& declarations, const QVariantMap& offers);

// Empty means a lifecycle, baseline catalogue, or provider-custom operation.
// Optional payload features still require their own runtime permission checks.
QString operationCapability(const QString& operation);

} // namespace Spool::ProviderCapabilityContract
