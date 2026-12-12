#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QRectF>
#include <QString>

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

// What is still settling: route loaders and transitions (with the page
// readiness that holds one open), incubating components and asynchronous
// Loaders. Empty means idle.
QJsonArray pendingWork(QQuickView *window);

}
