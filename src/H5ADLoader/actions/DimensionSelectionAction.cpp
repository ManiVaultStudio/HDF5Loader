#include "DimensionSelectionAction.h"

#include <actions/WidgetActionWidget.h>

#include <QAbstractTableModel>
#include <QAction>
#include <QMenu>
#include <QHeaderView>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QSizePolicy>
#include <QTableView>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

class H5ADDimensionTableModel final : public QAbstractTableModel
{
public:
    struct Row
    {
        std::int32_t sourceIndex = -1;
        QString name;
        bool selected = true;
        H5ADDimensionStatistics statistics;
    };

    explicit H5ADDimensionTableModel(QObject* parent = nullptr) : QAbstractTableModel(parent) {}

    void setDimensions(const std::uint32_t dimensionCount, const std::vector<QString>& names, const std::vector<std::int32_t>& selectedDimensions)
    {
        const std::unordered_set<std::int32_t> selected(selectedDimensions.cbegin(), selectedDimensions.cend());
        beginResetModel();
        _rows.clear();
        _rows.reserve(dimensionCount);
        for (std::uint32_t index = 0; index < dimensionCount; ++index)
        {
            const auto sourceIndex = static_cast<std::int32_t>(index);
            const auto hasStoredSelection = !selectedDimensions.empty();
            const auto name = index < names.size() ? names[index] : QStringLiteral("Dimension %1").arg(index);
            _rows.push_back({ sourceIndex, name, !hasStoredSelection || selected.count(sourceIndex) != 0, {} });
        }
        endResetModel();
    }

    std::vector<std::int32_t> selectedDimensions() const
    {
        std::vector<std::int32_t> selected;
        selected.reserve(_rows.size());
        for (const auto& row : _rows)
            if (row.selected)
                selected.push_back(row.sourceIndex);
        return selected;
    }

    void selectDimensions(const std::vector<std::int32_t>& selectedDimensions)
    {
        const std::unordered_set<std::int32_t> selected(selectedDimensions.cbegin(), selectedDimensions.cend());
        bool changed = false;
        for (auto& row : _rows)
        {
            const auto selectedNow = selected.count(row.sourceIndex) != 0;
            changed = changed || row.selected != selectedNow;
            row.selected = selectedNow;
        }
        if (changed && !_rows.empty())
            emit dataChanged(index(0, 0), index(static_cast<int>(_rows.size() - 1), 0), { Qt::CheckStateRole });
    }

    void setStatistics(const std::vector<H5ADDimensionStatistics>& statistics)
    {
        const auto count = std::min(_rows.size(), statistics.size());
        for (std::size_t row = 0; row < count; ++row)
            _rows[row].statistics = statistics[row];
        if (count > 0)
        {
            emit dataChanged(index(0, 3), index(static_cast<int>(count - 1), 8), { Qt::DisplayRole, Qt::UserRole + 1 });
            emit headerDataChanged(Qt::Horizontal, 3, 8);
        }
    }

    std::vector<double> distinctStandardDeviations() const
    {
        std::vector<double> values;
        values.reserve(_rows.size());
        for (const auto& row : _rows)
            if (row.statistics.available && row.statistics.finiteValueCount > 0 && !std::isnan(row.statistics.standardDeviation))
                values.push_back(row.statistics.standardDeviation);
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
        return values;
    }

    std::vector<H5ADDimensionStatistics> statistics() const
    {
        std::vector<H5ADDimensionStatistics> statistics;
        statistics.reserve(_rows.size());
        for (const auto& row : _rows)
            statistics.push_back(row.statistics);
        return statistics;
    }

    int rowCount(const QModelIndex& parent = {}) const override
    {
        return parent.isValid() ? 0 : static_cast<int>(_rows.size());
    }

    int columnCount(const QModelIndex& parent = {}) const override
    {
        return parent.isValid() ? 0 : 9;
    }

