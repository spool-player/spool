#include "SceneQuery.h"

#include <QJSValue>
#include <QMetaProperty>
#include <QQmlEngine>
#include <QQmlIncubationController>
#include <QQuickItem>
#include <QQuickView>
#include <QSet>
#include <QVariantMap>

#include <algorithm>
#if QT_CONFIG(accessibility)
#include <QAccessible>
#endif

namespace Spool::SceneQuery {
namespace {
    constexpr int MaxItems = 8192;
    constexpr int LoaderLoading = 2; // QQuickLoader::Loading

    QVariant plain(const QVariant& value)
    {
        return value.metaType() == QMetaType::fromType<QJSValue>() ? value.value<QJSValue>().toVariant() : value;
    }

    QObject *object(const QVariant& value)
    {
        if (value.metaType() == QMetaType::fromType<QJSValue>())
            return value.value<QJSValue>().toQObject();
        return value.value<QObject *>();
    }

    // Media cards carry their model row as `item`: a MovieItem gadget from a
    // native model (its ID is `movieId` there), or an object from JS.
    QString modelId(const QQuickItem *item)
    {
        if (item->metaObject()->indexOfProperty("item") < 0)
            return {};
        const QVariant value = plain(item->property("item"));
        const QMetaObject *gadget
            = value.metaType().flags().testFlag(QMetaType::IsGadget) ? value.metaType().metaObject() : nullptr;
        const QVariantMap row = gadget ? QVariantMap() : value.toMap();
        for (const char *key : { "movieId", "id", "libraryId" }) {
            QString id;
            if (gadget) {
                const int index = gadget->indexOfProperty(key);
                if (index >= 0)
                    id = gadget->property(index).readOnGadget(value.constData()).toString();
            } else {
                id = row.value(QLatin1String(key)).toString();
            }
            if (!id.isEmpty())
                return id;
        }
        return {};
    }

    bool labelMatches(const QString& candidate, const Selector& selector)
    {
        return !candidate.isEmpty()
            && (selector.contains ? candidate.contains(selector.label) : candidate == selector.label);
    }

    // Echo mode other than TextInput.Normal (0): Password, PasswordEchoOnEdit
    // or NoEcho. A value that does not read as a number counts as secret.
    bool secret(const QQuickItem *item)
    {
        const QVariant mode = plain(item->property("echoMode"));
        bool number = false;
        return mode.isValid() && (mode.toInt(&number) != 0 || !number);
    }

    // `secretText` skips the `text` property: the label and accessible name
    // say what a field is for, `text` may be what was typed into it.
    bool hasLabel(QQuickItem *item, const Selector& selector, bool secretText)
    {
        for (const char *property : { "text", "label" }) {
            if (secretText && qstrcmp(property, "text") == 0)
                continue;
            const QVariant value = item->property(property);
            if (value.metaType() == QMetaType::fromType<QString>() && labelMatches(value.toString(), selector))
                return true;
        }
#if QT_CONFIG(accessibility)
        if (QAccessibleInterface *accessible = QAccessible::queryAccessibleInterface(item))
            return labelMatches(accessible->text(QAccessible::Name), selector);
#endif
        return false;
    }

    bool matches(QQuickItem *item, const Selector& selector, bool secretText)
    {
        return (selector.objectName.isEmpty() || item->objectName() == selector.objectName)
            && (selector.itemId.isEmpty() || modelId(item) == selector.itemId)
            && (selector.label.isEmpty() || hasLabel(item, selector, secretText));
    }

    bool shown(const QQuickItem *item)
    {
        if (!item->isVisible())
            return false;
        for (; item; item = item->parentItem()) {
            if (item->opacity() <= 0.01)
                return false;
        }
        return true;
    }

    QRectF unclipped(const QQuickItem *item, const QRectF& window)
    {
        QRectF rect = item->mapRectToScene(item->boundingRect());
        for (const QQuickItem *ancestor = item->parentItem(); ancestor; ancestor = ancestor->parentItem()) {
            if (ancestor->clip())
                rect = rect.intersected(ancestor->mapRectToScene(ancestor->boundingRect()));
        }
        return rect.intersected(window);
    }

    template <typename Visit> void walk(QQuickItem *root, Visit&& visit)
    {
        int remaining = MaxItems;
        const auto step = [&](auto&& self, QQuickItem *item, bool scoped) -> void {
            if (!item || --remaining < 0)
                return;
            scoped = visit(item, scoped);
            const auto children = item->childItems();
            for (QQuickItem *child : children)
                self(self, child, scoped);
        };
        step(step, root, false);
    }

