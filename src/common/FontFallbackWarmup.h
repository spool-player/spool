#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

#include <memory>

class QThread;

namespace Spool {

// Qt resolves the first glyph a font lacks by building that font's fallback
// list, and on Windows that list comes from QPlatformFontDatabase, which
// populates every installed family (a DirectWrite CreateFontFace for each
// font) while holding the font database lock. Done lazily, it lands on the
// GUI thread inside the first text layout that needs it: the player seek
// bar's "Ends at" label, whose CLDR time format puts U+202F between the time
// and AM/PM, which the bundled UI fonts do not carry. On a cold machine that
// stalls the app for seconds.
//
// The warm-up populates those families one at a time on a worker thread, so
// the GUI thread never waits more than one family for the lock, and then lays
// out text that needs a fallback in each of the app's own families. When the
// GUI thread later needs a fallback, the list is cached and every family is
// already populated. Rendering is unchanged.
class FontFallbackWarmup final : public QObject {
    Q_OBJECT

public:
    explicit FontFallbackWarmup(QObject *parent = nullptr);
    ~FontFallbackWarmup() override;

    // Starts the worker once; later calls do nothing. The families are the
    // app's own fonts whose fallback lists the warm-up resolves.
    void start(const QStringList& primaryFamilies);
    // Interrupts the worker between families and waits for it. Call before
    // the QGuiApplication is destroyed; the destructor also calls it.
    void stop();

    // Text that needs a fallback in the bundled UI fonts: the narrow no-break
    // and thin spaces CLDR time and number formats emit.
    static QString fallbackSample();

signals:
    // Queued to the object's thread. populated counts the families the worker
    // visited; interrupted is true when stop() cut it short.
    void finished(int populated, qint64 elapsedMs, bool interrupted);

private:
    std::unique_ptr<QThread> m_thread;
};

} // namespace Spool
