#pragma once

#include <QByteArray>
#include <QtEnvironmentVariables>

namespace Spool {

// Call this before the first QML or JavaScript engine is made. Qt 6.12 collects
// garbage in steps of 5 ms. A type used inside a page gets its parent only once
// it is complete, and when a step ends in between, the engine takes away the
// properties of the objects in it that are no Items: a list no longer follows
// the finger, a button no longer answers a tap, until the page is opened anew.
// Collecting in one go cannot lose them. Qt repaired it after 6.12.1
// (QTBUG-152364): with a Qt that has the repair this can go.
inline void collectGarbageWhole()
{
    if (!qEnvironmentVariableIsSet("QV4_GC_TIMELIMIT"))
        qputenv("QV4_GC_TIMELIMIT", QByteArrayLiteral("0"));
}

} // namespace Spool
