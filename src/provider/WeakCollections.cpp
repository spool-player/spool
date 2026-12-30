#include "WeakCollections.h"

#include <QJSEngine>
#include <QJSValue>

#include <QtQml/private/qv4engine_p.h>
#include <QtQml/private/qv4object_p.h>
#include <QtQml/private/qv4scopedvalue_p.h>

namespace Spool {

void removeWeakCollections(QJSEngine *engine)
{
    QJSValue global = engine->globalObject();
    for (const char *name : { "WeakSet", "WeakMap", "WeakRef", "FinalizationRegistry" }) {
        const QString key = QString::fromLatin1(name);
        if (global.deleteProperty(key))
            continue;
        // A QML engine locks its global object against every script and against
        // QJSValue, so its entry is emptied in place instead.
        QV4::ExecutionEngine *v4 = engine->handle();
        QV4::Scope scope(v4);
        QV4::ScopedString id(scope, v4->newIdentifier(key));
        const auto entry = v4->globalObject->internalClass()->find(id->toPropertyKey());
        if (entry.isValid())
            v4->globalObject->setProperty(v4, entry.index, QV4::Value::undefinedValue());
    }
}

void disableGenerators(QJSEngine *engine)
{
    // function* is syntax and stays, but these are the only ways into a generator.
    QJSValue generator = engine->evaluate(QStringLiteral("Object.getPrototypeOf(function*() {}).prototype"));
    for (const char *name : { "next", "return", "throw" })
        generator.deleteProperty(QString::fromLatin1(name));
}

} // namespace Spool
