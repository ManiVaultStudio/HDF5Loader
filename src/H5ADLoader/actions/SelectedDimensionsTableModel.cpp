#include "SelectedDimensionsTableModel.h"

#include <algorithm>
#include <unordered_set>

SelectedDimensionsTableModel::SelectedDimensionsTableModel(QObject* parent) :
    QAbstractTableModel(parent)
{
}

void SelectedDimensionsTableModel::setDimensions(const std::uint32_t dimensionCount, const std::vector<QString>& dimensionNames, const std::vector<std::int32_t>& selectedDimensions)
{
    _names.clear();
    _names.reserve(dimensionCount);
    for (std::uint32_t index = 0; index < dimensionCount; ++index)
        _names.push_back(index < dimensionNames.size() ? dimensionNames[index] : QStringLiteral("Dimension %1").arg(index));

    const std::unordered_set<std::int32_t> included(selectedDimensions.cbegin(), selectedDimensions.cend());
    beginResetModel();
    _rows.clear();
    _rows.reserve(selectedDimensions.size());
    for (std::uint32_t index = 0; index < dimensionCount; ++index)
    {
        const auto sourceIndex = static_cast<std::int32_t>(index);
        if (included.count(sourceIndex) != 0)
            _rows.push_back({ sourceIndex, _names[index] });
    }
    endResetModel();
    _changed = false;
}

std::vector<std::int32_t> SelectedDimensionsTableModel::dimensions() const
{
    std::vector<std::int32_t> dimensions;
    dimensions.reserve(_rows.size());
    for (const auto& row : _rows)
        dimensions.push_back(row.sourceIndex);
    return dimensions;
}

void SelectedDimensionsTableModel::addDimensions(const std::vector<std::int32_t>& dimensions)
{
    for (const auto sourceIndex : dimensions)
    {
        if (sourceIndex < 0 || static_cast<std::size_t>(sourceIndex) >= _names.size())
            continue;
        const auto existing = std::lower_bound(_rows.begin(), _rows.end(), sourceIndex, [](const Row& row, const std::int32_t index) {
            return row.sourceIndex < index;
        });
        if (existing != _rows.end() && existing->sourceIndex == sourceIndex)
            continue;
        const auto row = static_cast<int>(std::distance(_rows.begin(), existing));
        beginInsertRows({}, row, row);
        _rows.insert(existing, { sourceIndex, _names[static_cast<std::size_t>(sourceIndex)] });
        endInsertRows();
        _changed = true;
    }
}

void SelectedDimensionsTableModel::removeDimensions(const std::vector<std::int32_t>& dimensions)
{
    const std::unordered_set<std::int32_t> removed(dimensions.cbegin(), dimensions.cend());
    for (int row = static_cast<int>(_rows.size()) - 1; row >= 0; --row)
        if (removed.count(_rows[static_cast<std::size_t>(row)].sourceIndex) != 0)
        {
            beginRemoveRows({}, row, row);
            _rows.erase(_rows.begin() + row);
            endRemoveRows();
            _changed = true;
        }
}

bool SelectedDimensionsTableModel::takeChanged()
{
    const auto changed = _changed;
    _changed = false;
    return changed;
}

int SelectedDimensionsTableModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : static_cast<int>(_rows.size()); }
int SelectedDimensionsTableModel::columnCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : 2; }

QVariant SelectedDimensionsTableModel::data(const QModelIndex& index, const int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<std::size_t>(index.row()) >= _rows.size() || role != Qt::DisplayRole)
        return {};
    const auto& row = _rows[static_cast<std::size_t>(index.row())];
    return index.column() == 0 ? QVariant(row.sourceIndex) : QVariant(row.name);
}

QVariant SelectedDimensionsTableModel::headerData(const int section, const Qt::Orientation orientation, const int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    return section == 0 ? QVariant(tr("ID")) : QVariant(tr("Dimension"));
}

Qt::ItemFlags SelectedDimensionsTableModel::flags(const QModelIndex& index) const
{
    return index.isValid() ? QAbstractTableModel::flags(index) : Qt::NoItemFlags;
}