    // A press stops at an item that accepts its button (MouseArea, Flickable,
    // text input) or at an enabled tap handler for it, whatever its gesture
    // policy. An item with pointer handlers accepts every button so that they
    // see it: there the handlers decide.
    bool takesPress(const QQuickItem *item, Qt::MouseButton button)
    {
        bool handlers = false;
        for (const QObject *child : item->children()) {
            if (!child->inherits("QQuickPointerHandler"))
                continue;
            handlers = true;
            if (child->inherits("QQuickTapHandler") && child->property("enabled").toBool()
                && (child->property("acceptedButtons").value<Qt::MouseButtons>() & button))
                return true;
        }
        // MouseArea's own `enabled` shadows Item's: a disabled area ignores the
        // press and lets it through.
        if (item->inherits("QQuickMouseArea"))
            return item->property("enabled").toBool()
                && (item->property("acceptedButtons").value<Qt::MouseButtons>() & button);
        return !handlers && (item->acceptedMouseButtons() & button);
    }

    // Visits in delivery order, topmost first: children by z (ties in
    // declaration order), the item itself above any child with negative z.
    QQuickItem *firstTaker(
        QQuickItem *item, QQuickItem *target, const QPointF& point, Qt::MouseButton button, int& remaining)
    {
        if (!item->isVisible() || !item->isEnabled() || --remaining < 0)
            return nullptr;
        if (item == target)
            return target;
        const bool inside = item->contains(item->mapFromScene(point));
        if (item->clip() && !inside)
            return nullptr;
        auto children = item->childItems();
        std::stable_sort(children.begin(), children.end(),
            [](const QQuickItem *left, const QQuickItem *right) { return left->z() < right->z(); });
        bool self = false;
        for (auto child = children.crbegin(); child != children.crend(); ++child) {
            if (!self && (*child)->z() < 0) {
                self = true;
                if (inside && takesPress(item, button))
                    return item;
            }
            if (QQuickItem *taker = firstTaker(*child, target, point, button, remaining))
                return taker;
        }
        return !self && inside && takesPress(item, button) ? item : nullptr;
    }

