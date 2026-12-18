#pragma once

#include <QByteArray>
#include <QString>

namespace Spool {
// Language is the normalized bibliographic ISO 639-2 code.
QByteArray subtitleUtf8(const QByteArray& bytes, const QString& language);
}