    QVariant data(const QModelIndex& index, const int role = Qt::DisplayRole) const override
    {
        if (!index.isValid() || index.row() < 0 || static_cast<std::size_t>(index.row()) >= _rows.size())
            return {};

        const auto& row = _rows[static_cast<std::size_t>(index.row())];
        if (role == Qt::CheckStateRole && index.column() == 0)
            return row.selected ? Qt::Checked : Qt::Unchecked;
        if (role == Qt::DisplayRole)
        {
            if (index.column() == 1)
                return row.sourceIndex;
            if (index.column() == 2)
                return row.name;
            if (index.column() >= 3)
            {
                if (!row.statistics.available)
                    return QStringLiteral("—");
                if (index.column() != 5 && index.column() != 8 && row.statistics.finiteValueCount == 0)
                    return QStringLiteral("—");
                QString value;
                switch (index.column())
                {
                    case 3: value = QString::number(row.statistics.mean, 'g', 6); break;
                    case 4: value = QString::number(row.statistics.standardDeviation, 'g', 6); break;
                    case 5: value = QStringLiteral("%1%").arg(row.statistics.zeroFraction * 100.0, 0, 'f', 1); break;
                    case 6: value = QString::number(row.statistics.minimum, 'g', 6); break;
                    case 7: value = QString::number(row.statistics.maximum, 'g', 6); break;
                    case 8: value = QString::number(row.statistics.nanCount); break;
                }
                if (!row.statistics.exact)
                    value.prepend(QLatin1Char('~'));
                return value;
            }
        }
        if (role == Qt::UserRole + 1)
        {
            if (!row.statistics.available)
                return {};
            if (index.column() >= 3 && index.column() != 5 && index.column() != 8 && row.statistics.finiteValueCount == 0)
                return {};
            switch (index.column())
            {
                case 1: return row.sourceIndex;
                case 2: return row.name;
                case 3: return row.statistics.mean;
                case 4: return row.statistics.standardDeviation;
                case 5: return row.statistics.zeroFraction;
                case 6: return row.statistics.minimum;
                case 7: return row.statistics.maximum;
                case 8: return QVariant::fromValue<qulonglong>(row.statistics.nanCount);
                default: return {};
            }
        }
        if (role == Qt::TextAlignmentRole && index.column() >= 1 && index.column() != 2)
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        return {};
    }

    QVariant headerData(const int section, const Qt::Orientation orientation, const int role = Qt::DisplayRole) const override
    {
        if (orientation != Qt::Horizontal)
            return {};
        if (role == Qt::ToolTipRole)
        {
            switch (section)
            {
                case 0: return tr("Include dimension in the imported dataset.");
                case 3: return tr("Mean across finite matrix values in this dimension. Values prefixed with ~ are estimates from a bounded sample.");
                case 4: return tr("Population standard deviation across finite matrix values. Values prefixed with ~ are estimates from a bounded sample.");
                case 5: return tr("Percentage of observations whose value is zero; implicit sparse zeros are included. Values prefixed with ~ are estimates from a bounded sample.");
                case 6: return tr("Minimum finite matrix value. Values prefixed with ~ are estimates from a bounded sample.");
                case 7: return tr("Maximum finite matrix value. Values prefixed with ~ are estimates from a bounded sample.");
                case 8: return tr("Number of NaN values. Infinite values are not counted as NaN. Values prefixed with ~ are estimates from a bounded sample.");
                default: return {};
            }
        }
        if (role != Qt::DisplayRole)
            return {};
        switch (section)
        {
            case 0: return QString();
            case 1: return tr("ID");
            case 2: return tr("Dimension");
            case 3: return tr("Mean");
            case 4: return tr("Std. dev.");
            case 5: return tr("Zero %");
            case 6: return tr("Min");
            case 7: return tr("Max");
            case 8: return tr("NaN");
        }
        return {};
    }

    Qt::ItemFlags flags(const QModelIndex& index) const override
    {
        auto itemFlags = QAbstractTableModel::flags(index);
        if (index.isValid() && index.column() == 0)
            itemFlags |= Qt::ItemIsUserCheckable;
        return itemFlags;
    }

    bool setData(const QModelIndex& index, const QVariant& value, const int role = Qt::EditRole) override
    {
        if (role != Qt::CheckStateRole || !index.isValid() || index.column() != 0 || index.row() < 0 || static_cast<std::size_t>(index.row()) >= _rows.size())
            return false;
        auto& row = _rows[static_cast<std::size_t>(index.row())];
        const auto selected = value.toInt() == Qt::Checked;
        if (row.selected == selected)
            return true;
        row.selected = selected;
        emit dataChanged(index, index, { Qt::CheckStateRole });
        return true;
    }

private:
    std::vector<Row> _rows;
};

class H5ADDimensionFilterProxyModel final : public QSortFilterProxyModel
{
public:
    explicit H5ADDimensionFilterProxyModel(QObject* parent = nullptr) : QSortFilterProxyModel(parent) {}

    void setMinimumStandardDeviation(const double minimumStandardDeviation)
    {
        if (_minimumStandardDeviation == minimumStandardDeviation)
            return;
        beginFilterChange();
        _minimumStandardDeviation = minimumStandardDeviation;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
    }

    void setDimensionSearchText(const QString& text)
    {
        const auto searchText = text.trimmed();
        if (_dimensionSearchText == searchText)
            return;
        beginFilterChange();
        _dimensionSearchText = searchText;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
    }

