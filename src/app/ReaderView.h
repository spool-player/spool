#pragma once

#include <QObject>
#include <QPointer>
#include <QQuickItem>

namespace Spool {

// One per list. Only the accessibility tree has a different traversal order.
class ReaderView : public QObject {
    Q_OBJECT
    Q_PROPERTY(QQuickItem *content WRITE setContent READ content FINAL)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged FINAL)

public:
    explicit ReaderView(QObject *parent = nullptr);
    ~ReaderView() override;
    static void install();
    bool active() const;
    QQuickItem *content() const
    {
        return m_content;
    }
    void setContent(QQuickItem *content);

signals:
    void activeChanged();

private:
    QPointer<QQuickItem> m_content;
};
} // namespace Spool
