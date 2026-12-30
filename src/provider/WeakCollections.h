#pragma once

class QJSEngine;

namespace Spool {

// Takes WeakSet, WeakMap, WeakRef and FinalizationRegistry away from an engine
// that runs a provider's code, so that using one is an ordinary script error.
//
// Up to Qt 6.12.1 the garbage collector frees the keys of a weak collection but
// leaves them in it, so a later lookup reads freed memory and takes the app down
// (QTBUG-153076). Call this before the engine runs any provider code. It can go
// once every platform's Qt has that fix.
void removeWeakCollections(QJSEngine *engine);

// Keeps an engine from resuming a generator (function*, yield), so that using
// one is an ordinary script error too. The engine's own iterators still work.
//
// Up to Qt 6.12.0 the garbage collector misses what a generator stores while a
// collection is under way and frees it, so resuming the generator reads freed
// memory (QTBUG-151273). Same rule: call it before any provider code runs, and
// it can go once every platform has Qt 6.12.1.
void disableGenerators(QJSEngine *engine);

} // namespace Spool
