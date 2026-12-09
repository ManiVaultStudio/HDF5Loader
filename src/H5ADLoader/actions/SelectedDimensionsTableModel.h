#pragma once

#include <QAbstractTableModel>

#include <cstdint>
#include <vector>

/** @brief Table model for the committed H5AD dimensions that will be imported. */
class SelectedDimensionsTableModel final : public QAbstractTableModel
{
public:
    explicit SelectedDimensionsTableModel(QObject* parent = nullptr);

    /** Replaces the dimension catalog and current committed source-column indices. */
    void setDimensions(std::uint32_t dimensionCount, const std::vector<QString>& dimensionNames, const std::vector<std::int32_t>& selectedDimensions);

    /** Returns committed source-column indices in original matrix order. */
    std::vector<std::int32_t> dimensions() const;

    /** Adds valid source-column indices that are not already committed. */
    void addDimensions(const std::vector<std::int32_t>& dimensions);

    /** Removes the specified source-column indices. */
    void removeDimensions(const std::vector<std::int32_t>& dimensions);

    /** Returns and clears the changed flag. */
    bool takeChanged();

    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;

private:
    struct Row
    {
        std::int32_t sourceIndex = -1;
        QString name;
    };

    std::vector<Row> _rows;
    std::vector<QString> _names;
    bool _changed = false;
};
