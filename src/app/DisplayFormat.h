#pragma once

#include "../common/ByteSize.h"

#include <QObject>

namespace Spool {

// Shared wording for values QML shows, as the Format singleton.
class DisplayFormat final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    Q_INVOKABLE QString bytes(qint64 bytes) const
    {
        return byteSizeLabel(bytes);
    }
};

} // namespace Spool
