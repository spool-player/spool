#pragma once

#include "../player/AudioFilters.h"
#include "SettingsSyncDocument.h"

#include <QString>
#include <QVariantMap>

#include <optional>

// The audio filter profile travels as stamped parts rather than one value, so
// two devices editing different chains or outputs both keep their edit.
//
// Library document: "chain/<id>" -> chain definition, "stack" -> default stack,
// "salt" -> the account salt for device keys, "epoch" -> renewed whenever
// tombstones are pruned.
// Device document: "output/<digest>" -> {"stack": rows}. The digest is an HMAC
// of the output under the salt; output names and device IDs stay local.
// A deleted part is a stamped null, so a peer that still has it cannot bring it back.
namespace Spool::AudioLibrarySync {

using Entries = SettingsSyncDocument::Entries;

inline constexpr auto LibraryDocument = "6f1d8a2c-3b4e-4f5a-9c7d-2e8b1a0f4d63";
inline constexpr auto SaltKey = "salt";
inline constexpr auto EpochKey = "epoch";
inline constexpr qsizetype MaximumTombstones = 256;

struct Parts {
    QVariantMap library;
    QVariantMap device;
};

// HMAC-SHA256 of an output key under the account salt (hex), truncated to 128 bits.
QString outputDigest(const QString& output, const QString& salt);

// Splits a stored profile (AudioFilters::encodeProfile output). Device parts
// are keyed by outputDigest and hold only the stack; without a salt there are none.
Parts split(const QString& profile, const QString& salt = {});

// The stack parts to upload for `parts`. A row this device left as `composed`
// has it takes the replica's row, so a row disabled here only to fit the
// budget stays as the account has it; rows naming a chain the replica holds
// but this device could not compose are kept in place, unchanged.
QVariantMap uploadable(
    const QVariantMap& parts, const QVariantMap& composed, const Entries& replica, const QVariantMap& composedLibrary);

// Stamps the parts that differ from `base` and tombstones base parts that are
// gone. `counter` advances past every new stamp.
Entries changes(const QVariantMap& parts, const QVariantMap& base, QString& counter);

// Past MaximumTombstones every tombstone is dropped and the epoch is renewed.
// A device whose replica has another epoch resyncs from the account instead of
// merging, so a deletion pruned while it was away cannot come back.
Entries pruned(Entries entries, QString& counter);
QString epoch(const Entries& entries);
// For a document with one writer: keeps the newest MaximumTombstones.
Entries prunedOldest(Entries entries);

struct Composition {
    QString profile;
    // Stack rows disabled here to fit the gain or step budget, with why.
    QList<AudioFilters::BudgetNote> disabled;
    // Chains left out to fit 64 chains or the profile size.
    int leftOut = 0;
    QStringList leftOutNames;
};

// Builds a profile from the library and device entries, degrading rather than
// failing: a chain that fails validation is never applied (the local version
// stays, or it is left out), rows over the budget are disabled, and chains
// past the limits are left out, newest to this device first. Stack rows naming
// a missing chain are dropped. Library order follows `local`, then new chains
// by name. Device outputs are matched to `outputs` (key -> description) by
// digest; without `device`, the local profile's outputs are kept.
std::optional<Composition> compose(const Entries& library, const std::optional<Entries>& device, const QString& local,
    const QString& salt, const QVariantMap& outputs, QString& error);

// Drops output keys that are not digests, as builds before digests wrote
// them (raw output IDs). They are removed rather than tombstoned: a
// tombstone would keep the raw ID in its key.
Entries withoutRawOutputs(Entries device);

// The same profile, independent of key order and whitespace.
QString normalized(const QString& profile);

// Whether the library parts (chains and default stack) of two profiles match.
bool sameLibrary(const QString& left, const QString& right);

// Chain IDs of a profile.
QStringList chainIds(const QString& profile);

} // namespace Spool::AudioLibrarySync
