#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <qnamespace.h>

class QQuickItem;
class QQuickView;

namespace Spool::SceneQuery {

// Finds controls in the live scene by a stable identity instead of pixels:
// an objectName, the scoped model ID a media card shows, or an exact label
// (accessible name, or a control's text/label property). Automation only.
// The text of a secret input (an echoMode other than TextInput.Normal) is
// never matched, nor that of anything wrapping or inside one: such controls
// answer to their objectName, label property or accessible name.
struct Selector {
    QString objectName;
    QString itemId;
    QString label;
    QString within;
    bool contains = false;

    static Selector fromJson(const QJsonObject& args);
    bool empty() const;
};

struct Match {
    QQuickItem *item = nullptr;
    QRectF bounds; // scene coordinates
    QRectF visible; // the part not clipped away by a view or the window
    bool shown = false; // visible and not fully transparent
    bool inView() const
    {
        return shown && visible.width() >= 1 && visible.height() >= 1;
    }
};

// Outermost matches only: a button and its own caption are one control.
QList<Match> find(QQuickView *window, const Selector& selector);
QJsonObject describe(const Match& match);

// What would take a press of `button` at `point` (scene coordinates) from
// `target`, following Qt Quick's delivery order: a dialog's scrim, a menu's
// backdrop. Null when the press reaches the control, or reaches a layer laid
// over the control's own container to route its taps (MediaRow's pointer
// area, GridPointerArea), which hands the press on to the control.
QQuickItem *cover(QQuickView *window, QQuickItem *target, const QPointF& point, Qt::MouseButton button);
// A covering item's name for a person: the QML component it belongs to.
QString coverName(const QQuickItem *item);

// What is still settling: route loaders and transitions (with the page
// readiness that holds one open), incubating components and asynchronous
// Loaders. Empty means idle.
QJsonArray pendingWork(QQuickView *window);
// Shell prompts waiting for a person: a provider screen over the page, a
// connection consent or a TLS trust question.
QJsonArray awaitedInput(QQuickView *window);

}
