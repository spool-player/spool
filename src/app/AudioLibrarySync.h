#pragma once

#include "SettingsSyncDocument.h"

#include <QString>
#include <QVariantMap>

#include <optional>

// The audio filter profile travels as stamped parts rather than one value, so
// two devices editing different chains or outputs both keep their edit.
//
// Library document: "chain/<id>" -> chain definition, "stack" -> default stack,
// "salt" -> the account salt for device document keys.
// Device document: "output/<key>" -> that output's stack.
// A deleted part is a stamped null, so a peer that still has it cannot bring it back.
namespace Spool::AudioLibrarySync {

using Entries = SettingsSyncDocument::Entries;

inline constexpr auto LibraryDocument = "6f1d8a2c-3b4e-4f5a-9c7d-2e8b1a0f4d63";
inline constexpr auto SaltKey = "salt";
inline constexpr qsizetype MaximumTombstones = 256;

struct Parts {
    QVariantMap library;
    QVariantMap device;
};

// Splits a stored profile (AudioFilters::encodeProfile output).
Parts split(const QString& profile);

// Stamps the parts that differ from `base` and tombstones base parts that are
// gone. `base` is what this device last composed from the account, so a part it
// could not represent (an unknown filter, a hostile chain) is never deleted.
// `counter` advances past every new stamp.
Entries changes(const QVariantMap& parts, const QVariantMap& base, QString& counter);

// Keeps the newest tombstones within MaximumTombstones.
Entries pruned(Entries entries);

// Builds a profile from the library and device entries. A chain that fails
// validation is never applied: the local version stays, or it is left out.
// Stack rows naming a missing chain are dropped.
// Library order follows `local`, then new chains by name. A library without a
// default stack composes an empty one. Without `device`, the local profile's
// outputs are kept.
std::optional<QString> compose(
    const Entries& library, const std::optional<Entries>& device, const QString& local, QString& error);

// The same profile, independent of key order and whitespace.
QString normalized(const QString& profile);

// Whether the library parts (chains and default stack) of two profiles match.
bool sameLibrary(const QString& left, const QString& right);

} // namespace Spool::AudioLibrarySync
