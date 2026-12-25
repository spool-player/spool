#pragma once

#include "../media/MediaTypes.h"

#include <QAbstractListModel>
#include <QStringList>
#include <QVariantList>

#include <functional>
#include <vector>

namespace Spool {

class LibraryListModel final : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    // Every library, hidden and Home-only included: whether the catalog has
    // loaded at all, which `count` cannot say when no library has a row.
    Q_PROPERTY(int catalogCount READ catalogCount NOTIFY catalogCountChanged)
    Q_PROPERTY(QVariantList hiddenLibraries READ hiddenLibraries NOTIFY hiddenLibrariesChanged)
    Q_PROPERTY(QStringList hiddenLibraryIds READ hiddenLibraryIds NOTIFY hiddenLibraryIdsChanged)

public:
    enum Roles {
        IdRole = Qt::UserRole + 1,
        NameRole,
        CollectionTypeRole,
        ItemRole,
        ImageTagRole,
    };

    explicit LibraryListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex& parent = {}) const override;
    int count() const;
    int catalogCount() const
    {
        return static_cast<int>(m_libraries.size());
    }
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QVariantMap get(int index) const;
    Q_INVOKABLE bool moveLibrary(int from, int to);
    Q_INVOKABLE bool hideLibrary(const QString& libraryId);
    Q_INVOKABLE bool showLibrary(const QString& libraryId);
    Q_INVOKABLE bool isHidden(const QString& libraryId) const;
    QVariantList hiddenLibraries() const;
    const QStringList& hiddenLibraryIds() const
    {
        return m_hiddenIds;
    }

    void setLibraries(const std::vector<LibraryItem>& libraries);
    void clear();
    void forgetLibraries(const std::function<bool(const QString&)>& owned);
    LibraryItem libraryAt(int index) const;
    LibraryItem libraryById(const QString& libraryId) const;
    // Full catalog, including hidden and Home-only libraries: refreshes must
    // not discard data, and Home rows and ID navigation resolve against it.
    const std::vector<LibraryItem>& libraries() const;

signals:
    void countChanged();
    void catalogCountChanged();
    void hiddenLibrariesChanged();
    void hiddenLibraryIdsChanged();

private:
    std::vector<LibraryItem> m_libraries;
    std::vector<size_t> m_visibleIndices;
    QStringList m_hiddenIds;
    void rebuildVisibleIndices();
    void saveOrder(bool moved = true) const;
    void setHidden(const QString& libraryId, bool hidden);
    void setHomeOnlyHidden(const QString& libraryId, bool hidden);
};

} // namespace Spool
