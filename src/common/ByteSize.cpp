#include "ByteSize.h"

#include <algorithm>
#include <array>

namespace Spool {

QString byteSizeLabel(qint64 bytes)
{
    constexpr std::array units { "B", "KB", "MB", "GB", "TB" };
    if (bytes < 1024)
        return QString::number(std::max<qint64>(0, bytes)) + QStringLiteral(" B");
    double value = double(bytes);
    size_t unit = 0;
    // 1023.95 is where one decimal would round up to 1024.0 of this unit.
    while (value >= 1023.95 && unit + 1 < units.size()) {
        value /= 1024;
        ++unit;
    }
    return QString::number(value, 'f', 1) + QLatin1Char(' ') + QLatin1String(units[unit]);
}

} // namespace Spool
