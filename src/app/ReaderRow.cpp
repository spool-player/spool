#include "ReaderRow.h"

#include <QQuickItem>

namespace Spool {
void ReaderRow::componentComplete()
{
    auto *row = qobject_cast<QQuickItem *>(parent());
    if (!row)
        return;
    connect(this, &ReaderRow::positionChanged, this, &ReaderRow::order, Qt::QueuedConnection);
    connect(row, &QQuickItem::visibleChanged, this, &ReaderRow::update);
    // Include enclosing scrollers, e.g. a horizontal search lane in a vertical list.
    for (auto *item = row; item; item = item->parentItem()) {
        if (item == row || (item->parentItem() && item->parentItem()->clip())) {
            connect(item, &QQuickItem::xChanged, this, &ReaderRow::update);
            connect(item, &QQuickItem::yChanged, this, &ReaderRow::update);
        }
        if (item == row || item->clip()) {
            connect(item, &QQuickItem::widthChanged, this, &ReaderRow::update);
            connect(item, &QQuickItem::heightChanged, this, &ReaderRow::update);
        }
    }
    update();
    QMetaObject::invokeMethod(this, &ReaderRow::order, Qt::QueuedConnection);
}

void ReaderRow::update()
{
    auto *row = static_cast<QQuickItem *>(parent());
    bool exposed = row->isVisible() && !row->boundingRect().isEmpty();
    for (auto *item = row->parentItem(); exposed && item; item = item->parentItem()) {
        if (item->clip())
            exposed = item->boundingRect().intersects(row->mapRectToItem(item, row->boundingRect()));
    }
    if (m_inView != exposed) {
        m_inView = exposed;
        emit inViewChanged();
    }
}

void ReaderRow::order()
{
    auto *row = static_cast<QQuickItem *>(parent());
    if (!row->parentItem() || m_position < 0)
        return;
    QQuickItem *previous = nullptr;
    QQuickItem *next = nullptr;
    for (auto *sibling : row->parentItem()->childItems()) {
        if (sibling == row)
            continue;
        auto *other = sibling->findChild<ReaderRow *>(Qt::FindDirectChildrenOnly);
        if (!other || other->m_position < 0)
            continue;
        if (other->m_position > m_position) {
            next = sibling;
            break;
        }
        previous = sibling;
    }
    if (next)
        row->stackBefore(next);
    else if (previous)
        row->stackAfter(previous);
}
} // namespace Spool