    // Items whose `text` may hold a secret: every secret input, everything
    // inside one (TextFieldRow's field shows its text once revealed, while the
    // row stays secret), and everything around one (a wrapper's `text` may
    // alias the input's, as TextFieldRow's does).
    QSet<const QQuickItem *> secretTextItems(QQuickItem *root)
    {
        QSet<const QQuickItem *> items;
        walk(root, [&items](QQuickItem *item, bool inside) {
            if (secret(item)) {
                for (const QQuickItem *at = item; at; at = at->parentItem())
                    items.insert(at);
                return true;
            }
            if (inside)
                items.insert(item);
            return inside;
        });
        return items;
    }
}

Selector Selector::fromJson(const QJsonObject& args)
{
    return { args.value(QStringLiteral("objectName")).toString(), args.value(QStringLiteral("itemId")).toString(),
        args.value(QStringLiteral("label")).toString(), args.value(QStringLiteral("within")).toString(),
        args.value(QStringLiteral("contains")).toBool() };
}

bool Selector::empty() const
{
    return objectName.isEmpty() && itemId.isEmpty() && label.isEmpty();
}

QList<Match> find(QQuickView *window, const Selector& selector)
{
    QList<Match> result;
    if (!window || !window->contentItem() || selector.empty())
        return result;
    const QRectF bounds(0, 0, window->width(), window->height());
    const QSet<const QQuickItem *> secretText
        = selector.label.isEmpty() ? QSet<const QQuickItem *>() : secretTextItems(window->contentItem());
    walk(window->contentItem(), [&](QQuickItem *item, bool scoped) {
        scoped = scoped || selector.within.isEmpty() || item->objectName() == selector.within;
        if (!scoped || !matches(item, selector, secretText.contains(item)))
            return scoped;
        for (const Match& outer : std::as_const(result)) {
            if (outer.item->isAncestorOf(item))
                return scoped;
        }
        result.append({ item, item->mapRectToScene(item->boundingRect()), unclipped(item, bounds), shown(item) });
        return scoped;
    });
    return result;
}

QJsonObject describe(const Match& match)
{
    QString type = QString::fromLatin1(match.item->metaObject()->className()).section(QStringLiteral("_QML"), 0, 0);
    const QPointF center = match.visible.center();
    return { { QStringLiteral("type"), type }, { QStringLiteral("objectName"), match.item->objectName() },
        { QStringLiteral("inView"), match.inView() }, { QStringLiteral("shown"), match.shown },
        { QStringLiteral("enabled"), match.item->isEnabled() }, { QStringLiteral("x"), match.bounds.x() },
        { QStringLiteral("y"), match.bounds.y() }, { QStringLiteral("width"), match.bounds.width() },
        { QStringLiteral("height"), match.bounds.height() }, { QStringLiteral("centerX"), center.x() },
        { QStringLiteral("centerY"), center.y() } };
}

QQuickItem *cover(QQuickView *window, QQuickItem *target, const QPointF& point, Qt::MouseButton button)
{
    if (!window || !window->contentItem() || !target)
        return nullptr;
    int remaining = MaxItems;
    QQuickItem *taker = firstTaker(window->contentItem(), target, point, button, remaining);
    if (!taker || taker == target)
        return nullptr;
    // Dialogs and menus mount their scrims in a subtree of their own; a tap
    // layer is a direct child of a container the control sits in. A scrim
    // declared as the control's own sibling would pass as a tap layer: none
    // does, and automation then reports the click as before.
    QQuickItem *layer = taker->parentItem();
    return layer && layer != window->contentItem() && layer->isAncestorOf(target) ? nullptr : taker;
}

QString coverName(const QQuickItem *item)
{
    const auto type = [](const QObject *object) {
        return QString::fromLatin1(object->metaObject()->className()).section(QStringLiteral("_QML"), 0, 0);
    };
    QString name = type(item);
    if (!item->objectName().isEmpty())
        name += QStringLiteral(" \"%1\"").arg(item->objectName());
    for (const QQuickItem *owner = item->parentItem(); owner; owner = owner->parentItem()) {
        if (QByteArrayView(owner->metaObject()->className()).contains("_QML"))
            return QStringLiteral("%1 in %2").arg(name, type(owner));
    }
    return name;
}

QJsonArray pendingWork(QQuickView *window)
{
    QJsonArray pending;
    QQuickItem *root = window ? window->rootObject() : nullptr;
    if (!root)
        return { QStringLiteral("no-scene") };
    if (auto *routes = root->findChild<QQuickItem *>(QStringLiteral("shellRouteStack"))) {
        if (!routes->property("ready").toBool())
            pending.append(QStringLiteral("route-startup"));
        if (object(routes->property("pendingLoader")))
            pending.append(QStringLiteral("route-loading"));
        // RouteStack holds a transition open until its page reports
        // contentReady, or its watchdog gives up on a page that never will.
        // Follow the same rule: a page's readiness counts only while its
        // transition is open, so a stuck flag cannot hang automation.
        if (plain(routes->property("uiTransitionToken")).toDouble() != 0) {
            pending.append(QStringLiteral("route-transition"));
            QObject *page = object(routes->property("activeItem"));
            const QVariant ready = page ? page->property("contentReady") : QVariant();
            if (ready.isValid() && !ready.toBool())
                pending.append(QStringLiteral("page-content"));
        }
    }
    QQmlEngine *engine = window->engine();
    QQmlIncubationController *incubation = engine ? engine->incubationController() : nullptr;
    if (incubation && incubation->incubatingObjectCount() > 0)
        pending.append(QStringLiteral("incubating:%1").arg(incubation->incubatingObjectCount()));
    int loaders = 0;
    walk(root, [&loaders](QQuickItem *item, bool) {
        if (item->inherits("QQuickLoader") && item->property("status").toInt() == LoaderLoading)
            ++loaders;
        return false;
    });
    if (loaders > 0)
        pending.append(QStringLiteral("loaders:%1").arg(loaders));
    return pending;
}

QJsonArray awaitedInput(QQuickView *window)
{
    QJsonArray awaiting;
    QQuickItem *root = window ? window->rootObject() : nullptr;
    QObject *shell = root ? root->findChild<QObject *>(QStringLiteral("appShell")) : nullptr;
    if (!shell)
        return awaiting;
    if (object(shell->property("providerOverlay")))
        awaiting.append(QStringLiteral("provider-screen"));
    if (shell->property("networkConsentPending").toBool())
        awaiting.append(QStringLiteral("network-consent"));
    if (shell->property("tlsTrustPending").toBool())
        awaiting.append(QStringLiteral("tls-trust"));
    return awaiting;
}

}
