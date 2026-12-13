#pragma once

#include <QString>

namespace Spool::QrCode {

// An SVG data URL for an Image, black on white with a quiet zone; empty when
// the text does not fit a QR code.
QString svgDataUrl(const QByteArray& text);

} // namespace Spool::QrCode
