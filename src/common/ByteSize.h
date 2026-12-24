#pragma once

#include <QString>

namespace Spool {

// A file or memory size as every screen words it: "512 B", "1.4 GB". Units are
// KB, MB, GB and TB of 1024 each, so one file reads the same number everywhere.
QString byteSizeLabel(qint64 bytes);

} // namespace Spool
