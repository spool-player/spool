#pragma once

#include "../common/ByteSize.h"
#include "StreamingCachePolicy.h"

#include <QObject>

namespace Spool {

// Shared wording for values QML shows, as the Format singleton.
class DisplayFormat final : public QObject {
    Q_OBJECT
    Q_PROPERTY(int seekStepSeconds READ seekStepSeconds CONSTANT)

public:
    using QObject::QObject;

    int seekStepSeconds() const
    {
        return kSeekStepSeconds;
    }

    Q_INVOKABLE QString bytes(qint64 bytes) const
    {
        return byteSizeLabel(bytes);
    }
};

} // namespace Spool