    void setExclusionList(const QStringList& dimensionNames)
    {
        if (_exclusionNames == dimensionNames)
            return;
        beginFilterChange();
        _exclusionNames = dimensionNames;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
    }

    void setApplyExclusionList(const bool applyExclusionList)
    {
        if (_applyExclusionList == applyExclusionList)
            return;
        beginFilterChange();
        _applyExclusionList = applyExclusionList;
        endFilterChange(QSortFilterProxyModel::Direction::Rows);
    }

    bool acceptsSourceRow(const int sourceRow) const
    {
        return filterAcceptsRow(sourceRow, {});
    }

protected:
    bool filterAcceptsRow(const int sourceRow, const QModelIndex& sourceParent) const override
    {
        if (_minimumStandardDeviation != -std::numeric_limits<double>::infinity())
        {
            const auto standardDeviationIndex = sourceModel()->index(sourceRow, 4, sourceParent);
            const auto standardDeviation = standardDeviationIndex.data(Qt::UserRole + 1);
            if (!standardDeviation.isValid() || standardDeviation.toDouble() < _minimumStandardDeviation)
                return false;
        }

        const auto id = sourceModel()->index(sourceRow, 1, sourceParent).data(Qt::DisplayRole).toString();
        const auto name = sourceModel()->index(sourceRow, 2, sourceParent).data(Qt::DisplayRole).toString();
        if (_applyExclusionList && _exclusionNames.contains(name))
            return false;
        if (_dimensionSearchText.isEmpty())
            return true;
        return id.contains(_dimensionSearchText, Qt::CaseInsensitive) || name.contains(_dimensionSearchText, Qt::CaseInsensitive);
    }

private:
    double _minimumStandardDeviation = -std::numeric_limits<double>::infinity();
    QString _dimensionSearchText;
    QStringList _exclusionNames;
    bool _applyExclusionList = false;
};

DimensionSelectionAction::DimensionSelectionAction(QObject* parent) :
    mv::gui::WidgetAction(parent, "Available dimensions"),
    _model(std::make_unique<H5ADDimensionTableModel>())
{
    connect(_model.get(), &QAbstractItemModel::dataChanged, this, [this](const QModelIndex& topLeft, const QModelIndex& bottomRight, const QList<int>&) {
        if (topLeft.column() == 0 && bottomRight.column() == 0)
            emit selectedDimensionsChanged();
    });
}

DimensionSelectionAction::~DimensionSelectionAction() = default;

void DimensionSelectionAction::setDimensions(const std::uint32_t dimensionCount, const std::vector<QString>& dimensionNames, const std::vector<std::int32_t>& selectedDimensions)
{
    _model->setDimensions(dimensionCount, dimensionNames, selectedDimensions);
}

std::vector<std::int32_t> DimensionSelectionAction::selectedDimensions() const
{
    return _model->selectedDimensions();
}

void DimensionSelectionAction::setStatistics(const std::vector<H5ADDimensionStatistics>& statistics)
{
    _model->setStatistics(statistics);
    emit statisticsChanged();
}

std::vector<H5ADDimensionStatistics> DimensionSelectionAction::statistics() const
{
    return _model->statistics();
}

std::vector<double> DimensionSelectionAction::distinctStandardDeviations() const
{
	return _model->distinctStandardDeviations();
}

void DimensionSelectionAction::setMinimumStandardDeviation(const double minimumStandardDeviation)
{
	_minimumStandardDeviation = minimumStandardDeviation;
	for (auto iterator = _filterModels.begin(); iterator != _filterModels.end();)
	{
		if (auto* filterModel = dynamic_cast<H5ADDimensionFilterProxyModel*>(iterator->data()))
		{
			filterModel->setMinimumStandardDeviation(minimumStandardDeviation);
			++iterator;
		}
		else
			iterator = _filterModels.erase(iterator);
	}
}

void DimensionSelectionAction::setExclusionList(const QStringList& dimensionNames)
{
	_exclusionList = dimensionNames;
    for (auto iterator = _filterModels.begin(); iterator != _filterModels.end();)
    {
        if (auto* filterModel = dynamic_cast<H5ADDimensionFilterProxyModel*>(iterator->data()))
        {
            filterModel->setExclusionList(dimensionNames);
            ++iterator;
        }
        else
            iterator = _filterModels.erase(iterator);
    }
}

