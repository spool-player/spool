#include "PendingRowGuard.h"

#include <QAbstractItemModel>
#include <QtQmlModels/private/qqmlobjectmodel_p.h>
#include <QtQuick/private/qquickitemview_p_p.h>

namespace Spool {

void PendingRowGuard::componentComplete()
{
    m_view = qobject_cast<QQuickItemView *>(parent());
    if (!m_view) {
        qWarning("PendingRowGuard must be declared inside a ListView or GridView");
        return;
    }
    connect(m_view, &QQuickItemView::modelChanged, this, &PendingRowGuard::watchModel);
    watchModel();
}

void PendingRowGuard::watchModel()
{
    disconnect(m_removing);
    disconnect(m_resetting);
    auto *model = qobject_cast<QAbstractItemModel *>(m_view->model().value<QObject *>());
    if (!model)
        return;
    // The view's delegate model still has the rows while these are emitted.
    m_removing
        = connect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this, [this](const QModelIndex& parent, int first) {
              if (!parent.isValid())
                  cancelFrom(first);
          });
    m_resetting = connect(model, &QAbstractItemModel::modelAboutToBeReset, this, [this] { cancelFrom(0); });
}

void PendingRowGuard::cancelFrom(int first)
{
    if (!m_view)
        return;
    // This is what the view's own clear() does with its pending row.
    auto *view = QQuickItemViewPrivate::get(m_view);
    if (view->requestedIndex < first || !view->model)
        return;
    view->model->cancel(view->requestedIndex);
    view->requestedIndex = -1;
}

} // namespace Spool
