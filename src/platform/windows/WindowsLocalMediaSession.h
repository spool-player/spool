#pragma once

#include <QtGlobal>

#include <memory>

namespace Spool {

class LocalMediaSessionBackend;

std::unique_ptr<LocalMediaSessionBackend> createWindowsLocalMediaSession(quintptr windowId);

} // namespace Spool
