#pragma once

#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QQmlParserStatus>

class QAbstractItemModel;
class QQuickItemView;

namespace Spool {

// A ListView or GridView incubates rows entering its cache buffer
// asynchronously and keeps the pending row's index until it is created. Qt
// never adjusts that index when rows go: a reset to fewer rows makes the view
// cancel it at once on a model that no longer has the row, and a removal whose
// incubation had not started leaves it stale until the view next clears
// ("DelegateModel::cancel: index out range"). Declared inside the view, this
// cancels the pending row while it still exists, before rows at or ahead of it
// are removed or the model resets. The view refills its buffer afterwards.
class PendingRowGuard : public QObject, public QQmlParserStatus {
    Q_OBJECT
    Q_INTERFACES(QQmlParserStatus)

public:
    using QObject::QObject;
    void classBegin() override { }
    void componentComplete() override;

private:
    void watchModel();
    void cancelFrom(int first);

    QPointer<QQuickItemView> m_view;
    QMetaObject::Connection m_removing;
    QMetaObject::Connection m_resetting;
};

} // namespace Spool
