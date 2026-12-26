#pragma once

#include <QObject>
#include <QQmlParserStatus>

namespace Spool {

// A view can keep delegates outside its viewport or reuse them out of order.
// Qt Quick walks visual siblings in stacking order, regardless of model index.
class ReaderRow : public QObject, public QQmlParserStatus {
    Q_OBJECT
    Q_INTERFACES(QQmlParserStatus)
    Q_PROPERTY(int position MEMBER m_position NOTIFY positionChanged REQUIRED)
    Q_PROPERTY(bool inView READ inView NOTIFY inViewChanged)

public:
    using QObject::QObject;
    void classBegin() override { }
    void componentComplete() override;
    bool inView() const
    {
        return m_inView;
    }

signals:
    void positionChanged();
    void inViewChanged();

private:
    void update();
    void order();
    int m_position = -1;
    bool m_inView = false;
};
} // namespace Spool
