#include "ReaderView.h"

#include <QAccessible>
#include <QCoreApplication>
#include <QtQuick/private/qaccessiblequickitem_p.h>
#include <QtQuick/private/qquickaccessibleattached_p.h>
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

    private:
        QList<QQuickItem *> rows() const;
    };

    QAccessibleInterface *listFactory(const QString& key, QObject *object)
    {
        if (key == "QQuickItem" && object->property("_spoolReaderList").toBool())
            return new ListInterface(static_cast<QQuickItem *>(object));
        return nullptr;
    }

    class Activation final : public QObject, public QAccessible::ActivationObserver {
    public:
        Activation()
            : QObject(qApp)
            , active(QAccessible::isActive())
        {
            QAccessible::installActivationObserver(this);
            QAccessible::installFactory(listFactory);
        }
        ~Activation() override
        {
            QAccessible::removeFactory(listFactory);
            QAccessible::removeActivationObserver(this);
        }
        void accessibilityActiveChanged(bool enabled) override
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
        bool active;
        QSet<ReaderView *> views;
    };
    QPointer<Activation> activation;

    QList<QQuickItem *> ListInterface::rows() const
    {
        if (!activation || !activation->active)
            return {};
        auto result = childItems();
        result.removeIf([](QQuickItem *row) {
            if (!row->isVisible() || row->boundingRect().isEmpty())
                return true;
            for (auto *ancestor = row->parentItem(); ancestor; ancestor = ancestor->parentItem()) {
                if (ancestor->clip()
                    && !ancestor->boundingRect().intersects(row->mapRectToItem(ancestor, row->boundingRect())))
                    return true;
            }
            return false;
        });
        std::stable_sort(result.begin(), result.end(), [this](QQuickItem *a, QQuickItem *b) {
            const QPointF left = a->mapToItem(item(), QPointF {});
            const QPointF right = b->mapToItem(item(), QPointF {});
            return left.y() == right.y() ? left.x() < right.x() : left.y() < right.y();
        });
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
    if (activation)
        activation->views.remove(this);
}

bool ReaderView::active() const
{
    return activation && activation->active;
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