void DimensionSelectionAction::setApplyExclusionList(const bool applyExclusionList)
{
	_applyExclusionList = applyExclusionList;
    for (auto iterator = _filterModels.begin(); iterator != _filterModels.end();)
    {
        if (auto* filterModel = dynamic_cast<H5ADDimensionFilterProxyModel*>(iterator->data()))
        {
            filterModel->setApplyExclusionList(applyExclusionList);
            ++iterator;
        }
        else
            iterator = _filterModels.erase(iterator);
    }
}

void DimensionSelectionAction::selectDimensionsBasedOnVisibility(const bool selectVisible)
{
    std::vector<std::int32_t> selectedDimensions;
    const auto rowCount = _model->rowCount();
    selectedDimensions.reserve(static_cast<std::size_t>(rowCount));
    for (int row = 0; row < rowCount; ++row)
    {
        bool visible = false;
        for (auto iterator = _filterModels.begin(); iterator != _filterModels.end();)
        {
            if (auto* filterModel = dynamic_cast<H5ADDimensionFilterProxyModel*>(iterator->data()))
            {
                visible = filterModel->acceptsSourceRow(row);
                ++iterator;
                break;
            }
            else
                iterator = _filterModels.erase(iterator);
        }
        if (visible == selectVisible)
            selectedDimensions.push_back(row);
    }
    _model->selectDimensions(selectedDimensions);
}

void DimensionSelectionAction::selectDimensions(const std::vector<std::int32_t>& selectedDimensions)
{
    _model->selectDimensions(selectedDimensions);
}

QWidget* DimensionSelectionAction::getWidget(QWidget* parent, const std::int32_t& widgetFlags)
{
    auto* widget = new mv::gui::WidgetActionWidget(parent, this, widgetFlags);

    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* search = new QLineEdit(widget);
    search->setPlaceholderText(tr("Search by dimension name or ID"));
    auto* table = new QTableView(widget);
    table->setObjectName(QStringLiteral("HDF5DimensionTableView"));
    auto* sortModel = new H5ADDimensionFilterProxyModel(table);
	_filterModels.emplace_back(sortModel);
    sortModel->setSourceModel(_model.get());
    sortModel->setSortRole(Qt::UserRole + 1);
    sortModel->setDynamicSortFilter(true);
    sortModel->setMinimumStandardDeviation(_minimumStandardDeviation);
    sortModel->setExclusionList(_exclusionList);
    sortModel->setApplyExclusionList(_applyExclusionList);
    connect(search, &QLineEdit::textChanged, sortModel, &H5ADDimensionFilterProxyModel::setDimensionSearchText);
    table->setModel(sortModel);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->setCornerButtonEnabled(false);
    table->setSortingEnabled(true);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    table->verticalHeader()->setDefaultSectionSize(22);
    table->setFixedHeight(300);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    table->setColumnWidth(0, 28);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    for (int column = 3; column < 9; ++column)
        table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    table->sortByColumn(4, Qt::DescendingOrder);
    table->setColumnHidden(6, true);
    table->setColumnHidden(7, true);
    table->setColumnHidden(8, true);

    auto* header = table->horizontalHeader();
    header->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(header, &QWidget::customContextMenuRequested, table, [table, header](const QPoint& position) {
        const QStringList columnNames = {
            tr("Include"), tr("ID"), tr("Dimension"), tr("Mean"), tr("Std. dev."),
            tr("Zero %"), tr("Min"), tr("Max"), tr("NaN")
        };
        QMenu menu(table);
        for (int column = 0; column < columnNames.size(); ++column)
        {
            auto* action = menu.addAction(columnNames[column]);
            action->setCheckable(true);
            action->setChecked(!table->isColumnHidden(column));
            connect(action, &QAction::toggled, table, [table, column](const bool visible) {
                table->setColumnHidden(column, !visible);
            });
        }
        menu.exec(header->mapToGlobal(position));
    });
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    layout->addWidget(search);
    layout->addWidget(table, 1);
    auto* selectionLayout = new QHBoxLayout();
    auto* selectVisible = new QPushButton(tr("Select visible"), widget);
    auto* selectNonVisible = new QPushButton(tr("Select non-visible"), widget);
    selectVisible->setToolTip(tr("Check only dimensions visible with the current search, statistics, and exclusion filters."));
    selectNonVisible->setToolTip(tr("Check only dimensions hidden by the current search, statistics, or exclusion filters."));
    connect(selectVisible, &QPushButton::clicked, this, [this] { selectDimensionsBasedOnVisibility(true); });
    connect(selectNonVisible, &QPushButton::clicked, this, [this] { selectDimensionsBasedOnVisibility(false); });
    selectionLayout->addWidget(selectVisible);
    selectionLayout->addWidget(selectNonVisible);
    layout->addLayout(selectionLayout);
    return widget;
}
