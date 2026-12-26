#include "ReaderView.h"

#include <QAccessible>
#include <QCoreApplication>
#include <QtQuick/private/qaccessiblequickitem_p.h>
#include <QtQuick/private/qquickaccessibleattached_p.h>
#include <QtQuick/private/qquickflickable_p.h>
#include <algorithm>

namespace Spool {
namespace {
    // A row can move in a nested scroller without changing its own position.
    // Only the reader asks for this snapshot. No geometry listeners, and no
    // changes to sibling stacking, focus or hit testing.
    class ListInterface final : public QAccessibleQuickItem {
    public:
        using QAccessibleQuickItem::QAccessibleQuickItem;

        int childCount() const override
        {
            return rows().size();
        }
        QAccessibleInterface *child(int index) const override
        {
            auto *row = rows().value(index);
            return row ? QAccessible::queryAccessibleInterface(row) : nullptr;
        }
        int indexOfChild(const QAccessibleInterface *iface) const override
        {
            return iface ? rows().indexOf(qobject_cast<QQuickItem *>(iface->object())) : -1;
        }

        // Rows out of view are not in the tree, so a reader needs a way on from
        // the last one. Android turns these actions into its scroll gestures.
        QStringList actionNames() const override
        {
            auto names = QAccessibleQuickItem::actionNames();
            if (scroll(1, false))
                names << increaseAction();
            if (scroll(-1, false))
                names << decreaseAction();
            return names;
        }
        void doAction(const QString& action) override
        {
            if (action == increaseAction() || action == decreaseAction())
                scroll(action == increaseAction() ? 1 : -1, true);
            else
                QAccessibleQuickItem::doAction(action);
        }

    private:
        // Whether the list can go further that way, and by a page if it should.
        // A little of the last page stays, so no row is passed over.
        bool scroll(int direction, bool move) const
        {
            auto *parent = item()->parentItem();
            while (parent && !qobject_cast<QQuickFlickable *>(parent))
                parent = parent->parentItem();
            auto *view = qobject_cast<QQuickFlickable *>(parent);
            if (!view)
                return false;
            const auto target = [direction](qreal at, qreal start, qreal length, qreal page) {
                return qBound(start, at + direction * page * 0.9, qMax(start, start + length - page));
            };
            const qreal y = target(view->contentY(), view->originY() - view->topMargin(),
                view->contentHeight() + view->topMargin() + view->bottomMargin(), view->height());
            const qreal x = target(view->contentX(), view->originX() - view->leftMargin(),
                view->contentWidth() + view->leftMargin() + view->rightMargin(), view->width());
            const bool vertical = view->contentHeight() > view->height();
            if (qAbs(vertical ? y - view->contentY() : x - view->contentX()) < 1)
                return false;
            if (move && vertical)
                view->setContentY(y);
            else if (move)
                view->setContentX(x);
            return true;
        }
        QList<QQuickItem *> rows() const;
    };

    QAccessibleInterface *listFactory(const QString& key, QObject *object)
    {
        if (key == "QQuickItem" && object->property("_spoolReaderList").toBool())
            return new ListInterface(static_cast<QQuickItem *>(object));
        return nullptr;
    }

    // Never deleted: Android's own thread may be in here while Spool ends.
    class Activation final : public QObject, public QAccessible::ActivationObserver {
    public:
        Activation()
        {
            // In this order, a switch in between is not missed.
            QAccessible::installActivationObserver(this);
            active = QAccessible::isActive();
            QAccessible::installFactory(listFactory);
        }
        // Android calls this on its own thread, the views belong to Spool's.
        void accessibilityActiveChanged(bool enabled) override
        {
            QMetaObject::invokeMethod(this, [this, enabled] { apply(enabled); }, Qt::QueuedConnection);
        }
        void apply(bool enabled)
        {
            if (active == enabled)
                return;
            active = enabled;
            const auto snapshot = views;
            for (auto *view : snapshot) {
                if (views.contains(view))
                    emit view->activeChanged();
            }
        }
        bool active = false;
        QSet<ReaderView *> views;
    };
    Activation *activation = nullptr;

    QList<QQuickItem *> ListInterface::rows() const
    {
        struct Row {
            QQuickItem *item;
            QRectF bounds;
        };
        QList<Row> visible;
        const auto children = childItems();
        for (auto *row : children) {
            const auto bounds = row->boundingRect();
            if (!row->isVisible() || bounds.isEmpty())
                continue;
            bool clipped = false;
            for (auto *ancestor = row->parentItem(); ancestor; ancestor = ancestor->parentItem()) {
                if (ancestor->clip() && !ancestor->boundingRect().intersects(row->mapRectToItem(ancestor, bounds))) {
                    clipped = true;
                    break;
                }
            }
            if (!clipped)
                visible.append({ row, row->mapRectToItem(item(), bounds) });
        }
        // Group lines separately: overlap isn't a transitive sort predicate.
        std::stable_sort(visible.begin(), visible.end(),
            [](const Row& a, const Row& b) { return a.bounds.center().y() < b.bounds.center().y(); });
        QList<QQuickItem *> result;
        for (auto first = visible.begin(); first != visible.end();) {
            auto last = first + 1;
            while (last != visible.end() && last->bounds.center().y() < first->bounds.bottom()
                && first->bounds.center().y() > last->bounds.top())
                ++last;
            std::stable_sort(first, last, [](const Row& a, const Row& b) { return a.bounds.left() < b.bounds.left(); });
            for (; first != last; ++first)
                result.append(first->item);
        }
        return result;
    }
}

void ReaderView::install()
{
    if (!activation)
        activation = new Activation;
    qmlRegisterType<ReaderView>("Spool", 1, 0, "ReaderView");
}

ReaderView::ReaderView(QObject *parent)
    : QObject(parent)
{
    activation->views.insert(this);
}

ReaderView::~ReaderView()
{
    activation->views.remove(this);
}

bool ReaderView::active() const
{
    return activation->active;
}

void ReaderView::setContent(QQuickItem *content)
{
    m_content = content;
    if (!content)
        return;
    content->setProperty("_spoolReaderList", true);
    auto *attached = qmlAttachedPropertiesObject<QQuickAccessibleAttached>(content);
    attached->setProperty("role", QAccessible::List);
}
} // namespace Spool
