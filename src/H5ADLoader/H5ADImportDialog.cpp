#include "H5ADImportDialog.h"

#include <PointData/PointData.h>
#include <PointData/storage/dense/DenseStorageBackendConversionAction.h>
#include <PointData/storage/interface/StorageBackendConfigurationDialog.h>
#include <PointData/storage/sparse/SparseStorageBackendConversionAction.h>
#include <PointData/storage/tiled/TiledStorageBackendConfigurationAction.h>
#include <PointData/storage/interface/PointsStorageBackendTypes.h>
#include <actions/GroupAction.h>
#include <actions/DirectoryPickerAction.h>
#include <actions/IntegralAction.h>
#include <actions/MessageCardAction.h>
#include <actions/OptionAction.h>
#include <actions/ToggleAction.h>
#include <actions/VerticalGroupAction.h>
#include <util/HardwareSpec.h>
#include <util/Miscellaneous.h>
#include <util/RamComponentSpec.h>
#include <util/StyledIcon.h>

#include <QFileInfo>
#include <QFile>
#include <QFileDialog>
#include <QPointer>
#include <QAction>
#include <QColor>
#include <QDialogButtonBox>
#include <QAbstractTableModel>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QDateTime>
#include <QDir>
#include <QFont>
#include <QGridLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QPainter>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QScreen>
#include <QSlider>
#include <QSize>
#include <QSizePolicy>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QSet>
#include <QTableView>
#include <QTimer>
#include <QVBoxLayout>

#include <Application.h>
#include <CoreInterface.h>
#include <Project.h>
#include <ProjectCompressionAction.h>
#include <Task.h>
#include <workflow/WorkflowOptions.h>
#include <workflow/WorkflowPlan.h>
#include <util/BlobCodec.h>
#include <util/CodecRegistry.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{

class ObsmTiledStorageBackendConfigurationAction final : public mv::gui::TiledStorageBackendConfigurationAction
{
public:
    ObsmTiledStorageBackendConfigurationAction(QObject* parent, const std::uint64_t rows, const std::uint64_t columns, const std::size_t elementSize, const mv::pointdata::storage::StorageBackendConfiguration& configuration, const bool initializeFromConfiguration, const std::uint32_t elementTypeIndex) :
        TiledStorageBackendConfigurationAction(parent, rows, columns, elementSize, configuration, initializeFromConfiguration, elementTypeIndex)
    {
        for (auto* groupAction : getGroupActions())
        {
            for (auto* action : groupAction->getActions())
            {
                if (!action->isVisible() && dynamic_cast<mv::gui::MessageCardAction*>(action))
                {
                    groupAction->removeAction(action);
                    return;
                }
            }
        }
    }
};

class H5ADTiledStorageBackendConfigurationAction final : public mv::gui::TiledStorageBackendConfigurationAction
{
public:
    H5ADTiledStorageBackendConfigurationAction(QObject* parent, const std::uint64_t rows, const std::uint64_t columns, const std::size_t elementSize,
        const mv::pointdata::storage::StorageBackendConfiguration& configuration, const std::size_t bucketingThreads, const std::size_t stagingThreads,
        const std::size_t chunkTileHeightFactor, const QString& stagingDirectory,
        const QString& benchmarkDirectory, const QString& benchmarkFilePath) :
        TiledStorageBackendConfigurationAction(parent, rows, columns, elementSize, configuration, true, std::nullopt, true, stagingDirectory),
        _hdf5Options(this, "HDF5"),
        _bucketingThreads(&_hdf5Options, "Bucketing threads", 1, 32, static_cast<std::int32_t>(std::clamp<std::size_t>(bucketingThreads, 1, 32))),
        _stagingThreads(&_hdf5Options, "Staging threads", 1, 32, static_cast<std::int32_t>(std::clamp<std::size_t>(stagingThreads, 1, 32))),
        _chunkTileHeightFactor(&_hdf5Options, "Chunk tile-height factor", 1, 256, static_cast<std::int32_t>(std::clamp<std::size_t>(chunkTileHeightFactor, 1, 256))),
        _benchmarkEnabled(&_hdf5Options, "Enable import benchmarking", !benchmarkFilePath.isEmpty()),
        _benchmarkLocation(&_hdf5Options, "Import benchmark location", benchmarkDirectory.isEmpty() && !benchmarkFilePath.isEmpty() ? QFileInfo(benchmarkFilePath).absolutePath() : benchmarkDirectory)
    {
        _hdf5Options.setIconByName("code");
        _hdf5Options.setDescription("<p>Options used only while importing HDF5 data.</p>");
        _bucketingThreads.setDescription("<p>Maximum number of workers used to bucket sparse HDF5 entries. More workers may improve import speed while using more CPU and memory.</p>");
        _stagingThreads.setDescription("<p>Maximum number of workers used to encode staged tile data. More workers may improve import speed while using more CPU and memory.</p>");
        _chunkTileHeightFactor.setDescription("<p>Controls how many tile heights are grouped into each sparse CSR import chunk. Larger chunks can improve throughput but need more temporary memory.</p>");
        _benchmarkEnabled.setDescription("<p>Write a JSON report with timing and worker metrics for the next HDF5 import.</p>");
        _benchmarkLocation.setDescription("<p>Directory where the optional HDF5 import benchmark report is written.</p>");
        _benchmarkLocation.setEnabled(_benchmarkEnabled.isChecked());
        _hdf5Options.addAction(&_bucketingThreads);
        _hdf5Options.addAction(&_stagingThreads);
        _hdf5Options.addAction(&_chunkTileHeightFactor);
        _hdf5Options.addAction(&_benchmarkEnabled);
        _hdf5Options.addAction(&_benchmarkLocation);
        _hdf5Options.setSubText(QObject::tr("Developer-only"));
        addGroupAction(&_hdf5Options, false);
        setGroupActionVisibility(&_hdf5Options, mv::settings().getDeveloperSettingsAction().getEnableDeveloperAddonsAction().isChecked());
        connect(&mv::settings().getDeveloperSettingsAction().getEnableDeveloperAddonsAction(), &mv::gui::ToggleAction::toggled, this, [this](bool enabled) {
            setGroupActionVisibility(&_hdf5Options, enabled);
        });
        const auto notifyHdf5OptionsChanged = [this] { notifyOptionsChanged(); };
        connect(&_bucketingThreads, &mv::gui::IntegralAction::valueChanged, this, notifyHdf5OptionsChanged);
        connect(&_stagingThreads, &mv::gui::IntegralAction::valueChanged, this, notifyHdf5OptionsChanged);
        connect(&_chunkTileHeightFactor, &mv::gui::IntegralAction::valueChanged, this, notifyHdf5OptionsChanged);
        connect(&_benchmarkEnabled, &mv::gui::ToggleAction::toggled, &_benchmarkLocation, &mv::gui::DirectoryPickerAction::setEnabled);
        connect(&_benchmarkEnabled, &mv::gui::ToggleAction::toggled, this, notifyHdf5OptionsChanged);
        connect(&_benchmarkLocation, &mv::gui::DirectoryPickerAction::directoryChanged, this, notifyHdf5OptionsChanged);
    }

    std::size_t bucketingThreadCount() const { return static_cast<std::size_t>(_bucketingThreads.getValue()); }
    std::size_t stagingThreadCount() const { return static_cast<std::size_t>(_stagingThreads.getValue()); }
    std::size_t chunkTileHeightFactor() const { return static_cast<std::size_t>(_chunkTileHeightFactor.getValue()); }
    QString benchmarkDirectory() const { return _benchmarkLocation.getDirectory(); }
    QString benchmarkFilePath() const
    {
        if (!_benchmarkEnabled.isChecked() || !_benchmarkLocation.isValid())
            return {};
        const auto timestamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
        return QDir(_benchmarkLocation.getDirectory()).filePath(QStringLiteral("h5ad-import-benchmark-%1.json").arg(timestamp));
    }

private:
    mv::gui::VerticalGroupAction _hdf5Options;
    mv::gui::IntegralAction _bucketingThreads;
    mv::gui::IntegralAction _stagingThreads;
    mv::gui::IntegralAction _chunkTileHeightFactor;
    mv::gui::ToggleAction _benchmarkEnabled;
    mv::gui::DirectoryPickerAction _benchmarkLocation;
};

class DimensionRefinementTableModel final : public QAbstractTableModel
{
public:
    struct Row
    {
        std::int32_t sourceIndex = -1;
        QString name;
        H5ADDimensionStatistics statistics;
        bool selected = false;
    };

    explicit DimensionRefinementTableModel(QObject* parent = nullptr) : QAbstractTableModel(parent) {}

    void setNameFilter(const QString& text, const int rule, const bool caseSensitive)
    {
        _nameFilter = text.trimmed();
        _nameFilterRule = rule;
        _nameFilterCaseSensitive = caseSensitive;
        if (!_rows.empty())
            emit dataChanged(index(0, 2), index(static_cast<int>(_rows.size()) - 1, 2), { HighlightTextRole, HighlightPositionRole, HighlightCaseSensitiveRole });
    }

    static constexpr int HighlightTextRole = Qt::UserRole + 1;
    static constexpr int HighlightPositionRole = Qt::UserRole + 2;
    static constexpr int HighlightCaseSensitiveRole = Qt::UserRole + 3;

    void setRows(const std::vector<std::int32_t>& dimensions, const std::vector<QString>& names, const std::vector<H5ADDimensionStatistics>& statistics, const std::vector<std::int32_t>& selectedDimensions)
    {
        const std::unordered_set<std::int32_t> selected(selectedDimensions.cbegin(), selectedDimensions.cend());
        beginResetModel();
        _rows.clear();
        _rows.reserve(dimensions.size());
        for (const auto sourceIndex : dimensions)
        {
            const auto index = static_cast<std::size_t>(sourceIndex);
            const auto name = index < names.size() ? names[index] : QStringLiteral("Dimension %1").arg(sourceIndex);
            const auto stat = index < statistics.size() ? statistics[index] : H5ADDimensionStatistics{};
            _rows.push_back({ sourceIndex, name, stat, selected.count(sourceIndex) != 0 });
        }
        endResetModel();
    }

    std::int32_t sourceIndex(const int row) const
    {
        return row >= 0 && static_cast<std::size_t>(row) < _rows.size() ? _rows[static_cast<std::size_t>(row)].sourceIndex : -1;
    }

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : static_cast<int>(_rows.size()); }
    int columnCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : 9; }

    QVariant data(const QModelIndex& index, const int role = Qt::DisplayRole) const override
    {
        if (!index.isValid() || index.row() < 0 || static_cast<std::size_t>(index.row()) >= _rows.size())
            return {};

        const auto& row = _rows[static_cast<std::size_t>(index.row())];
        if (role == HighlightTextRole && index.column() == 2)
        {
            const auto position = matchingNamePosition(row.name);
            return position != -1 ? _nameFilter : QString();
        }
        if (role == HighlightPositionRole && index.column() == 2)
            return matchingNamePosition(row.name);
        if (role == HighlightCaseSensitiveRole && index.column() == 2)
            return _nameFilterCaseSensitive;
        if (role == Qt::CheckStateRole && index.column() == 0)
            return row.selected ? Qt::Checked : Qt::Unchecked;
        if (role == Qt::DisplayRole)
        {
            switch (index.column())
            {
                case 1: return row.sourceIndex;
                case 2: return row.name;
                case 3: return statisticText(row, row.statistics.mean, false);
                case 4: return statisticText(row, row.statistics.standardDeviation, false);
                case 5: return statisticText(row, row.statistics.minimum, false);
                case 6: return statisticText(row, row.statistics.maximum, false);
                case 7: return statisticText(row, row.statistics.zeroFraction, true);
                case 8:
                    if (!row.statistics.available)
                        return QStringLiteral("—");
                    return QStringLiteral("%1%2").arg(row.statistics.exact ? QString() : QStringLiteral("~")).arg(row.statistics.nanCount);
                default: return {};
            }
        }
        if (role == Qt::TextAlignmentRole && index.column() >= 1 && index.column() != 2)
            return static_cast<int>(Qt::AlignRight | Qt::AlignVCenter);
        return {};
    }

    QVariant headerData(const int section, const Qt::Orientation orientation, const int role = Qt::DisplayRole) const override
    {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
            return {};
        switch (section)
        {
            case 0: return tr("Use");
            case 1: return tr("ID");
            case 2: return tr("Dimension");
            case 3: return tr("Mean");
            case 4: return tr("Std. dev.");
            case 5: return tr("Minimum");
            case 6: return tr("Maximum");
            case 7: return tr("Zero %");
            case 8: return tr("NaN count");
            default: return {};
        }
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
    int matchingNamePosition(const QString& name) const
    {
        if (_nameFilter.isEmpty())
            return -1;
        const auto caseSensitivity = _nameFilterCaseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
        if (_nameFilterRule == 2)
            return name.startsWith(_nameFilter, caseSensitivity) ? 0 : -1;
        if (_nameFilterRule == 3)
            return name.endsWith(_nameFilter, caseSensitivity) ? name.size() - _nameFilter.size() : -1;
        return _nameFilterRule == 1 && name.contains(_nameFilter, caseSensitivity) ? -2 : -1;
    }

    static QString statisticText(const Row& row, const double value, const bool zeroFraction)
    {
        if (!row.statistics.available || row.statistics.finiteValueCount == 0)
            return QStringLiteral("—");
        auto text = zeroFraction ? QStringLiteral("%1%").arg(value * 100.0, 0, 'f', 1) : QString::number(value, 'g', 6);
        if (!row.statistics.exact)
            text.prepend(QLatin1Char('~'));
        return text;
    }

    std::vector<Row> _rows;
    QString _nameFilter;
    int _nameFilterRule = 0;
    bool _nameFilterCaseSensitive = false;
};

class DimensionNameHighlightDelegate final : public QStyledItemDelegate
{
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        auto itemOption = option;
        initStyleOption(&itemOption, index);
        const auto text = itemOption.text;
        itemOption.text.clear();
        const auto* style = itemOption.widget ? itemOption.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &itemOption, painter, itemOption.widget);

        painter->save();
        painter->setFont(option.font);
        const auto textRect = option.rect.adjusted(6, 0, -4, 0);
        const auto elidedText = option.fontMetrics.elidedText(text, Qt::ElideRight, textRect.width());
        const auto search = index.data(DimensionRefinementTableModel::HighlightTextRole).toString();
        const auto highlightPosition = index.data(DimensionRefinementTableModel::HighlightPositionRole).toInt();
        const auto caseSensitivity = index.data(DimensionRefinementTableModel::HighlightCaseSensitiveRole).toBool() ? Qt::CaseSensitive : Qt::CaseInsensitive;
        const auto textColor = option.palette.color(option.state & QStyle::State_Selected ? QPalette::HighlightedText : QPalette::Text);
        const auto accentColor = option.palette.color(QPalette::Accent);
        const auto baseline = textRect.center().y() + (option.fontMetrics.ascent() - option.fontMetrics.descent()) / 2;
        auto drawSegment = [&](const int start, const int length, const bool highlighted) {
            if (length <= 0)
                return;
            const auto prefixWidth = option.fontMetrics.horizontalAdvance(elidedText.left(start));
            const auto segment = elidedText.mid(start, length);
            const auto segmentWidth = option.fontMetrics.horizontalAdvance(segment);
            const auto x = textRect.left() + prefixWidth;
            auto font = option.font;
            if (highlighted)
            {
                font.setBold(true);
                painter->setFont(font);
                painter->setPen(accentColor);
            }
            else
            {
                painter->setFont(option.font);
                painter->setPen(textColor);
            }
            painter->drawText(x, baseline, segment);
        };

        if (search.isEmpty() || highlightPosition == -1)
        {
            drawSegment(0, elidedText.size(), false);
            painter->restore();
            return;
        }

        if (highlightPosition >= 0)
        {
            const auto textLength = static_cast<int>(elidedText.size());
            const auto searchLength = static_cast<int>(search.size());
            const auto start = std::min(highlightPosition, textLength);
            const auto length = std::min(searchLength, textLength - start);
            drawSegment(0, start, false);
            drawSegment(start, length, true);
            drawSegment(start + length, elidedText.size() - start - length, false);
            painter->restore();
            return;
        }

        auto cursor = 0;
        auto match = elidedText.indexOf(search, cursor, caseSensitivity);
        while (match >= 0)
        {
            drawSegment(cursor, match - cursor, false);
            drawSegment(match, search.size(), true);
            cursor = match + search.size();
            match = elidedText.indexOf(search, cursor, caseSensitivity);
        }
        drawSegment(cursor, elidedText.size() - cursor, false);
        painter->restore();
    }
};

class SelectedDimensionsProxyModel final : public QSortFilterProxyModel
{
public:
    explicit SelectedDimensionsProxyModel(QObject* parent = nullptr) : QSortFilterProxyModel(parent)
    {
        setFilterRole(Qt::CheckStateRole);
        setDynamicSortFilter(true);
    }

    void setShowSelectedOnly(const bool showSelectedOnly)
    {
        if (_showSelectedOnly == showSelectedOnly)
            return;
        beginFilterChange();
        _showSelectedOnly = showSelectedOnly;
        endFilterChange();
    }

protected:
    bool filterAcceptsRow(const int sourceRow, const QModelIndex& sourceParent) const override
    {
        if (!_showSelectedOnly)
            return true;
        const auto selectionIndex = sourceModel()->index(sourceRow, 0, sourceParent);
        return selectionIndex.data(Qt::CheckStateRole).toInt() == Qt::Checked;
    }

private:
    bool _showSelectedOnly = false;
};

std::int32_t getDefaultStagingWorkerCount()
{
    const auto logicalProcessorCount = std::max(1u, std::thread::hardware_concurrency());
    return static_cast<std::int32_t>(std::clamp(logicalProcessorCount / 2, 1u, 8u));
}

bool isNarrowIntegerStorageType(const int storageType)
{
    return storageType == static_cast<int>(PointData::ElementTypeSpecifier::int8) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::uint8) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::int16) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::uint16);
}

bool isPotentiallyLossyStorageType(const int storageType, const bool sourceMayLosePrecision,
    const bool exactScanConfirmsIntegerType = false)
{
    if (exactScanConfirmsIntegerType && isNarrowIntegerStorageType(storageType))
        return false;

    return sourceMayLosePrecision || storageType == -2 ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::bfloat16) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::int8) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::uint8) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::int16) ||
        storageType == static_cast<int>(PointData::ElementTypeSpecifier::uint16);
}

std::vector<QString> getH5ADDimensionNames(const std::shared_ptr<HDF5_AD_Loader>& loader, const std::uint64_t dimensionCount)
{
    const auto sourceNames = loader ? loader->getDimensionNames() : std::vector<QString>{};
    std::vector<QString> names;
    names.reserve(static_cast<std::size_t>(dimensionCount));
    for (std::uint64_t dimension = 0; dimension < dimensionCount; ++dimension)
        names.push_back(dimension < sourceNames.size() ? sourceNames[static_cast<std::size_t>(dimension)] : QStringLiteral("Dimension %1").arg(dimension));
    return names;
}

}

H5ADImportDialog::H5ADImportDialog(const QString& fileName, const QString& stagingDirectory, const QStringList& optionalObjects, const QStringList& selectedOptionalObjects, const QString& benchmarkDirectory, const std::uint64_t rows, const std::uint64_t columns, const int storageTypeIndex, const QString& backendType, const H5ADSparseMatrixInfo& sparseMatrixInfo, const mv::pointdata::storage::StorageBackendConfiguration& tiledConfiguration, const mv::pointdata::storage::SparseStorageBackendConfiguration& sparseConfiguration, const std::size_t bucketingThreadCount, const std::size_t stagingThreadCount, const std::size_t rowChunkTileFactor, const int zstdCompressionLevel, std::shared_ptr<HDF5_AD_Loader> loader, std::function<void(mv::Task*)> taskNotification, QWidget* parent) :
    QDialog(parent),
    _settingsAction(this, "Import settings"),
    _fileAction(&_settingsAction, "File", QFileInfo(fileName).fileName()),
    _matrixAction(&_settingsAction, "Matrix", rows > 0 && columns > 0 ? tr("%1 rows × %2 columns").arg(rows).arg(columns) : tr("Unknown")),
    _datasetNameAction(&_settingsAction, "Dataset name", QFileInfo(fileName).baseName()),
    _observationOrderAction(&_settingsAction, "Order observations by"),
    _dimensionSelectionGroup(&_settingsAction, "Dimension selection", true),
    _dimensionSelectionStatusAction(&_dimensionSelectionGroup, "Selected dimensions"),
    _moreLessDimensionsAction(this, "More/Less"),
    _dimensionSelectionAction(this),
    _computeDimensionStatisticsAction(this, "Estimate"),
    _addDimensionsAction(this, "Add to selection"),
    _applyExclusionListAction(this, "Apply exclusion list", false),
    _importDimensionSelectionAction(this, "Import selection"),
    _exportDimensionSelectionAction(this, "Export selection"),
    _importDimensionExclusionAction(this, "Import exclusions"),
    _selectedDimensionsAction(this),
    _dimensionSelectionTrigger(&_dimensionSelectionGroup, "Select..."),
    _storageTypeAction(&_settingsAction, "Data type"),
    _backendSelector(&_settingsAction, sparseMatrixInfo.available ? QStringList { "Dense", "Tiled", "Sparse" } : QStringList { "Dense", "Tiled" }, "Tiled"),
    _projectOpenFileStagingAction(&_settingsAction, "Project-open file staging", { "Inherit", "Read ranges on demand", "Stage on first read", "Stage immediately" }, "Inherit"),
    _stagingDirectory(stagingDirectory),
    _bucketingThreadCount(bucketingThreadCount > 0 ? bucketingThreadCount : static_cast<std::size_t>(getDefaultStagingWorkerCount())),
    _stagingThreadCount(stagingThreadCount > 0 ? stagingThreadCount : static_cast<std::size_t>(getDefaultStagingWorkerCount())),
    _rowChunkTileFactor(rowChunkTileFactor > 0 ? rowChunkTileFactor : 3),
    _zstdCompressionLevel(std::clamp(zstdCompressionLevel, 1, 22)),
    _checksAction(&_settingsAction, "Pre-flight checks", true),
    _memoryCheckAction(&_checksAction),
    _dataSummaryCheckAction(&_checksAction),
    _optionalObjectsAction(&_settingsAction, "Optional metadata", optionalObjects),
    _benchmarkDirectory(benchmarkDirectory),
    _clusterSetImportAction(nullptr, "obs cluster-set import"),
    _clusterSetSelectionAction(this),
    _clusterSetDialogChecksAction(nullptr, "Pre-flight checks", true),
    _clusterSetCountInfoAction(&_clusterSetDialogChecksAction),
    _availableClusterSets(loader ? loader->getObsClusterSets() : QMap<QString, H5ADClusterSetInfo>{}),
    _obsmMatrixImportAction(nullptr, "obsm matrix import"),
    _obsmMatrixSelectionAction(this),
    _obsmMatrices(loader ? loader->getObsmMatrices() : QStringList{}),
    _metadataSizeEstimates(loader ? loader->getOptionalObjectSizeEstimates() : QMap<QString, std::uint64_t>{}),
    _importInfoAction(&_settingsAction, "Import information"),
    _obsmMemoryInfoAction(&_importInfoAction),
    _obsmDialogMatrixAction(nullptr, "Matrix selection"),
    _obsmDialogChecksAction(nullptr, "Pre-flight checks"),
    _buttonsAction(this, "Import controls"),
    _cancelAction(&_buttonsAction, "Cancel"),
    _importAction(&_buttonsAction, "Import"),
    _tiledConfiguration(tiledConfiguration),
    _sparseConfiguration(sparseConfiguration),
    _sparseMatrixInfo(sparseMatrixInfo),
    _sourceMayLosePrecision(loader && loader->sourceMayLosePrecision()),
    _loader(std::move(loader)),
    _taskNotification(std::move(taskNotification)),
    _rows(rows),
    _columns(columns)
{
    _tiledConfiguration.tileCompressionLevel = _zstdCompressionLevel;
    setWindowTitle(tr("Import H5AD"));
    setWindowIcon(mv::util::StyledIcon("file-import"));

    _settingsAction.setShowLabels(true);
    _settingsAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _settingsAction.setLabelSizingType(mv::gui::GroupAction::LabelSizingType::Fixed);
    _settingsAction.setLabelWidthFixed(160);
    _memoryCheckAction.setDisplayMode(mv::gui::MessageCardAction::DisplayMode::Compact);
    _dataSummaryCheckAction.setDisplayMode(mv::gui::MessageCardAction::DisplayMode::Compact);
    _obsmMemoryInfoAction.setDisplayMode(mv::gui::MessageCardAction::DisplayMode::Compact);
    _fileAction.setDefaultWidgetFlags(mv::gui::StringAction::Label);
    _fileAction.setTextElideMode(Qt::ElideMiddle);
    _fileAction.setStretch(1);
    _fileAction.setToolTip(QFileInfo(fileName).absoluteFilePath());
    _matrixAction.setDefaultWidgetFlags(mv::gui::StringAction::Label);
    _datasetNameAction.setDefaultWidgetFlags(mv::gui::StringAction::LineEdit);
    _datasetNameAction.setToolTip(tr("Tiled imports append the selected tile, supertile, strip, cache, codec, and Zstandard level settings to this dataset name for comparison."));
    _storageTypeAction.getTypeAction().setDefaultWidgetFlags(mv::gui::OptionAction::ComboBox);
    _projectOpenFileStagingAction.setDefaultWidgetFlags(mv::gui::OptionAction::ComboBox);
    _projectOpenFileStagingAction.setDescription(tr("<p>Controls when this dataset's file-backed data is staged after a saved project is opened. This policy is stored with the dataset and does not affect the current HDF5 import.</p>"));
    _optionalObjectsAction.setDefaultWidgetFlags(mv::gui::OptionsAction::Tags);
    _optionalObjectsAction.setDescription(tr("<p>Select additional AnnData metadata to import alongside the primary matrix. Importing more metadata can increase memory use, disk usage, and import time. Some entries, such as <i>obsm</i> and categorical <i>obs</i> fields, have additional selection settings.</p>"));
    _importInfoAction.setDescription(tr("<p>Preflight estimates and data checks for this import. Memory figures are estimates; warnings describe potential storage, precision, or resource considerations and do not necessarily prevent importing.</p>"));
    _checksAction.setShowLabels(false);
    _checksAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _buttonsAction.setShowLabels(false);
    _buttonsAction.setConfigurationFlag(mv::gui::WidgetAction::ConfigurationFlag::NoLabelInGroup);

    QStringList storageTypeNames { tr("Optimized (lossless)"), tr("Optimized (incl bfloat16)"), tr("Original") };
    const auto elementTypeNames = PointData::getElementTypeNames();
    for (const auto* name : elementTypeNames)
        storageTypeNames.append(QString::fromLatin1(name));
    _storageTypeAction.getTypeAction().initialize(storageTypeNames, storageTypeNames[qBound(0, storageTypeIndex, storageTypeNames.size() - 1)]);

    QStringList observationOrderOptions { tr("Source order") };
    observationOrderOptions.append(_availableClusterSets.keys());
    _observationOrderAction.initialize(observationOrderOptions, observationOrderOptions.first());
    _observationOrderAction.setDefaultWidgetFlags(mv::gui::OptionAction::ComboBox);
    _observationOrderAction.setDescription(tr("<p>Optionally group observations by a categorical field in <i>obs</i>. Encoded categories follow their stored category order; string fields follow the order in which each value first appears. Observations within each category keep their original order.</p>"));
    _observationOrderAction.setVisible(!_availableClusterSets.isEmpty());

    QStringList selectedObjects;
    for (const auto& name : optionalObjects)
        if (selectedOptionalObjects.contains(name))
            selectedObjects.append(name);
    _optionalObjectsAction.setSelectedOptions(selectedObjects);
    _selectedClusterSets = _availableClusterSets.keys();
    _clusterSetCountInfoAction.setDisplayMode(mv::gui::MessageCardAction::DisplayMode::Compact);
    _clusterSetDialogChecksAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _clusterSetDialogChecksAction.setShowLabels(true);
    _clusterSetDialogChecksAction.setLabelSizingType(mv::gui::GroupAction::LabelSizingType::Fixed);
    _clusterSetDialogChecksAction.setLabelWidthFixed(140);
    connect(&_clusterSetSelectionAction, &ClusterSetSelectionAction::selectionChanged, this, &H5ADImportDialog::updateClusterSetPreflightCheck);
    QMap<QString, QString> metadataToolTips;
    for (const auto& name : optionalObjects)
    {
        if (_metadataSizeEstimates.contains(name))
            metadataToolTips.insert(name, tr("Estimated uncompressed HDF5 dataset payload: %1. Container overhead, variable-length values, and derived metadata may add memory.").arg(mv::util::getNoBytesHumanReadable(_metadataSizeEstimates.value(name))));
        else
            metadataToolTips.insert(name, tr("The dataset payload size could not be estimated."));
    }
    if (_optionalObjectsAction.hasOption("obsp") && (!_loader || !_loader->hasImportableObspData()))
    {
        _optionalObjectsAction.setOptionEnabled("obsp", false);
        metadataToolTips.insert("obsp", tr("No non-empty, supported observation-pair matrices were found in this file."));
    }
    if (_optionalObjectsAction.getOptions().contains("obsm"))
        _optionalObjectsAction.setOptionConfigurationCallback("obsm", [this] { configureObsmMatrices(); });
    if (_optionalObjectsAction.getOptions().contains("obs") && !_availableClusterSets.isEmpty())
        _optionalObjectsAction.setOptionConfigurationCallback("obs", [this] { configureObsClusterSets(); });
    if (_optionalObjectsAction.getOptions().contains("obsm"))
        metadataToolTips.insert("obsm", tr("Choose which obsm matrices to import"));
    if (_optionalObjectsAction.getOptions().contains("obs") && !_availableClusterSets.isEmpty())
        metadataToolTips.insert("obs", tr("Choose which categorical obs fields to import as cluster sets"));
    _optionalObjectsAction.setOptionToolTips(metadataToolTips);
    _optionalObjectsAction.setVisible(!optionalObjects.isEmpty());
    _selectedObsmMatrices = _obsmMatrices;
    for (const auto& name : _obsmMatrices)
        _obsmStorageTypes.insert(name, mv::pointdata::storage::StorageBackendType::Dense);
    updateImportActionState();

    _settingsAction.addAction(&_fileAction, -1, [](mv::gui::WidgetAction*, QWidget* widget) {
        auto* fileLabel = widget->objectName() == QStringLiteral("Label")
            ? qobject_cast<QLabel*>(widget)
            : widget->findChild<QLabel*>(QStringLiteral("Label"));
        if (!fileLabel)
            return;

        widget->setMinimumWidth(0);
        widget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        fileLabel->setMinimumWidth(0);
        fileLabel->setMaximumWidth(QWIDGETSIZE_MAX);
        fileLabel->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        fileLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    });
    _settingsAction.addAction(&_matrixAction);
    _settingsAction.addAction(&_datasetNameAction);
    if (!_availableClusterSets.isEmpty())
        _settingsAction.addAction(&_observationOrderAction);
    _dimensionSelectionGroup.setDescription(tr("<p>Select dimensions directly, import a selection or exclusion file, or open the selector to refine by name and statistics.</p>"));
    _dimensionSelectionGroup.setExpanded(false);
    _dimensionNames = getH5ADDimensionNames(_loader, columns);
    _dimensionSelectionAction.setDimensions(static_cast<std::uint32_t>(columns), _dimensionNames);
    _dimensionSelectionAction.selectDimensions({});
    std::vector<std::int32_t> allDimensions;
    allDimensions.reserve(static_cast<std::size_t>(columns));
    for (std::uint64_t dimension = 0; dimension < columns; ++dimension)
        allDimensions.push_back(static_cast<std::int32_t>(dimension));
    _selectedDimensionsAction.setDimensions(static_cast<std::uint32_t>(columns), _dimensionNames, allDimensions);
    _importDimensionSelectionAction.setToolTip(tr("Import a list of dimension names and intersect it with the current selection."));
    _exportDimensionSelectionAction.setToolTip(tr("Save the current import selection as a list of dimension names."));
    _importDimensionExclusionAction.setToolTip(tr("Import a list of dimension names and remove them from the current selection."));
    _applyExclusionListAction.setToolTip(tr("Hide dimensions whose names appear in the loaded exclusion list."));
    _addDimensionsAction.setToolTip(tr("Add the checked dimensions above to the committed import selection."));
    _moreLessDimensionsAction.setToolTip(tr("Filter dimensions by standard deviation. Estimates are marked with ~ until exact statistics are computed. Hidden rows retain their Include checkbox state."));
    _moreLessDimensionsAction.setEnabled(false);
    _computeDimensionStatisticsAction.setIconByName("calculator");
    _computeDimensionStatisticsAction.setDefaultWidgetFlags(mv::gui::TriggerAction::IconText);
    _computeDimensionStatisticsAction.setToolTip(tr("Estimate statistics from a bounded sample. After estimating, compute exact statistics across the full matrix."));
    _dimensionSelectionTrigger.setToolTip(tr("Choose which matrix dimensions to include in the imported dataset."));
    _dimensionSelectionTrigger.setDefaultWidgetFlags(mv::gui::TriggerAction::Text);
    _importDimensionSelectionAction.setDefaultWidgetFlags(mv::gui::TriggerAction::Text);
    _importDimensionExclusionAction.setDefaultWidgetFlags(mv::gui::TriggerAction::Text);
    _dimensionSelectionStatusAction.setDefaultWidgetFlags(mv::gui::StringAction::LineEdit);
    _dimensionSelectionStatusAction.setStretch(1);
    _dimensionSelectionStatusAction.setEnabled(false);
    _dimensionSelectionStatusAction.setToolTip(tr("Number of dimensions currently selected for import."));
    _dimensionSelectionGroup.setShowLabels(false);
    _dimensionSelectionGroup.addAction(&_dimensionSelectionStatusAction, mv::gui::StringAction::LineEdit);
    _dimensionSelectionGroup.addAction(&_dimensionSelectionTrigger, mv::gui::TriggerAction::Text);
    _dimensionSelectionGroup.addAction(&_importDimensionSelectionAction, mv::gui::TriggerAction::Text);
    _dimensionSelectionGroup.addAction(&_importDimensionExclusionAction, mv::gui::TriggerAction::Text);
    _settingsAction.addAction(&_dimensionSelectionGroup);
    _settingsAction.addAction(&_storageTypeAction);
    _settingsAction.addAction(&_backendSelector);
    _settingsAction.addAction(&_projectOpenFileStagingAction);
    _settingsAction.addAction(&_optionalObjectsAction, -1, [this](mv::gui::WidgetAction*, QWidget* widget) {
        auto* tableView = widget->findChild<QTableView*>(QStringLiteral("TableView"));
        if (!tableView)
            return;

        constexpr int maximumVisibleOptions = 8;
        const auto visibleRows = std::min<int>(_optionalObjectsAction.getNumberOfOptions(), maximumVisibleOptions);
        const auto rowHeight = tableView->verticalHeader()->defaultSectionSize();
        tableView->setFixedHeight(visibleRows * rowHeight + 2 * tableView->frameWidth());

        widget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        widget->setMaximumHeight(widget->sizeHint().height());
    });
    _importInfoAction.setShowLabels(false);
    _importInfoAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _checksAction.addAction(&_memoryCheckAction);
    _checksAction.addAction(&_dataSummaryCheckAction);
    _importInfoAction.addAction(&_checksAction);
    _settingsAction.addAction(&_importInfoAction);
    _buttonsAction.addStretch(1);
    _buttonsAction.addAction(&_cancelAction, mv::gui::TriggerAction::Text);
    _buttonsAction.addAction(&_importAction, mv::gui::TriggerAction::Text);

    auto* layout = new QVBoxLayout(this);
    layout->addWidget(_settingsAction.createWidget(this));
    layout->addStretch(1);
    layout->addWidget(_buttonsAction.createWidget(this));

    _backendSelector.getConfigureAction().setIconByName("gear");
    connect(&_backendSelector, &StorageBackendConfiguratorAction::backendTypeChanged, this, [this](const QString& type) {
        _backendSelector.setConfigureEnabled(type == "Tiled" || type == "Sparse");
        _projectOpenFileStagingAction.setEnabled(type == "Tiled");
        updateImportChecks();
    });
    const auto initialBackendType = sparseMatrixInfo.available || backendType != "Sparse" ? backendType : QStringLiteral("Tiled");
    _backendSelector.setBackendType(initialBackendType);
    _backendSelector.setConfigureEnabled(initialBackendType == "Tiled" || initialBackendType == "Sparse");
    _projectOpenFileStagingAction.setEnabled(initialBackendType == "Tiled");
    connect(&_backendSelector, &StorageBackendConfiguratorAction::configureRequested, this, [this] {
        if (_backendSelector.getBackendType() == "Sparse")
            configureSparseStorage();
        else
            configureTiledStorage();
    });
    connect(&_datasetNameAction, &mv::gui::StringAction::stringChanged, this, [this] {
        updateImportActionState();
    });
    connect(&_optionalObjectsAction, &mv::gui::OptionsAction::selectedOptionsChanged, this, [this] {
        updateImportChecks();
        updateObsmImportInfo(_selectedObsmMatrices);
    });
    connect(&_storageTypeAction.getTypeAction(), &mv::gui::OptionAction::currentIndexChanged, this, [this] {
        updateImportChecks();
    });
    connect(&_storageTypeAction, &TargetElementTypeAction::estimateRequested, this, &H5ADImportDialog::estimateTargetElementType);
    connect(&_selectedDimensionsAction, &SelectedDimensionsAction::selectedDimensionsChanged, this, [this] {
        updateImportActionState();
        updateImportChecks();
        updateDimensionSelectionStatus();
    });
    updateDimensionSelectionStatus();
    connect(&_dimensionSelectionAction, &DimensionSelectionAction::statisticsChanged, this, [this] {
        _dimensionStandardDeviations = _dimensionSelectionAction.distinctStandardDeviations();
        const auto maximum = static_cast<std::int32_t>(std::min<std::size_t>(_dimensionStandardDeviations.size(), static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
        _moreLessDimensionsAction.setRange(0, maximum);
        _moreLessDimensionsAction.setValue(0);
        _moreLessDimensionsAction.setEnabled(maximum > 0);
        _dimensionSelectionAction.setMinimumStandardDeviation(-std::numeric_limits<double>::infinity());
    });
    connect(&_moreLessDimensionsAction, &mv::gui::IntegralAction::valueChanged, this, [this](const std::int32_t value) {
        const auto threshold = value <= 0 || static_cast<std::size_t>(value) > _dimensionStandardDeviations.size()
            ? -std::numeric_limits<double>::infinity()
            : _dimensionStandardDeviations[static_cast<std::size_t>(value - 1)];
        _dimensionSelectionAction.setMinimumStandardDeviation(threshold);
    });
    connect(&_computeDimensionStatisticsAction, &mv::gui::TriggerAction::triggered, this, &H5ADImportDialog::calculateDimensionStatistics);
    connect(&_addDimensionsAction, &mv::gui::TriggerAction::triggered, this, [this] {
        _selectedDimensionsAction.addDimensions(_dimensionSelectionAction.selectedDimensions());
        _dimensionSelectionAction.selectDimensions({});
    });
    connect(&_applyExclusionListAction, &mv::gui::ToggleAction::toggled, this, [this](const bool apply) {
        _dimensionSelectionAction.setApplyExclusionList(apply);
    });
    connect(&_importDimensionSelectionAction, &mv::gui::TriggerAction::triggered, this, &H5ADImportDialog::importDimensionSelection);
    connect(&_exportDimensionSelectionAction, &mv::gui::TriggerAction::triggered, this, &H5ADImportDialog::exportDimensionSelection);
    connect(&_importDimensionExclusionAction, &mv::gui::TriggerAction::triggered, this, &H5ADImportDialog::importDimensionExclusion);
    connect(&_dimensionSelectionTrigger, &mv::gui::TriggerAction::triggered, this, &H5ADImportDialog::selectDimensions);
    connect(&_importAction, &mv::gui::TriggerAction::triggered, this, &QDialog::accept);
    connect(&_cancelAction, &mv::gui::TriggerAction::triggered, this, &QDialog::reject);
    _dataSummarySeverity = mv::util::SeverityLevel::Warning;
    _dataSummaryDescription = tr("Estimating target type and sparsity from a bounded sample...");
    updateDataSummaryCard();
    updateImportChecks();
    updateObsmImportInfo(_selectedObsmMatrices);
    QTimer::singleShot(0, this, [this] { estimateTargetElementType(); });
    resize(520, 490);
}

H5ADImportOptions H5ADImportDialog::options()
{
    H5ADImportOptions result;
    result.datasetName = _datasetNameAction.getString().trimmed();
    if (_observationOrderAction.getCurrentText() != tr("Source order"))
        result.observationOrderBy = _observationOrderAction.getCurrentText();
    const auto selectedDimensions = _selectedDimensionsAction.selectedDimensions();
    result.selectedDimensionIndices.reserve(selectedDimensions.size());
    for (const auto dimensionIndex : selectedDimensions)
        result.selectedDimensionIndices.push_back(dimensionIndex);
    result.storageType = _storageTypeAction.getTypeAction().getCurrentIndex() - 3;
    result.metadataStorageType = result.storageType;
    result.storageBackendType = mv::pointdata::storage::getStorageBackendType(backendType()).value_or(mv::pointdata::storage::StorageBackendType::Tiled);
    result.tiledStorageConfiguration = _tiledConfiguration;
    result.sparseStorageConfiguration = _sparseConfiguration;
    result.projectOpenStagingPolicy = mv::util::projectResourceStagingPolicyFromName(_projectOpenFileStagingAction.getCurrentText());
    result.bucketingThreadCount = _bucketingThreadCount;
    result.stagingThreadCount = _stagingThreadCount;
    result.rowChunkTileFactor = _rowChunkTileFactor;
    result.zstdCompressionLevel = _zstdCompressionLevel;
    result.importBenchmarkFilePath = _benchmarkFilePath;
    result.optionalObjects = _optionalObjectsAction.getSelectedOptions();
    result.availableClusterSets = _availableClusterSets;
    result.selectedClusterSets = _selectedClusterSets;
    result.filterClusterSets = _clusterSetSelectionConfigured && _optionalObjectsAction.isOptionSelected("obs");
    result.optionalObjects.removeAll("obsm");
    if (_optionalObjectsAction.isOptionSelected("obsm"))
    {
        result.optionalObjects.append("obsm");
        result.optionalMatrixObjects = _selectedObsmMatrices;
        for (const auto& name : _selectedObsmMatrices)
        {
            if (_obsmElementTypes.contains(name))
                result.optionalMatrixElementTypes.insert(name, _obsmElementTypes.value(name));

            if (_obsmStorageTypes.value(name, mv::pointdata::storage::StorageBackendType::Dense) == mv::pointdata::storage::StorageBackendType::Tiled)
            {
                result.optionalMatrixStorageTypes.insert(name, mv::pointdata::storage::StorageBackendType::Tiled);
                if (_obsmTiledConfigurations.contains(name))
                    result.optionalMatrixTiledConfigurations.insert(name, _obsmTiledConfigurations.value(name));
            }
        }
    }
    result.stagingDirectory = _stagingDirectory;

    if (result.storageBackendType == mv::pointdata::storage::StorageBackendType::Tiled)
    {
        const auto& configuration = result.tiledStorageConfiguration;
        QStringList settings {
            QStringLiteral("tile %1x%2").arg(configuration.rowTileSize).arg(configuration.columnTileSize),
            QStringLiteral("cache %1 tiles/%2 MiB").arg(configuration.cacheCapacity).arg(configuration.cacheCapacityBytes / (1024ull * 1024ull))
        };

        if (configuration.packedTiles)
            settings.append(QStringLiteral("super %1x%2").arg(configuration.superTileRows).arg(configuration.superTileColumns));

        settings.append(QStringLiteral("row/column strips %1x%2").arg(configuration.rowStripHeight).arg(configuration.columnStripWidth));

        auto codecName = configuration.tileCodecName;
        if (codecName.isEmpty())
        {
            if (auto* project = mv::projects().getCurrentProject())
            {
                const auto codecType = mv::util::codecRegistry().typeFromDisplayName(project->getCompressionAction().getCodecTypeAction().getCurrentText());
                codecName = mv::util::BlobCodec::typeToString(codecType);
            }
            else
                codecName = QStringLiteral("default");
        }
        if (codecName == QStringLiteral("zstd"))
            settings.append(QStringLiteral("zstd level %1").arg(_zstdCompressionLevel));
        else
            settings.append(codecName);
        result.datasetName += QStringLiteral(" [%1]").arg(settings.join(QStringLiteral(", ")));
    }

    return result;
}

int H5ADImportDialog::storageTypeIndex() const
{
    return _storageTypeAction.getTypeAction().getCurrentIndex();
}

void H5ADImportDialog::estimateTargetElementType()
{
    analyzeTargetElementType(false);
}

void H5ADImportDialog::analyzeTargetElementType(const bool fullScan)
{
    if (!_loader)
        return;

    _storageTypeAction.setAnalysisRunning(true, !fullScan);
    const auto analysisDescription = fullScan ? tr("Scanning every matrix value to determine a compact target type. This may take some time.") : tr("Estimating the target type and sparsity from a bounded sample. This may take some time.");
    updatePrecisionCheck(mv::util::SeverityLevel::Info, analysisDescription);
    _analysisRunning = true;
    updateImportActionState();
    if (!fullScan)
        _fullScanComplete = false;
    _dataSummarySeverity = fullScan ? mv::util::SeverityLevel::Info : mv::util::SeverityLevel::Warning;
    _dataSummaryDescription = fullScan ? tr("Scanning every matrix value. This may take some time.") : tr("Estimating target type and sparsity from a bounded sample...");
    updateDataSummaryCard();

    const QPointer<H5ADImportDialog> guardedDialog(this);
    const auto loader = _loader;
    const auto scanResult = std::make_shared<H5ADMatrixScanResult>();
    auto workflow = std::make_unique<mv::workflow::WorkflowPlan>(fullScan ? tr("Scan H5AD data") : tr("Estimate H5AD element type"));
    workflow->addSequentialStage(fullScan ? tr("Scan matrix values") : tr("Sample matrix values"), [loader, scanResult, fullScan](const mv::workflow::WorkflowPlan::Job&, const mv::workflow::SharedWorkflowExecutionContext& context) {
        if (fullScan)
            *scanResult = loader->determineTargetElementType([context](const double progress) { context->setProgress(progress); });
        else
            *scanResult = loader->estimateTargetElementType();
    }, mv::workflow::WorkflowPlan::JobThreadAffinity::CurrentWorkerThread, 1);
    mv::workflow::WorkflowOptions options;
    options.cancellation.enabled = true;
    options.reporting.progress = fullScan;
    options.reporting.finishedNotification = false;
    auto future = mv::Application::getWorkflowPlanExecutor().execute(std::move(workflow), nullptr, options);
    future.onFinished(this, [guardedDialog, scanResult, fullScan](const mv::workflow::SharedWorkflowResult& result) {
        if (!guardedDialog)
            return;

        guardedDialog->_storageTypeAction.setAnalysisRunning(false);
        guardedDialog->_analysisRunning = false;
        if (guardedDialog->_dimensionStatisticsRequested)
            guardedDialog->calculateDimensionStatistics();
        guardedDialog->updateImportActionState();
        if (!result || result->getStatus() != mv::workflow::WorkflowResultBase::Status::Success || scanResult->recommendedTypeIndex < 0)
        {
            guardedDialog->updatePrecisionCheck(mv::util::SeverityLevel::Warning, guardedDialog->tr("The target element type could not be analyzed from this file."));
            guardedDialog->_dataSummarySeverity = mv::util::SeverityLevel::Warning;
            guardedDialog->_dataSummaryDescription = guardedDialog->tr("The data summary could not be determined.");
            guardedDialog->updateDataSummaryCard();
            return;
        }

        guardedDialog->_recommendedTypeIndex = scanResult->recommendedTypeIndex;
        guardedDialog->_fullScanComplete = fullScan;
        guardedDialog->_storageTypeAction.setEstimateAvailable(!fullScan);
        guardedDialog->_storageTypeAction.setRecommendedTypeIndex(scanResult->recommendedTypeIndex);
        guardedDialog->updateImportChecks();
        const auto selectedType = scanResult->recommendedTypeIndex - 3;
        if (!fullScan && scanResult->sparsityAvailable)
        {
            const auto zeroPercent = 100.0 * scanResult->zeroFraction;
            const auto typeName = guardedDialog->_storageTypeAction.getTypeAction().getCurrentText();
            const auto description = scanResult->sparseInput ?
                guardedDialog->tr("Estimated type: %1. About %2% zeros; sample: %3 stored values (%4 total entries).")
                    .arg(typeName, QString::number(zeroPercent, 'f', 2)).arg(scanResult->analyzedValueCount).arg(scanResult->storedEntryCount) :
                guardedDialog->tr("Estimated type: %1. About %2% zeros from a sample of %3 values.")
                    .arg(typeName, QString::number(zeroPercent, 'f', 2)).arg(scanResult->analyzedValueCount);
            guardedDialog->_dataSummarySeverity = mv::util::SeverityLevel::Warning;
            guardedDialog->_dataSummaryDescription = description;
            guardedDialog->updateDataSummaryCard();
        }
        else if (fullScan)
        {
            QString summary = guardedDialog->tr("Type: %1.").arg(guardedDialog->_storageTypeAction.getTypeAction().getCurrentText());
            if (scanResult->rangeAvailable)
                summary += guardedDialog->tr(" Finite range: %1 to %2.").arg(QString::number(scanResult->minimum, 'g', 8), QString::number(scanResult->maximum, 'g', 8));
            if (scanResult->sparsityAvailable)
                summary += guardedDialog->tr("\nZero positions: %1%.").arg(QString::number(100.0 * scanResult->zeroFraction, 'f', 2));
            if (scanResult->sparseInput)
                summary += guardedDialog->tr(" Stored entries: %1 of %2.").arg(scanResult->storedEntryCount).arg(scanResult->elementCount);
            guardedDialog->_dataSummarySeverity = mv::util::SeverityLevel::Info;
            guardedDialog->_dataSummaryDescription = summary;
            guardedDialog->updateDataSummaryCard();
        }
        else
        {
            guardedDialog->_dataSummarySeverity = mv::util::SeverityLevel::Warning;
            guardedDialog->_dataSummaryDescription = guardedDialog->tr("The bounded sample could not estimate sparsity.");
            guardedDialog->updateDataSummaryCard();
        }
        const auto exactScanConfirmsIntegerType = fullScan && isNarrowIntegerStorageType(selectedType);
        const auto precisionSeverity = isPotentiallyLossyStorageType(
            selectedType, guardedDialog->_sourceMayLosePrecision, exactScanConfirmsIntegerType) ?
                mv::util::SeverityLevel::Warning : mv::util::SeverityLevel::Info;
        const auto precisionDescription = exactScanConfirmsIntegerType ?
            guardedDialog->tr("The full scan confirmed that all values fit the recommended %1 type without truncation.").arg(guardedDialog->_storageTypeAction.getTypeAction().getCurrentText()) :
            fullScan ?
                guardedDialog->tr("The recommendation was determined by scanning all matrix values. Selecting a narrower type may still discard precision or truncate values.") :
                guardedDialog->tr("The recommendation is based on a bounded sample. Values outside the sample may require a wider type.");
        guardedDialog->updatePrecisionCheck(precisionSeverity, precisionDescription);
    });
}

void H5ADImportDialog::calculateDimensionStatistics()
{
    if (!_loader || _dimensionStatisticsExact || _dimensionStatisticsRunning)
        return;

    if (_analysisRunning)
    {
        _dimensionStatisticsRequested = true;
        _computeDimensionStatisticsAction.setText(tr("Queued…"));
        _computeDimensionStatisticsAction.setEnabled(false);
        if (_dimensionStatisticsStatusUpdate)
            _dimensionStatisticsStatusUpdate();
        return;
    }

    _dimensionStatisticsRequested = false;
    if (_dimensionStatisticsEstimated)
        scanFullDimensionStatistics();
    else
        runDimensionStatistics(false);
}

void H5ADImportDialog::scanFullDimensionStatistics()
{
	if (!_loader || _dimensionStatisticsExact || _dimensionStatisticsRunning || _analysisRunning)
        return;
	runDimensionStatistics(true);
}

void H5ADImportDialog::runDimensionStatistics(const bool fullScan)
{
	if (!_loader || _dimensionStatisticsRunning || _analysisRunning)
		return;

    _dimensionStatisticsRunning = true;
    _analysisRunning = true;
    _storageTypeAction.setAnalysisRunning(true);
	_computeDimensionStatisticsAction.setText(fullScan ? tr("Scanning…") : tr("Estimating…"));
    _computeDimensionStatisticsAction.setEnabled(false);
    if (_dimensionStatisticsStatusUpdate)
        _dimensionStatisticsStatusUpdate();
    updateImportActionState();

    const auto loader = _loader;
    const auto statistics = std::make_shared<std::vector<H5ADDimensionStatistics>>();
	const auto taskName = fullScan ? tr("Compute exact H5AD dimension statistics") : tr("Estimate H5AD dimension statistics");
    auto workflow = std::make_unique<mv::workflow::WorkflowPlan>(taskName);
	workflow->addSequentialStage(fullScan ? tr("Scan every observation") : tr("Sample matrix observations"), [loader, statistics, fullScan](const mv::workflow::WorkflowPlan::Job&, const mv::workflow::SharedWorkflowExecutionContext& context) {
		const auto progressCallback = [context](const double progress) {
            if (const auto task = context->getTask(); task && (task->isAboutToBeAborted() || task->isAborting() || task->isAborted()))
                throw std::runtime_error("H5AD dimension statistics scan canceled");
            context->setProgress(progress);
		};
		*statistics = fullScan ? loader->scanDimensionStatistics(progressCallback) : loader->estimateDimensionStatistics(progressCallback);
    }, mv::workflow::WorkflowPlan::JobThreadAffinity::CurrentWorkerThread, 1);

    mv::workflow::WorkflowOptions options;
    options.cancellation.enabled = true;
    options.reporting.finishedNotification = false;
    auto* task = new mv::Task(nullptr, taskName, mv::Task::GuiScopes{ mv::Task::GuiScope::None }, mv::Task::Status::Running, true);
	task->setProgressDescription(fullScan ? tr("Computing exact statistics across all observations") : tr("Estimating statistics from a bounded sample"));
    if (_taskNotification)
        _taskNotification(task);

    const QPointer<H5ADImportDialog> guardedDialog(this);
	std::thread([workflow = std::move(workflow), statistics, task, guardedDialog, options, fullScan]() mutable {
        mv::workflow::SharedWorkflowResult result;
        try
        {
            result = mv::Application::getWorkflowPlanExecutor().executeBlocking(std::move(workflow), task, options);
        }
        catch (...)
        {
            task->setFinished();
        }

		QMetaObject::invokeMethod(qApp, [guardedDialog, statistics, result, task, fullScan] {
            if (guardedDialog)
            {
                guardedDialog->_dimensionStatisticsRunning = false;
                guardedDialog->_analysisRunning = false;
                guardedDialog->_storageTypeAction.setAnalysisRunning(false);
				const auto statisticsSucceeded = result && result->getStatus() == mv::workflow::WorkflowResultBase::Status::Success && !statistics->empty();
				if (fullScan)
					guardedDialog->_dimensionStatisticsExact = statisticsSucceeded;
				else
					guardedDialog->_dimensionStatisticsEstimated = statisticsSucceeded;
				if (statisticsSucceeded)
                    guardedDialog->_dimensionSelectionAction.setStatistics(*statistics);
				if (statisticsSucceeded && !fullScan)
					mv::help().addNotification(
						guardedDialog->tr("Approximate dimension statistics"),
						guardedDialog->tr("Dimension rules are using approximate statistics estimated from a bounded sample. Use Compute exact statistics to scan every observation for more precise results."),
						mv::util::StyledIcon("circle-info"));
				guardedDialog->_computeDimensionStatisticsAction.setText(guardedDialog->_dimensionStatisticsExact ? guardedDialog->tr("Exact") : guardedDialog->_dimensionStatisticsEstimated ? guardedDialog->tr("Compute exact") : guardedDialog->tr("Estimate"));
                guardedDialog->_computeDimensionStatisticsAction.setEnabled(!guardedDialog->_dimensionStatisticsExact);
				guardedDialog->_computeDimensionStatisticsAction.setToolTip(guardedDialog->_dimensionStatisticsExact ? guardedDialog->tr("Exact statistics cover every observation.") : guardedDialog->_dimensionStatisticsEstimated ? guardedDialog->tr("Compute exact statistics to scan every observation.") : guardedDialog->tr("Estimate statistics from a bounded sample."));
                if (guardedDialog->_dimensionStatisticsStatusUpdate)
                    guardedDialog->_dimensionStatisticsStatusUpdate();
                guardedDialog->updateImportActionState();
                guardedDialog->updateDataSummaryCard();
            }
            QTimer::singleShot(30000, task, &QObject::deleteLater);
        }, Qt::QueuedConnection);
    }).detach();
}

void H5ADImportDialog::updateDataSummaryCard()
{
    mv::gui::MessageCardAction::ButtonActions buttonActions;
    if (_recommendedTypeIndex >= 0 && _storageTypeAction.getTypeAction().getCurrentIndex() != _recommendedTypeIndex)
        buttonActions.append({ tr("Reset type"), [this] { _storageTypeAction.setRecommendedTypeIndex(_recommendedTypeIndex); } });
    if (!_analysisRunning && !_fullScanComplete)
        buttonActions.append({ tr("Full scan"), [this] { analyzeTargetElementType(true); } });

    auto description = _dataSummaryDescription;
    if (!_precisionDescription.isEmpty())
        description += tr("\n\nPrecision: %1").arg(_precisionDescription);
    const auto severity = _dataSummarySeverity == mv::util::SeverityLevel::Warning || _precisionSeverity == mv::util::SeverityLevel::Warning
        ? mv::util::SeverityLevel::Warning
        : _dataSummarySeverity;
    _dataSummaryCheckAction.setMessage(severity, tr("Data summary"), description, buttonActions);
}

void H5ADImportDialog::updateObsmImportInfo(const QStringList& selectedMatrices)
{
    std::uint64_t totalBytes = 0;
    bool sizeAvailable = true;
    for (const auto& name : selectedMatrices)
    {
        if (!_optionalObjectsAction.isOptionSelected("obsm"))
            continue;

        const auto shape = _loader ? _loader->getObsmMatrixShape(name) : std::pair<std::uint64_t, std::uint64_t>{ 0, 0 };
        if (shape.second != 0 && shape.first > std::numeric_limits<std::uint64_t>::max() / shape.second)
        {
            sizeAvailable = false;
            break;
        }

        const auto elementCount = shape.first * shape.second;
        constexpr std::uint64_t estimatedElementSize = sizeof(float);
        if (elementCount > std::numeric_limits<std::uint64_t>::max() / estimatedElementSize || totalBytes > std::numeric_limits<std::uint64_t>::max() - elementCount * estimatedElementSize)
        {
            sizeAvailable = false;
            break;
        }
        totalBytes += elementCount * estimatedElementSize;
    }

    const auto description = !_optionalObjectsAction.isOptionSelected("obsm") || selectedMatrices.isEmpty() ?
        tr("No obsm matrices selected for import.") :
        tr("Selected obsm matrices have an estimated uncompressed size of %1. Dense storage may use additional working memory during import.").arg(sizeAvailable ? mv::util::getNoBytesHumanReadable(totalBytes) : tr("at least the maximum representable size"));
    _obsmMemoryInfoSeverity = sizeAvailable ? mv::util::SeverityLevel::Info : mv::util::SeverityLevel::Warning;
    _obsmMemoryInfoDescription = description;
    _obsmMemoryInfoAction.setMessage(_obsmMemoryInfoSeverity, tr("obsm memory estimate"), _obsmMemoryInfoDescription);
    updateMemoryCheck(_memoryCheckSeverity, _memoryCheckDescription, _memoryCheckOfferTiledStorage);
}

void H5ADImportDialog::updateMemoryCheck(const mv::util::SeverityLevel severity, const QString& description, const bool offerTiledStorage)
{
    _memoryCheckSeverity = severity;
    _memoryCheckDescription = description;
    _memoryCheckOfferTiledStorage = offerTiledStorage;

    mv::gui::MessageCardAction::ButtonActions buttonActions;
    if (offerTiledStorage)
        buttonActions.append({ tr("Use tiled storage"), [this] { _backendSelector.setBackendType("Tiled"); } });

    auto combinedDescription = description;
    if (!_obsmMemoryInfoDescription.isEmpty())
        combinedDescription += tr("\n\nOBSM memory estimate: %1").arg(_obsmMemoryInfoDescription);

    const auto combinedSeverity = severity == mv::util::SeverityLevel::Error || _obsmMemoryInfoSeverity == mv::util::SeverityLevel::Error
        ? mv::util::SeverityLevel::Error
        : severity == mv::util::SeverityLevel::Warning || _obsmMemoryInfoSeverity == mv::util::SeverityLevel::Warning
            ? mv::util::SeverityLevel::Warning
            : mv::util::SeverityLevel::Info;
    _memoryCheckAction.setMessage(combinedSeverity, tr("Memory"), combinedDescription, buttonActions);
}

void H5ADImportDialog::updatePrecisionCheck(const mv::util::SeverityLevel severity, const QString& description)
{
    _precisionSeverity = severity;
    _precisionDescription = description;
    updateDataSummaryCard();
}

QString H5ADImportDialog::backendType()
{
    return _backendSelector.getBackendType();
}

void H5ADImportDialog::configureObsmMatrices()
{
    if (!_loader || _obsmMatrices.isEmpty())
        return;

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Configure obsm matrices"));
    dialog.resize(700, 380);
    dialog.setMinimumSize(700, 380);
    auto* layout = new QVBoxLayout(&dialog);
    _obsmDialogMatrixAction.removeAllActions();
    _obsmDialogChecksAction.removeAllActions();
    _obsmMatrixImportAction.removeAllActions();
    _obsmDialogMatrixAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _obsmDialogChecksAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _obsmDialogMatrixAction.setShowLabels(false);
    _obsmDialogMatrixAction.setConfigurationFlag(mv::gui::WidgetAction::ConfigurationFlag::NoLabelInGroup, true);
    _obsmDialogChecksAction.setShowLabels(false);
    _obsmDialogChecksAction.setConfigurationFlag(mv::gui::WidgetAction::ConfigurationFlag::NoLabelInGroup, true);
    _obsmMatrixImportAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _obsmMatrixImportAction.setShowLabels(true);
    _obsmMatrixImportAction.setLabelSizingType(mv::gui::GroupAction::LabelSizingType::Fixed);
    _obsmMatrixImportAction.setLabelWidthFixed(120);
    _obsmDialogChecksAction.setExpanded(false);
    _obsmMatrixImportAction.setText(tr("obsm matrix import"));
    _obsmDialogMatrixAction.setText(tr("Matrix selection"));
    _obsmDialogChecksAction.setText(tr("Pre-flight checks"));
    _obsmDialogMatrixAction.addAction(&_obsmMatrixSelectionAction);
    _obsmDialogChecksAction.addAction(&_obsmMemoryInfoAction);
    _obsmMatrixImportAction.addAction(&_obsmDialogMatrixAction);
    _obsmMatrixImportAction.addAction(&_obsmDialogChecksAction);
    auto* preflightStretch = _obsmMatrixImportAction.addStretch(1);
    preflightStretch->setConfigurationFlag(mv::gui::WidgetAction::ConfigurationFlag::NoLabelInGroup);
    _obsmMatrixSelectionAction.setMatrices(_obsmMatrices, _selectedObsmMatrices, _obsmStorageTypes, _loader.get());
    connect(&_obsmMatrixSelectionAction, &ObsmMatrixSelectionAction::storageConfigurationRequested, this, &H5ADImportDialog::configureObsmMatrixStorage);
    connect(&_obsmMatrixSelectionAction, &ObsmMatrixSelectionAction::selectionChanged, &dialog, [this] {
        updateObsmImportInfo(_obsmMatrixSelectionAction.selectedMatrices());
    });
    auto* rootWidget = _obsmMatrixImportAction.createWidget(&dialog);
    layout->addWidget(rootWidget, 1);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    const auto result = dialog.exec();
    if (result != QDialog::Accepted)
        return;

    _selectedObsmMatrices.clear();
    _selectedObsmMatrices = _obsmMatrixSelectionAction.selectedMatrices();
    _obsmStorageTypes = _obsmMatrixSelectionAction.storageTypes();
    updateObsmImportInfo(_selectedObsmMatrices);
}

void H5ADImportDialog::configureObsClusterSets()
{
    if (_availableClusterSets.isEmpty())
        return;

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Configure obs cluster sets"));
    dialog.resize(620, 470);
    dialog.setMinimumSize(620, 470);

    auto* layout = new QVBoxLayout(&dialog);
    _clusterSetImportAction.removeAllActions();
    _clusterSetImportAction.setDefaultWidgetFlag(mv::gui::GroupAction::NoMargins);
    _clusterSetImportAction.setShowLabels(true);
    _clusterSetImportAction.setLabelSizingType(mv::gui::GroupAction::LabelSizingType::Fixed);
    _clusterSetImportAction.setLabelWidthFixed(140);
    _clusterSetImportAction.setText(tr("obs cluster-set import"));
    _clusterSetSelectionAction.setClusterSets(_availableClusterSets, _selectedClusterSets);
    _clusterSetDialogChecksAction.removeAllActions();
    _clusterSetDialogChecksAction.addAction(&_clusterSetCountInfoAction);
    _clusterSetImportAction.addAction(&_clusterSetSelectionAction);
    _clusterSetImportAction.addAction(&_clusterSetDialogChecksAction);
    auto* preflightStretch = _clusterSetImportAction.addStretch(1);
    preflightStretch->setConfigurationFlag(mv::gui::WidgetAction::ConfigurationFlag::NoLabelInGroup);
    updateClusterSetPreflightCheck();
    layout->addWidget(_clusterSetImportAction.createWidget(&dialog), 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted)
        return;

    _selectedClusterSets = _clusterSetSelectionAction.selectedClusterSets();
    _clusterSetSelectionConfigured = true;
}

void H5ADImportDialog::updateClusterSetPreflightCheck()
{
    const auto selectedClusterSets = _clusterSetSelectionAction.selectedClusterSets();
    std::uint64_t encodedCategoryCount = 0;
    std::size_t unavailableCount = 0;

    for (const auto& name : selectedClusterSets)
    {
        const auto info = _availableClusterSets.value(name);
        if (info.clusterCountAvailable)
            encodedCategoryCount += info.clusterCount;
        else
            ++unavailableCount;
    }

    QString description;
    if (selectedClusterSets.isEmpty())
        description = tr("No cluster sets are selected.");
    else if (unavailableCount == 0)
        description = tr("Selected cluster sets contain %1 encoded categories across %2 sets. Unused categories may not produce clusters.").arg(encodedCategoryCount).arg(selectedClusterSets.size());
    else if (encodedCategoryCount == 0)
        description = tr("The cluster count requires scanning values in %1 selected set(s).").arg(unavailableCount);
    else
        description = tr("Selected sets contain %1 encoded categories; the count for %2 set(s) requires scanning values. Unused categories may not produce clusters.").arg(encodedCategoryCount).arg(unavailableCount);

    _clusterSetCountInfoAction.setMessage(mv::util::SeverityLevel::Info, tr("Cluster count"), description);
}

void H5ADImportDialog::configureObsmMatrixStorage(const QString& matrixName, const std::uint64_t rows, const std::uint64_t columns, const mv::pointdata::storage::StorageBackendType storageType)
{
    const auto selectedTypeIndex = _storageTypeAction.getTypeAction().getCurrentIndex() - 3;
    const auto fallbackTypeIndex = selectedTypeIndex >= 0 ? selectedTypeIndex : (_recommendedTypeIndex >= 0 ? _recommendedTypeIndex : 0);
    const auto elementTypeIndex = static_cast<std::uint32_t>(_obsmElementTypes.value(matrixName, fallbackTypeIndex));

    if (storageType == mv::pointdata::storage::StorageBackendType::Dense)
    {
        auto configurationAction = std::make_unique<mv::gui::DenseStorageBackendConversionAction>(nullptr, rows, columns, elementTypeIndex);
        auto* configurationActionPtr = configurationAction.get();
        ::StorageBackendConfigurationDialog configurationDialog(std::move(configurationAction), ::StorageBackendConfigurationDialog::Purpose::Import, this);

        if (configurationDialog.exec() == QDialog::Accepted)
            if (const auto configuredTypeIndex = configurationActionPtr->getTargetElementTypeIndex())
                _obsmElementTypes.insert(matrixName, static_cast<int>(*configuredTypeIndex));

        return;
    }

    const auto configuration = _obsmTiledConfigurations.value(matrixName);
    const auto elementSize = PointData::getElementTypeSize(elementTypeIndex);
    auto configurationAction = std::make_unique<ObsmTiledStorageBackendConfigurationAction>(this, rows, columns, elementSize, configuration, _obsmTiledConfigurations.contains(matrixName), elementTypeIndex);
    auto* configurationActionPtr = configurationAction.get();
    ::StorageBackendConfigurationDialog configurationDialog(std::move(configurationAction), ::StorageBackendConfigurationDialog::Purpose::Import, this);

    if (configurationDialog.exec() == QDialog::Accepted)
    {
        _obsmTiledConfigurations.insert(matrixName, configurationActionPtr->getConfiguration());
        if (const auto configuredTypeIndex = configurationActionPtr->getTargetElementTypeIndex())
            _obsmElementTypes.insert(matrixName, static_cast<int>(*configuredTypeIndex));
    }
}

void H5ADImportDialog::configureTiledStorage()
{
    std::size_t elementSize = sizeof(float);
    switch (_storageTypeAction.getTypeAction().getCurrentIndex() - 3)
    {
        case 1: elementSize = 2; break;
        case 4: elementSize = 2; break;
        case 5: elementSize = 2; break;
        case 6: elementSize = 1; break;
        case 7: elementSize = 1; break;
        default: break;
    }

    const auto selectedColumns = static_cast<std::uint64_t>(_selectedDimensionsAction.selectedDimensions().size());
    auto configurationAction = std::make_unique<H5ADTiledStorageBackendConfigurationAction>(nullptr, _rows, selectedColumns, elementSize, _tiledConfiguration,
        _bucketingThreadCount, _stagingThreadCount, _rowChunkTileFactor, _stagingDirectory, _benchmarkDirectory, _benchmarkFilePath);
    auto* configurationActionPtr = configurationAction.get();
    StorageBackendConfigurationDialog dialog(std::move(configurationAction), StorageBackendConfigurationDialog::Purpose::Import, this);
    if (dialog.exec() != QDialog::Accepted)
        return;

    _tiledConfiguration = configurationActionPtr->getConfiguration();
    _bucketingThreadCount = configurationActionPtr->bucketingThreadCount();
    _stagingThreadCount = configurationActionPtr->stagingThreadCount();
    _rowChunkTileFactor = configurationActionPtr->chunkTileHeightFactor();
    _zstdCompressionLevel = _tiledConfiguration.tileCompressionLevel;
    _benchmarkDirectory = configurationActionPtr->benchmarkDirectory();
    _benchmarkFilePath = configurationActionPtr->benchmarkFilePath();
    updateImportChecks();
}

void H5ADImportDialog::selectDimensions()
{
    const auto previousSelection = _selectedDimensionsAction.selectedDimensions();
    const auto previousExclusions = _dimensionExclusions;
    const auto previousApplyExclusionList = _applyExclusionListAction.isChecked();

    QDialog dialog(this);
    dialog.setWindowTitle(tr("Select dimensions"));
    auto* layout = new QVBoxLayout(&dialog);

    auto* statisticsMessageAction = new mv::gui::MessageCardAction(&dialog);
    statisticsMessageAction->setDisplayMode(mv::gui::MessageCardAction::DisplayMode::Compact);
    auto* statisticsMessageWidget = statisticsMessageAction->createWidget(&dialog);
    const auto updateStatisticsStatus = [this, statisticsMessageAction] {
        auto description = QString();
        auto buttonActions = mv::gui::MessageCardAction::ButtonActions{};
        const auto triggerStatisticsAction = [this] { QTimer::singleShot(0, this, [this] { _computeDimensionStatisticsAction.trigger(); }); };
        const auto running = _dimensionStatisticsRunning || _dimensionStatisticsRequested;
        if (running)
        {
            const auto fullScan = _dimensionStatisticsEstimated;
            if (_dimensionStatisticsRequested && _analysisRunning)
                description = fullScan
                    ? tr("An exact scan is queued until the current analysis finishes.")
                    : tr("An estimate is queued until the current analysis finishes.");
            else
                description = fullScan
                    ? tr("Scanning every observation to compute exact statistics.")
                    : tr("Estimating statistics from a bounded sample.");
        }
        else if (_dimensionStatisticsExact)
            description = tr("Exact values were computed across every observation.");
        else if (_dimensionStatisticsEstimated)
        {
            description = tr("Approximate values from a bounded sample. Compute exact to scan every observation.");
            buttonActions.append({ tr("Compute exact"), triggerStatisticsAction });
        }
        else
        {
            description = tr("Not computed. Estimate from a bounded sample, or let a statistics rule start it automatically.");
            buttonActions.append({ tr("Estimate"), triggerStatisticsAction });
        }
        statisticsMessageAction->setMessage(mv::util::SeverityLevel::Info, tr("Dimension statistics"), description, buttonActions);
    };
    updateStatisticsStatus();
    _dimensionStatisticsStatusUpdate = updateStatisticsStatus;
    layout->addWidget(statisticsMessageWidget);
    connect(&_dimensionSelectionAction, &DimensionSelectionAction::statisticsChanged, &dialog, updateStatisticsStatus);

    auto* pipelineScroll = new QScrollArea(&dialog);
    pipelineScroll->setWidgetResizable(true);
    pipelineScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    pipelineScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto* pipelineContents = new QWidget(pipelineScroll);
    auto* pipelineLayout = new QHBoxLayout(pipelineContents);
    pipelineLayout->setContentsMargins(0, 0, 0, 0);
    pipelineLayout->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    pipelineScroll->setWidget(pipelineContents);
    layout->addWidget(pipelineScroll, 1);

    struct RefinementStep
    {
        QWidget* card = nullptr;
        QLabel* heading = nullptr;
        QComboBox* operation = nullptr;
        QComboBox* method = nullptr;
        QLineEdit* search = nullptr;
        QCheckBox* caseSensitive = nullptr;
        QDoubleSpinBox* threshold = nullptr;
        QSlider* standardDeviationSlider = nullptr;
        QWidget* standardDeviationSliderControls = nullptr;
        QLabel* standardDeviationSliderValue = nullptr;
        int savedStandardDeviationSliderValue = 0;
        std::vector<double> standardDeviationThresholds;
        QLabel* fileRuleStatus = nullptr;
        std::unordered_set<std::int32_t> fileDimensions;
        QString fileRuleSource;
        QTableView* table = nullptr;
        DimensionRefinementTableModel* tableModel = nullptr;
        QLabel* count = nullptr;
        QPushButton* addButton = nullptr;
        QPushButton* removeButton = nullptr;
        std::unordered_map<std::int32_t, bool> overrides;
        std::vector<std::int32_t> input;
        std::vector<std::int32_t> output;
    };

    std::vector<std::shared_ptr<RefinementStep>> steps;
    auto* importSummary = new QLabel(&dialog);
    std::vector<std::int32_t> allDimensions;
    allDimensions.reserve(static_cast<std::size_t>(_columns));
    for (std::uint64_t dimension = 0; dimension < _columns; ++dimension)
        allDimensions.push_back(static_cast<std::int32_t>(dimension));
    const auto& names = _dimensionNames;

    const auto saveRefinementSettings = [this, &steps] {
        _dimensionRefinementSettings.clear();
        _dimensionRefinementSettings.reserve(steps.size());
        for (const auto& step : steps)
        {
            DimensionRefinementSettings settings;
            settings.method = step->method->currentIndex();
            settings.operation = step->operation ? step->operation->currentIndex() : 0;
            settings.searchText = step->search->text();
            settings.caseSensitive = step->caseSensitive->isChecked();
            settings.threshold = step->threshold->value();
            settings.standardDeviationSliderValue = step->savedStandardDeviationSliderValue;
            settings.fileDimensions.assign(step->fileDimensions.cbegin(), step->fileDimensions.cend());
            std::sort(settings.fileDimensions.begin(), settings.fileDimensions.end());
            settings.fileRuleSource = step->fileRuleSource;
            settings.overrides = step->overrides;
            _dimensionRefinementSettings.push_back(std::move(settings));
        }
    };

    const auto refreshPipeline = [this, &steps, &allDimensions, &names, importSummary, saveRefinementSettings] {
        saveRefinementSettings();
        const auto evaluations = evaluateDimensionRefinementChain();
        const auto statistics = _dimensionSelectionAction.statistics();
        for (std::size_t stepIndex = 0; stepIndex < steps.size(); ++stepIndex)
        {
            auto& step = *steps[stepIndex];
            const auto& evaluation = evaluations[stepIndex];
            step.input = evaluation.input;
            step.output = evaluation.output;
            step.standardDeviationThresholds = evaluation.standardDeviationThresholds;
            if (step.standardDeviationSlider)
            {
                const QSignalBlocker blocker(step.standardDeviationSlider);
                step.standardDeviationSlider->setRange(0, static_cast<int>(step.standardDeviationThresholds.size()));
                step.standardDeviationSlider->setEnabled(!step.standardDeviationThresholds.empty());
                if (!step.standardDeviationThresholds.empty())
                    step.savedStandardDeviationSliderValue = std::min(step.savedStandardDeviationSliderValue, static_cast<int>(step.standardDeviationThresholds.size()));
                step.standardDeviationSlider->setValue(step.savedStandardDeviationSliderValue);
                const auto sliderValue = step.standardDeviationSlider->value();
                step.standardDeviationSliderValue->setText(sliderValue == 0
                    ? tr("All standard deviations")
                    : tr("Std. dev. ≥ %1").arg(step.standardDeviationThresholds[static_cast<std::size_t>(sliderValue - 1)], 0, 'g', 6));
            }
            const auto selectedCountText = step.output.size() == 1 ? tr("1 dimension selected") : tr("%1 dimensions selected").arg(step.output.size());
            const auto availableCountText = step.input.size() == 1 ? tr("1 dimension available") : tr("%1 dimensions available").arg(step.input.size());
            step.count->setText(tr("%1 (%2)").arg(selectedCountText, availableCountText));
            step.addButton->setEnabled(!step.output.empty());
            if (step.removeButton)
                step.removeButton->setEnabled(stepIndex > 0);
            {
                const auto scrollPosition = step.table->verticalScrollBar()->value();
                step.tableModel->setRows(step.input, names, statistics, step.output);
                step.table->verticalScrollBar()->setValue(scrollPosition);
            }
        }

        const auto finalSelection = evaluations.empty() ? allDimensions : evaluations.back().output;
        if (_selectedDimensionsAction.selectedDimensions() != finalSelection)
            _selectedDimensionsAction.selectDimensions(finalSelection);
        const auto loadCountText = finalSelection.size() == 1 ? tr("1 dimension will be loaded") : tr("%1 dimensions will be loaded").arg(finalSelection.size());
        const auto availableCountText = allDimensions.size() == 1 ? tr("1 dimension available") : tr("%1 dimensions available").arg(allDimensions.size());
        importSummary->setText(tr("%1 (%2)").arg(loadCountText, availableCountText));
    };

    const auto createStep = [this, &steps, &dialog, pipelineContents, pipelineLayout, refreshPipeline, saveRefinementSettings, updateStatisticsStatus](const bool firstStep) {
        auto* card = new QFrame(pipelineContents);
        card->setFrameShape(QFrame::StyledPanel);
        card->setFrameShadow(QFrame::Raised);
        card->setLineWidth(1);
        auto cardPalette = card->palette();
        auto cardBackground = cardPalette.color(QPalette::Window);
        cardBackground = cardBackground.lightness() < 128 ? cardBackground.lighter(112) : cardBackground.darker(108);
        cardPalette.setColor(QPalette::Window, cardBackground);
        card->setPalette(cardPalette);
        card->setAutoFillBackground(true);
        card->setMinimumWidth(400);
        card->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
        auto* cardLayout = new QVBoxLayout(card);
        auto* headingLayout = new QHBoxLayout();
        auto* heading = new QLabel(firstStep ? tr("Initial selection") : tr("Refinement %1").arg(steps.size()), card);
        headingLayout->addWidget(heading);
        headingLayout->addStretch(1);
        cardLayout->addLayout(headingLayout);

        auto* method = new QComboBox(card);
        method->addItems({ tr("All input dimensions"), tr("Dimension name contains"), tr("Dimension name starts with"), tr("Dimension name ends with"), tr("Mean at least"), tr("Mean at most"), tr("Std. dev. at least"), tr("Std. dev. at most"), tr("Std. dev. More/Less"), tr("Minimum at least"), tr("Maximum at most"), tr("Zero fraction at most"), tr("Not in exclusion list"), tr("No NaN values"), tr("In file") });
        auto* nameSearchControls = new QWidget(card);
        auto* nameSearchLayout = new QHBoxLayout(nameSearchControls);
        nameSearchLayout->setContentsMargins(0, 0, 0, 0);
        auto* search = new QLineEdit(nameSearchControls);
        search->setPlaceholderText(tr("Search dimension names…"));
        auto* clearSearchAction = search->addAction(mv::util::StyledIcon("times"), QLineEdit::TrailingPosition);
        clearSearchAction->setToolTip(tr("Clear search text"));
        clearSearchAction->setVisible(false);
        auto* caseSensitive = new QCheckBox(tr("Case sensitive"), nameSearchControls);
        caseSensitive->setToolTip(tr("Match uppercase and lowercase letters exactly."));
        nameSearchLayout->addWidget(search, 1);
        nameSearchLayout->addWidget(caseSensitive);
        auto* threshold = new QDoubleSpinBox(card);
        threshold->setRange(-1e12, 1e12);
        threshold->setDecimals(6);
        threshold->setValue(0.1);
        auto* table = new QTableView(card);
        auto* tableModel = new DimensionRefinementTableModel(table);
        auto* selectedFilter = new SelectedDimensionsProxyModel(table);
        selectedFilter->setSourceModel(tableModel);
        table->setModel(selectedFilter);
        table->setItemDelegateForColumn(2, new DimensionNameHighlightDelegate(table));
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        table->setAlternatingRowColors(true);
        table->verticalHeader()->setVisible(false);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
        table->setColumnWidth(0, 38);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
        table->setColumnWidth(1, 55);
        table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        for (int column = 3; column < 9; ++column)
        {
            table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::Fixed);
            table->setColumnWidth(column, column == 8 ? 90 : 82);
        }
        auto* standardDeviationSliderControls = new QWidget(card);
        auto* standardDeviationSliderLayout = new QHBoxLayout(standardDeviationSliderControls);
        standardDeviationSliderLayout->setContentsMargins(0, 0, 0, 0);
        auto* moreLabel = new QLabel(tr("More"), standardDeviationSliderControls);
        auto* standardDeviationSlider = new QSlider(Qt::Horizontal, standardDeviationSliderControls);
        standardDeviationSlider->setRange(0, 0);
        standardDeviationSlider->setEnabled(false);
        standardDeviationSlider->setToolTip(tr("Choose how many dimensions to retain by standard deviation. Move toward Less to keep only higher-variability dimensions."));
        auto* lessLabel = new QLabel(tr("Less"), standardDeviationSliderControls);
        standardDeviationSliderLayout->addWidget(moreLabel);
        standardDeviationSliderLayout->addWidget(standardDeviationSlider, 1);
        standardDeviationSliderLayout->addWidget(lessLabel);
        auto* standardDeviationSliderValue = new QLabel(tr("All standard deviations"), card);
        auto* fileRuleStatus = new QLabel(card);
        fileRuleStatus->setWordWrap(true);
        auto* count = new QLabel(card);
        auto* showSelectedOnly = new QCheckBox(tr("Show selected only"), card);
        showSelectedOnly->setToolTip(tr("Hide input dimensions that are not selected by this refinement."));
        auto* stepButtons = new QHBoxLayout();
        auto* addButton = new QPushButton(tr("Refine"), card);
        auto* removeButton = firstStep ? nullptr : new QPushButton(tr("Remove refinement"), card);
        if (removeButton)
            stepButtons->addWidget(removeButton);
        stepButtons->addWidget(addButton);
        cardLayout->addWidget(method);
        cardLayout->addWidget(nameSearchControls);
        cardLayout->addWidget(threshold);
        cardLayout->addWidget(standardDeviationSliderControls);
        cardLayout->addWidget(standardDeviationSliderValue);
        cardLayout->addWidget(fileRuleStatus);
        cardLayout->addWidget(table, 1);
        cardLayout->addWidget(showSelectedOnly);
        cardLayout->addWidget(count);
        cardLayout->addLayout(stepButtons);

        QComboBox* operation = nullptr;
        if (!firstStep)
        {
            operation = new QComboBox(pipelineContents);
            operation->addItems({ tr("Intersection"), tr("Union"), tr("Subtract") });
            operation->setToolTip(tr("Combine this rule's result with the previous refinement output."));
            operation->setMaximumWidth(125);
            pipelineLayout->addWidget(operation);
        }
        pipelineLayout->addWidget(card);
        auto step = std::make_shared<RefinementStep>();
        step->card = card;
        step->heading = heading;
        step->operation = operation;
        step->method = method;
        step->search = search;
        step->caseSensitive = caseSensitive;
        step->threshold = threshold;
        step->standardDeviationSlider = standardDeviationSlider;
        step->standardDeviationSliderControls = standardDeviationSliderControls;
        step->standardDeviationSliderValue = standardDeviationSliderValue;
        step->fileRuleStatus = fileRuleStatus;
        step->table = table;
        step->tableModel = tableModel;
        step->count = count;
        step->addButton = addButton;
        step->removeButton = removeButton;
        const auto settings = steps.size() < _dimensionRefinementSettings.size() ? _dimensionRefinementSettings[steps.size()] : DimensionRefinementSettings{};
        method->setCurrentIndex(qBound(0, settings.method, method->count() - 1));
        search->setText(settings.searchText);
        clearSearchAction->setVisible(!search->text().isEmpty());
        caseSensitive->setChecked(settings.caseSensitive);
        if (method->currentIndex() == 11)
            threshold->setRange(0.0, 1.0);
        threshold->setValue(settings.threshold);
        step->savedStandardDeviationSliderValue = std::max(0, settings.standardDeviationSliderValue);
        step->fileDimensions.insert(settings.fileDimensions.cbegin(), settings.fileDimensions.cend());
        step->fileRuleSource = settings.fileRuleSource;
        if (operation)
            operation->setCurrentIndex(qBound(0, settings.operation, operation->count() - 1));
        step->overrides = settings.overrides;
        steps.push_back(step);
        tableModel->setNameFilter(search->text(), method->currentIndex(), caseSensitive->isChecked());
        nameSearchControls->setVisible(method->currentIndex() >= 1 && method->currentIndex() <= 3);
        threshold->setVisible((method->currentIndex() >= 4 && method->currentIndex() <= 7) || (method->currentIndex() >= 9 && method->currentIndex() <= 11));
        standardDeviationSliderControls->setVisible(method->currentIndex() == 8);
        standardDeviationSliderValue->setVisible(method->currentIndex() == 8);
        const auto updateFileRuleStatus = [step, fileRuleStatus] {
            const auto isFileRule = step->method->currentIndex() == 14;
            fileRuleStatus->setVisible(isFileRule);
            if (!isFileRule)
                return;
            if (step->fileRuleSource.isEmpty())
                fileRuleStatus->setText(tr("No file loaded. Use Import selection or Import exclusions below."));
            else
                fileRuleStatus->setText(tr("File: %1 (%2 dimensions matched)").arg(QFileInfo(step->fileRuleSource).fileName()).arg(step->fileDimensions.size()));
        };
        updateFileRuleStatus();

        const auto updateStatisticColumns = [table](const int rule) {
            const auto showMean = rule >= 4 && rule <= 7;
            table->setColumnHidden(3, !showMean);
            table->setColumnHidden(4, rule != 6 && rule != 7 && rule != 8);
            table->setColumnHidden(5, rule != 9);
            table->setColumnHidden(6, rule != 10);
            table->setColumnHidden(7, rule != 11);
            table->setColumnHidden(8, rule != 13);
        };
        updateStatisticColumns(method->currentIndex());

        QObject::connect(method, qOverload<int>(&QComboBox::currentIndexChanged), card, [this, step, search, caseSensitive, nameSearchControls, threshold, tableModel, refreshPipeline, updateStatisticColumns, updateStatisticsStatus, updateFileRuleStatus](const int index) {
            nameSearchControls->setVisible(index >= 1 && index <= 3);
            threshold->setVisible((index >= 4 && index <= 7) || (index >= 9 && index <= 11));
            step->standardDeviationSliderControls->setVisible(index == 8);
            step->standardDeviationSliderValue->setVisible(index == 8);
            updateFileRuleStatus();
            updateStatisticColumns(index);
            tableModel->setNameFilter(search->text(), index, caseSensitive->isChecked());
            step->overrides.clear();
            if (index == 11)
                threshold->setRange(0.0, 1.0);
            else
                threshold->setRange(-1e12, 1e12);
            refreshPipeline();
            if (((index >= 4 && index <= 11) || index == 13) && !_dimensionStatisticsEstimated && !_dimensionStatisticsExact)
            {
                calculateDimensionStatistics();
                updateStatisticsStatus();
            }
        });
        QObject::connect(search, &QLineEdit::textChanged, card, [step, tableModel, method, refreshPipeline] {
            tableModel->setNameFilter(step->search->text(), method->currentIndex(), step->caseSensitive->isChecked());
            step->overrides.clear();
            refreshPipeline();
        });
        QObject::connect(search, &QLineEdit::textChanged, card, [clearSearchAction](const QString& text) {
            clearSearchAction->setVisible(!text.isEmpty());
        });
        QObject::connect(clearSearchAction, &QAction::triggered, search, &QLineEdit::clear);
        QObject::connect(caseSensitive, &QCheckBox::toggled, card, [step, tableModel, method, refreshPipeline] {
            tableModel->setNameFilter(step->search->text(), method->currentIndex(), step->caseSensitive->isChecked());
            step->overrides.clear();
            refreshPipeline();
        });
        QObject::connect(showSelectedOnly, &QCheckBox::toggled, selectedFilter, &SelectedDimensionsProxyModel::setShowSelectedOnly);
        QObject::connect(threshold, qOverload<double>(&QDoubleSpinBox::valueChanged), card, [step, refreshPipeline] { step->overrides.clear(); refreshPipeline(); });
        QObject::connect(standardDeviationSlider, &QSlider::valueChanged, card, [step, refreshPipeline](const int value) {
            step->savedStandardDeviationSliderValue = value;
            step->overrides.clear();
            refreshPipeline();
        });
        if (operation)
            QObject::connect(operation, qOverload<int>(&QComboBox::currentIndexChanged), card, [step, refreshPipeline] { step->overrides.clear(); refreshPipeline(); });
        QObject::connect(tableModel, &QAbstractItemModel::dataChanged, card, [step, refreshPipeline](const QModelIndex& topLeft, const QModelIndex&, const QList<int>& roles) {
            if (topLeft.column() != 0 || !roles.contains(Qt::CheckStateRole))
                return;
            const auto sourceIndex = step->tableModel->sourceIndex(topLeft.row());
            const auto selected = step->tableModel->data(topLeft, Qt::CheckStateRole).toInt() == Qt::Checked;
            step->overrides[sourceIndex] = selected;
            refreshPipeline();
        });
        if (!firstStep)
            QObject::connect(removeButton, &QPushButton::clicked, card, [step, refreshPipeline, saveRefinementSettings, stepsPtr = &steps] {
                step->card->deleteLater();
                if (step->operation)
                    step->operation->deleteLater();
                stepsPtr->erase(std::remove(stepsPtr->begin(), stepsPtr->end(), step), stepsPtr->end());
                for (std::size_t index = 0; index < stepsPtr->size(); ++index)
                    (*stepsPtr)[index]->heading->setText(index == 0 ? tr("Initial selection") : tr("Refinement %1").arg(index));
                saveRefinementSettings();
                refreshPipeline();
            });
        return step;
    };

    const auto restoredStepCount = std::max<std::size_t>(1, _dimensionRefinementSettings.size());
    for (std::size_t index = 0; index < restoredStepCount; ++index)
        createStep(index == 0);
    const auto scrollToCard = [&dialog, pipelineScroll](QWidget* card) {
        QTimer::singleShot(0, &dialog, [pipelineScroll, card] {
            pipelineScroll->ensureWidgetVisible(card, 12, 0);
            QTimer::singleShot(0, pipelineScroll, [pipelineScroll] {
                auto* horizontalScrollBar = pipelineScroll->horizontalScrollBar();
                horizontalScrollBar->setValue(horizontalScrollBar->maximum());
            });
        });
    };
    std::function<void()> addStep;
    addStep = [createStep, refreshPipeline, scrollToCard, &dialog, &addStep] {
        auto step = createStep(false);
        QObject::connect(step->addButton, &QPushButton::clicked, &dialog, addStep);
        refreshPipeline();
        step->method->setFocus(Qt::OtherFocusReason);
        scrollToCard(step->card);
    };
    for (const auto& step : steps)
        connect(step->addButton, &QPushButton::clicked, &dialog, addStep);
    connect(&_dimensionSelectionAction, &DimensionSelectionAction::statisticsChanged, &dialog, refreshPipeline);

    layout->addWidget(importSummary);
    layout->addSpacing(20);

    refreshPipeline();
    _dimensionPipelineAddFileRule = [createStep, refreshPipeline, scrollToCard, &dialog, &addStep](const std::vector<std::int32_t>& fileDimensions, const bool isExclusion, const QString& filePath) {
        auto step = createStep(false);
        step->method->setCurrentIndex(14);
        step->operation->setCurrentIndex(isExclusion ? 2 : 0);
        step->fileDimensions = std::unordered_set<std::int32_t>(fileDimensions.cbegin(), fileDimensions.cend());
        step->fileRuleSource = filePath;
        step->overrides.clear();
        step->fileRuleStatus->setText(tr("File: %1 (%2 dimensions matched)").arg(QFileInfo(filePath).fileName()).arg(step->fileDimensions.size()));
        step->fileRuleStatus->setVisible(true);
        QObject::connect(step->addButton, &QPushButton::clicked, &dialog, addStep);
        refreshPipeline();
        step->method->setFocus(Qt::OtherFocusReason);
        scrollToCard(step->card);
    };
    const auto hasStatisticalRule = std::any_of(steps.cbegin(), steps.cend(), [](const auto& step) {
        const auto method = step->method->currentIndex();
        return (method >= 4 && method <= 11) || method == 13;
    });
    if (hasStatisticalRule && !_dimensionStatisticsEstimated && !_dimensionStatisticsExact)
    {
        calculateDimensionStatistics();
        updateStatisticsStatus();
    }
    scrollToCard(steps.back()->card);

    auto* buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttonBox, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttonBox, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto* buttonRow = new QHBoxLayout();
    QPushButton footerButtonSizeHint(_importDimensionSelectionAction.text(), &dialog);
    footerButtonSizeHint.hide();
    const auto footerButtonHeight = footerButtonSizeHint.sizeHint().height();
    const auto createFooterActionButton = [&dialog, footerButtonHeight](QAction& action) {
        auto* button = new QPushButton(&dialog);
        button->setFixedHeight(footerButtonHeight);
        button->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);

        auto* buttonLayout = new QHBoxLayout(button);
        buttonLayout->setContentsMargins(8, 1, 8, 1);
        buttonLayout->setSpacing(0);

        auto* textLabel = new QLabel(button);
        textLabel->setForegroundRole(QPalette::ButtonText);
        textLabel->setAttribute(Qt::WA_TransparentForMouseEvents);

        buttonLayout->addWidget(textLabel);
        buttonLayout->setAlignment(Qt::AlignCenter);

        auto* actionPointer = &action;
        const auto updateButton = [button, buttonLayout, textLabel, actionPointer] {
            const auto enabled = actionPointer->isEnabled();
            textLabel->setText(actionPointer->text());
            textLabel->setEnabled(enabled);
            button->setToolTip(actionPointer->toolTip());
            button->setAccessibleName(actionPointer->text());
            button->setAccessibleDescription(actionPointer->toolTip());
            button->setEnabled(enabled);
            button->setVisible(actionPointer->isVisible());
            button->setMinimumWidth(buttonLayout->sizeHint().width() + 2 * button->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, nullptr, button));
        };
        updateButton();
        connect(actionPointer, &QAction::changed, button, updateButton);
        connect(button, &QPushButton::clicked, button, [actionPointer] { actionPointer->trigger(); });
        return button;
    };
    auto* importSelectionButton = createFooterActionButton(_importDimensionSelectionAction);
    auto* exportSelectionButton = createFooterActionButton(_exportDimensionSelectionAction);
    auto* importExclusionsButton = createFooterActionButton(_importDimensionExclusionAction);
    const QIcon tutorialIcon = mv::util::StyledIcon("lightbulb");
    const QIcon guideIcon = mv::util::StyledIcon("circle-question");
    auto* helpButton = new QPushButton(&dialog);
    helpButton->setIcon(tutorialIcon);
    helpButton->setIconSize(QSize(12, 12));
    helpButton->setFixedSize(footerButtonHeight, footerButtonHeight);
    helpButton->setToolTip(tr("Click to learn how to choose dimensions."));
    helpButton->setAccessibleName(tr("Dimension selection help"));
    connect(helpButton, &QPushButton::clicked, &dialog, [this, &dialog, tutorialIcon, guideIcon] {
        const auto tutorialText = tr("<p><b>All dimensions are selected by default.</b> Use the checkboxes in the table to turn individual dimensions on or off. You can also choose a rule to select dimensions by name or by statistics such as mean, standard deviation, minimum, maximum, zero fraction, or missing values.</p>"
            "<p>To narrow or expand your selection further, click <b>Refine</b> and choose another rule. <b>Intersection</b> keeps matching dimensions that are already selected. <b>Union</b> adds matches from the full list of available dimensions. <b>Subtract</b> removes matches from the current selection. You can repeat this to apply several rules in order.</p>"
            "<p><b>Import selection</b> narrows the current selection to names in a text file. <b>Export selection</b> saves the current selection to a text file. <b>Import exclusions</b> removes names listed in a text file.</p>"
            "<p>Statistics are estimated from a sample when a statistics rule needs them. These estimates are approximate. Choose <b>Compute exact</b> to scan every observation and get exact values.</p>");
        QMessageBox guideDialog(&dialog);
        guideDialog.setWindowTitle(tr("How to choose dimensions"));
        guideDialog.setWindowIcon(tutorialIcon);
        guideDialog.setText(tutorialText);
        guideDialog.setIconPixmap(guideIcon.pixmap(QSize(32, 32)));
        guideDialog.exec();
    });
    buttonRow->addWidget(helpButton);
    buttonRow->addWidget(importSelectionButton);
    buttonRow->addWidget(exportSelectionButton);
    buttonRow->addWidget(importExclusionsButton);
    buttonRow->addStretch(1);
    buttonRow->addWidget(buttonBox);
    layout->addLayout(buttonRow);
    const auto* activeScreen = screen() ? screen() : QApplication::primaryScreen();
    const auto availableHeight = activeScreen ? activeScreen->availableGeometry().height() : 720;
    dialog.resize(1100, std::max(400, static_cast<int>(availableHeight * 0.60)));

    const auto dialogResult = dialog.exec();
    _dimensionStatisticsStatusUpdate = {};
    saveRefinementSettings();

    if (dialogResult != QDialog::Accepted)
    {
        _selectedDimensionsAction.selectDimensions(previousSelection);
        _dimensionExclusions = previousExclusions;
        _dimensionSelectionAction.setExclusionList(_dimensionExclusions);
        _applyExclusionListAction.setChecked(previousApplyExclusionList);
        _dimensionSelectionAction.setApplyExclusionList(previousApplyExclusionList);
    }
    _dimensionPipelineAddFileRule = {};

    updateDimensionSelectionStatus();
    updateImportActionState();
    updateImportChecks();
}

std::vector<H5ADImportDialog::DimensionRefinementEvaluation> H5ADImportDialog::evaluateDimensionRefinementChain()
{
    std::vector<std::int32_t> allDimensions;
    allDimensions.reserve(static_cast<std::size_t>(_columns));
    for (std::uint64_t dimension = 0; dimension < _columns; ++dimension)
        allDimensions.push_back(static_cast<std::int32_t>(dimension));

    const auto& names = _dimensionNames;
    const auto statistics = _dimensionSelectionAction.statistics();
    std::vector<DimensionRefinementEvaluation> evaluations;
    evaluations.reserve(_dimensionRefinementSettings.size());
    auto* upstream = &allDimensions;

    for (std::size_t stepIndex = 0; stepIndex < _dimensionRefinementSettings.size(); ++stepIndex)
    {
        auto& settings = _dimensionRefinementSettings[stepIndex];
        const auto operation = stepIndex == 0 ? 0 : settings.operation;
        DimensionRefinementEvaluation evaluation;
        evaluation.input = operation == 1 ? allDimensions : *upstream;

        for (const auto index : evaluation.input)
            if (index >= 0 && static_cast<std::size_t>(index) < statistics.size())
            {
                const auto& stat = statistics[static_cast<std::size_t>(index)];
                if (stat.available && stat.finiteValueCount > 0 && std::isfinite(stat.standardDeviation))
                    evaluation.standardDeviationThresholds.push_back(stat.standardDeviation);
            }
        std::sort(evaluation.standardDeviationThresholds.begin(), evaluation.standardDeviationThresholds.end());
        evaluation.standardDeviationThresholds.erase(std::unique(evaluation.standardDeviationThresholds.begin(), evaluation.standardDeviationThresholds.end()), evaluation.standardDeviationThresholds.end());

        auto sliderValue = 0;
        if (!evaluation.standardDeviationThresholds.empty())
        {
            settings.standardDeviationSliderValue = std::clamp(settings.standardDeviationSliderValue, 0, static_cast<int>(evaluation.standardDeviationThresholds.size()));
            sliderValue = settings.standardDeviationSliderValue;
        }

        const auto searchText = settings.searchText.trimmed();
        const auto caseSensitivity = settings.caseSensitive ? Qt::CaseSensitive : Qt::CaseInsensitive;
        const std::unordered_set<std::int32_t> fileDimensions(settings.fileDimensions.cbegin(), settings.fileDimensions.cend());
        std::vector<std::int32_t> filtered;
        filtered.reserve(evaluation.input.size());
        for (const auto index : evaluation.input)
        {
            if (index < 0 || static_cast<std::size_t>(index) >= names.size())
                continue;

            bool keep = false;
            const auto& name = names[static_cast<std::size_t>(index)];
            switch (settings.method)
            {
            case 0: keep = true; break;
            case 1: keep = searchText.isEmpty() || name.contains(searchText, caseSensitivity); break;
            case 2: keep = searchText.isEmpty() || name.startsWith(searchText, caseSensitivity); break;
            case 3: keep = searchText.isEmpty() || name.endsWith(searchText, caseSensitivity); break;
            case 8:
                keep = sliderValue == 0;
                if (!keep && static_cast<std::size_t>(index) < statistics.size())
                {
                    const auto& stat = statistics[static_cast<std::size_t>(index)];
                    keep = stat.available && stat.finiteValueCount > 0 &&
                        stat.standardDeviation >= evaluation.standardDeviationThresholds[static_cast<std::size_t>(sliderValue - 1)];
                }
                break;
            case 12: keep = !_dimensionExclusions.contains(name); break;
            case 14: keep = fileDimensions.count(index) != 0; break;
            default:
                if (static_cast<std::size_t>(index) < statistics.size())
                {
                    const auto& stat = statistics[static_cast<std::size_t>(index)];
                    const auto threshold = settings.threshold;
                    if (stat.available)
                        switch (settings.method)
                        {
                        case 4: keep = stat.finiteValueCount > 0 && stat.mean >= threshold; break;
                        case 5: keep = stat.finiteValueCount > 0 && stat.mean <= threshold; break;
                        case 6: keep = stat.finiteValueCount > 0 && stat.standardDeviation >= threshold; break;
                        case 7: keep = stat.finiteValueCount > 0 && stat.standardDeviation <= threshold; break;
                        case 9: keep = stat.finiteValueCount > 0 && stat.minimum >= threshold; break;
                        case 10: keep = stat.finiteValueCount > 0 && stat.maximum <= threshold; break;
                        case 11: keep = stat.finiteValueCount > 0 && stat.zeroFraction <= threshold; break;
                        case 13: keep = stat.nanCount == 0; break;
                        default: break;
                        }
                }
                break;
            }

            if (keep)
                filtered.push_back(index);
        }

        const std::unordered_set<std::int32_t> previous(upstream->cbegin(), upstream->cend());
        const std::unordered_set<std::int32_t> current(filtered.cbegin(), filtered.cend());
        evaluation.output.reserve(evaluation.input.size());
        for (const auto index : evaluation.input)
        {
            const auto wasSelected = previous.count(index) != 0;
            const auto matchesRule = current.count(index) != 0;
            bool selectedByRule = false;
            if (stepIndex == 0)
                selectedByRule = matchesRule;
            else
            {
                switch (operation)
                {
                case 0: selectedByRule = wasSelected && matchesRule; break;
                case 1: selectedByRule = wasSelected || matchesRule; break;
                case 2: selectedByRule = wasSelected && !matchesRule; break;
                default: break;
                }
            }

            const auto overrideSelection = settings.overrides.find(index);
            const auto isSelected = overrideSelection == settings.overrides.end() ? selectedByRule : overrideSelection->second;
            if (isSelected)
                evaluation.output.push_back(index);
        }

        evaluations.push_back(std::move(evaluation));
        upstream = &evaluations.back().output;
    }

    return evaluations;
}

void H5ADImportDialog::addFileDimensionRule(const std::vector<std::int32_t>& dimensions, const bool isExclusion, const QString& filePath)
{
    if (_dimensionRefinementSettings.empty())
        _dimensionRefinementSettings.emplace_back();

    DimensionRefinementSettings settings;
    settings.method = 14;
    settings.operation = isExclusion ? 2 : 0;
    settings.fileDimensions = dimensions;
    std::sort(settings.fileDimensions.begin(), settings.fileDimensions.end());
    settings.fileDimensions.erase(std::unique(settings.fileDimensions.begin(), settings.fileDimensions.end()), settings.fileDimensions.end());
    settings.fileRuleSource = filePath;
    _dimensionRefinementSettings.push_back(std::move(settings));

    const auto evaluations = evaluateDimensionRefinementChain();
    if (!evaluations.empty() && _selectedDimensionsAction.selectedDimensions() != evaluations.back().output)
        _selectedDimensionsAction.selectDimensions(evaluations.back().output);
}

void H5ADImportDialog::updateDimensionSelectionStatus()
{
    const auto selectedCount = static_cast<qulonglong>(_selectedDimensionsAction.selectedDimensions().size());
    const auto availableCount = static_cast<qulonglong>(_columns);
    _dimensionSelectionStatusAction.setString(_columns == 1
        ? tr("%1 of 1 dimension selected").arg(selectedCount)
        : tr("%1 of %2 dimensions selected").arg(selectedCount).arg(availableCount));
}

void H5ADImportDialog::importDimensionSelection()
{
    auto* fileDialog = new QFileDialog(this, tr("Import dimension selection"));
    fileDialog->setAcceptMode(QFileDialog::AcceptOpen);
    fileDialog->setFileMode(QFileDialog::ExistingFile);
    fileDialog->setNameFilter(tr("Text files (*.txt);;All files (*)"));
    connect(fileDialog, &QFileDialog::accepted, this, [this, fileDialog] {
        const auto files = fileDialog->selectedFiles();
        if (!files.isEmpty())
        {
            QFile file(files.first());
            if (file.open(QIODevice::ReadOnly | QIODevice::Text))
            {
                QHash<QString, std::size_t> requestedNameCounts;
                while (!file.atEnd())
                {
                    const auto name = QString::fromUtf8(file.readLine().trimmed());
                    if (!name.isEmpty())
                        ++requestedNameCounts[name];
                }

                std::vector<std::int32_t> selectedDimensions;
                QStringList unmatchedNames;
                for (auto iterator = requestedNameCounts.cbegin(); iterator != requestedNameCounts.cend(); ++iterator)
                {
                    const auto found = std::find(_dimensionNames.cbegin(), _dimensionNames.cend(), iterator.key());
                    if (found == _dimensionNames.cend())
                        unmatchedNames.append(iterator.key());
                }
                for (std::size_t dimension = 0; dimension < _dimensionNames.size(); ++dimension)
                {
                    auto requestedName = requestedNameCounts.find(_dimensionNames[dimension]);
                    if (requestedName != requestedNameCounts.end() && requestedName.value() > 0)
                    {
                        selectedDimensions.push_back(static_cast<std::int32_t>(dimension));
                        --requestedName.value();
                    }
                }

                if (_dimensionPipelineAddFileRule)
                    _dimensionPipelineAddFileRule(selectedDimensions, false, files.first());
                else
                    addFileDimensionRule(selectedDimensions, false, files.first());
                if (!unmatchedNames.isEmpty())
                    QMessageBox::warning(this, tr("Some dimensions were not found"), tr("The selection file contained %1 dimension name(s) that are not present in this matrix.").arg(unmatchedNames.size()));
            }
            else
                QMessageBox::warning(this, tr("Could not import selection"), tr("The selection file could not be opened."));
        }
        fileDialog->deleteLater();
    });
    connect(fileDialog, &QFileDialog::rejected, fileDialog, &QFileDialog::deleteLater);
    fileDialog->open();
}

void H5ADImportDialog::exportDimensionSelection()
{
    auto* fileDialog = new QFileDialog(this, tr("Export dimension selection"));
    fileDialog->setAcceptMode(QFileDialog::AcceptSave);
    fileDialog->setFileMode(QFileDialog::AnyFile);
    fileDialog->setDefaultSuffix(QStringLiteral("txt"));
    fileDialog->setNameFilter(tr("Text files (*.txt);;All files (*)"));
    connect(fileDialog, &QFileDialog::accepted, this, [this, fileDialog] {
        const auto files = fileDialog->selectedFiles();
        if (!files.isEmpty())
        {
            QFile file(files.first());
            if (file.open(QIODevice::WriteOnly | QIODevice::Text))
            {
                const auto selectedDimensions = _selectedDimensionsAction.selectedDimensions();
                for (const auto dimension : selectedDimensions)
                    if (dimension >= 0 && static_cast<std::size_t>(dimension) < _dimensionNames.size())
                    {
                        file.write(_dimensionNames[static_cast<std::size_t>(dimension)].toUtf8());
                        file.write("\n");
                    }
            }
            else
                QMessageBox::warning(this, tr("Could not export selection"), tr("The selection file could not be written."));
        }
        fileDialog->deleteLater();
    });
    connect(fileDialog, &QFileDialog::rejected, fileDialog, &QFileDialog::deleteLater);
    fileDialog->open();
}

void H5ADImportDialog::importDimensionExclusion()
{
    auto* fileDialog = new QFileDialog(this, tr("Import dimension exclusion list"));
    fileDialog->setAcceptMode(QFileDialog::AcceptOpen);
    fileDialog->setFileMode(QFileDialog::ExistingFile);
    fileDialog->setNameFilter(tr("Text files (*.txt);;All files (*)"));
    connect(fileDialog, &QFileDialog::accepted, this, [this, fileDialog] {
        const auto files = fileDialog->selectedFiles();
        if (!files.isEmpty())
        {
            QFile file(files.first());
            if (file.open(QIODevice::ReadOnly | QIODevice::Text))
            {
                QSet<QString> exclusionNames;
                while (!file.atEnd())
                {
                    const auto name = QString::fromUtf8(file.readLine().trimmed());
                    if (!name.isEmpty() && !exclusionNames.contains(name))
                        exclusionNames.insert(name);
                }

                std::vector<std::int32_t> excludedDimensions;
                excludedDimensions.reserve(_dimensionNames.size());
                for (std::size_t dimension = 0; dimension < _dimensionNames.size(); ++dimension)
                    if (exclusionNames.contains(_dimensionNames[dimension]))
                        excludedDimensions.push_back(static_cast<std::int32_t>(dimension));

                if (_dimensionPipelineAddFileRule)
                    _dimensionPipelineAddFileRule(excludedDimensions, true, files.first());
                else
                    addFileDimensionRule(excludedDimensions, true, files.first());
            }
            else
                QMessageBox::warning(this, tr("Could not import exclusions"), tr("The exclusion file could not be opened."));
        }
        fileDialog->deleteLater();
    });
    connect(fileDialog, &QFileDialog::rejected, fileDialog, &QFileDialog::deleteLater);
    fileDialog->open();
}

void H5ADImportDialog::updateImportActionState()
{
    _importAction.setEnabled(!_analysisRunning && !_denseMemoryLimitExceeded && !_datasetNameAction.getString().trimmed().isEmpty() && !_selectedDimensionsAction.selectedDimensions().empty());
}

void H5ADImportDialog::configureSparseStorage()
{
    auto selectedElementType = _storageTypeAction.getTypeAction().getCurrentIndex() - 3;
    if (selectedElementType < 0)
        selectedElementType = _recommendedTypeIndex >= 0 ? _recommendedTypeIndex : static_cast<int>(PointData::ElementTypeSpecifier::float32);

    const auto selectedColumns = static_cast<std::uint64_t>(_selectedDimensionsAction.selectedDimensions().size());
    auto configurationAction = std::make_unique<mv::gui::SparseStorageBackendConversionAction>(nullptr, _rows, selectedColumns,
        static_cast<std::uint32_t>(selectedElementType), false, 4, 128,
        _sparseConfiguration.storeRowCompressed, _sparseConfiguration.storeColumnCompressed);
    auto* configurationActionPtr = configurationAction.get();
    StorageBackendConfigurationDialog dialog(std::move(configurationAction), StorageBackendConfigurationDialog::Purpose::Import, this);
    if (dialog.exec() != QDialog::Accepted)
        return;

    const auto options = std::dynamic_pointer_cast<const mv::pointdata::storage::SparseStorageBackendConfiguration>(dialog.getConversionOptions());
    if (!options)
        return;

    _sparseConfiguration = *options;
    if (const auto elementType = configurationActionPtr->getTargetElementTypeIndex())
        _storageTypeAction.getTypeAction().setCurrentIndex(static_cast<std::int32_t>(*elementType) + 3);
    updateImportChecks();
}

void H5ADImportDialog::updateImportChecks()
{
    std::size_t elementSize = sizeof(float);
    switch (_storageTypeAction.getTypeAction().getCurrentIndex() - 3)
    {
        case 1: elementSize = 2; break; // bfloat16
        case 4: elementSize = 2; break; // int16
        case 5: elementSize = 2; break; // uint16
        case 6: elementSize = 1; break; // int8
        case 7: elementSize = 1; break; // uint8
        default: break; // Optimized, original, and 32-bit types use a conservative four-byte estimate.
    }

    const auto selectedStorageType = _storageTypeAction.getTypeAction().getCurrentIndex() - 3;
    const auto exactScanConfirmsSelectedType = _fullScanComplete &&
        _storageTypeAction.getTypeAction().getCurrentIndex() == _recommendedTypeIndex &&
        isNarrowIntegerStorageType(selectedStorageType);
    const auto precisionIsLossy = isPotentiallyLossyStorageType(
        selectedStorageType, _sourceMayLosePrecision, exactScanConfirmsSelectedType);
    const auto precisionSeverity = precisionIsLossy ? mv::util::SeverityLevel::Warning : mv::util::SeverityLevel::Info;
    const auto precisionDescription = exactScanConfirmsSelectedType ?
        tr("The full scan confirmed that all values fit the recommended %1 type without truncation.").arg(_storageTypeAction.getTypeAction().getCurrentText()) :
        precisionIsLossy ?
            tr("The selected type or source format may discard precision or truncate values. This can be irreversible; choose a wider type to preserve more information.") :
            tr("The selected element type does not introduce a known precision reduction for this source format.");
    updatePrecisionCheck(precisionSeverity, precisionDescription);

    const auto selectedColumns = static_cast<std::uint64_t>(_selectedDimensionsAction.selectedDimensions().size());
    bool hasMatrixEstimate = _rows > 0 && selectedColumns > 0;
    std::uint64_t matrixBytes = 0;
    if (hasMatrixEstimate && _rows <= std::numeric_limits<std::uint64_t>::max() / selectedColumns)
    {
        const auto elementCount = _rows * selectedColumns;
        if (elementCount <= std::numeric_limits<std::uint64_t>::max() / elementSize)
            matrixBytes = elementCount * elementSize;
        else
            hasMatrixEstimate = false;
    }
    else
    {
        hasMatrixEstimate = false;
    }

    const auto selectedBackend = backendType();
    const auto tiled           = selectedBackend == "Tiled";
    const auto dense           = selectedBackend == "Dense";
    const auto sparse          = selectedBackend == "Sparse";
    if (!hasMatrixEstimate)
    {
        _denseMemoryLimitExceeded = false;
        updateImportActionState();
        updateMemoryCheck(mv::util::SeverityLevel::Info, tr("The matrix size could not be estimated from the file dimensions."));
        return;
    }

    constexpr std::uint64_t denseRecommendationThreshold = std::uint64_t { 4 } * 1024 * 1024 * 1024;
    const auto& systemHardware = mv::util::HardwareSpec::getSystemHardwareSpec();
    const auto ramSpec = systemHardware.getHardwareComponentSpec<mv::util::RamComponentSpec>(QStringLiteral("RAM"));
    const auto installedRamBytes = ramSpec && ramSpec->isInitialized() ? ramSpec->getNumberOfBytes() : 0;
    const auto matrixSize = mv::util::getNoBytesHumanReadable(matrixBytes);
    std::uint64_t metadataBytes = 0;
    bool metadataEstimateComplete = true;
    for (const auto& name : _optionalObjectsAction.getSelectedOptions())
    {
        if (!_metadataSizeEstimates.contains(name) || metadataBytes > std::numeric_limits<std::uint64_t>::max() - _metadataSizeEstimates.value(name))
        {
            metadataEstimateComplete = false;
            continue;
        }

        metadataBytes += _metadataSizeEstimates.value(name);
    }

    std::uint64_t storageBytes = matrixBytes;
    bool storageEstimateAvailable = true;
    if (sparse)
    {
        const auto storeRows = _sparseConfiguration.storeRowCompressed && !_sparseConfiguration.columnCompressed;
        const auto storeColumns = _sparseConfiguration.storeColumnCompressed || _sparseConfiguration.columnCompressed;
        const auto rowPointerCount = storeRows && _rows < std::numeric_limits<std::uint64_t>::max() ? _rows + 1 : 0;
        const auto columnPointerCount = storeColumns && selectedColumns < std::numeric_limits<std::uint64_t>::max() ? selectedColumns + 1 : 0;
        const auto orientationCount = static_cast<std::uint64_t>(storeRows) + static_cast<std::uint64_t>(storeColumns);
        const auto pointerCountOverflow = rowPointerCount > std::numeric_limits<std::uint64_t>::max() - columnPointerCount;
        const auto pointerCount = pointerCountOverflow ? 0 : rowPointerCount + columnPointerCount;
        const auto bytesPerEntry = orientationCount * (sizeof(std::uint64_t) + elementSize) + sizeof(float);
        if (pointerCountOverflow || pointerCount == 0 || pointerCount > std::numeric_limits<std::uint64_t>::max() / sizeof(std::uint64_t) || bytesPerEntry == 0 ||
            _sparseMatrixInfo.storedEntryCount > (std::numeric_limits<std::uint64_t>::max() - pointerCount * sizeof(std::uint64_t)) / bytesPerEntry)
            storageEstimateAvailable = false;
        else
            storageBytes = _sparseMatrixInfo.storedEntryCount * bytesPerEntry + pointerCount * sizeof(std::uint64_t);
    }

    const auto combinedEstimateAvailable = storageEstimateAvailable && metadataBytes <= std::numeric_limits<std::uint64_t>::max() - storageBytes;
    const auto combinedBytes             = combinedEstimateAvailable ? storageBytes + metadataBytes : storageBytes;
    const auto metadataSize              = mv::util::getNoBytesHumanReadable(metadataBytes);
    const auto storageSize               = mv::util::getNoBytesHumanReadable(storageBytes);
    const auto combinedSize              = mv::util::getNoBytesHumanReadable(combinedBytes);
    const auto estimateQualifier         = metadataEstimateComplete && combinedEstimateAvailable ? QString() : tr(" at least");
    const auto safeMemoryBudgetBytes = installedRamBytes - installedRamBytes / 4;
    _denseMemoryLimitExceeded = (dense || sparse) && installedRamBytes > 0 && combinedBytes > safeMemoryBudgetBytes;
    updateImportActionState();
    const auto memorySummary = sparse ?
        tr("Sparse import working-memory estimate: %1. Selected metadata payload:%2 %3. Combined payload estimate:%2 %4. Values, indices, pointers, and a temporary conversion buffer are estimated; runtime allocations and metadata may add memory.")
            .arg(storageSize, estimateQualifier, metadataSize, combinedSize) :
        tr("Matrix (dense-equivalent): %1. Selected metadata payload:%2 %3. Combined payload estimate:%2 %4. This estimates uncompressed dataset bytes; runtime allocations, variable-length strings, tile cache, viewer, and derived data may add memory.")
            .arg(matrixSize, estimateQualifier, metadataSize, combinedSize);

    if (tiled)
    {
        updateMemoryCheck(mv::util::SeverityLevel::Info, memorySummary);
    }
    else if (_denseMemoryLimitExceeded)
    {
        const auto memoryDescription = tr("%1 The selected backend's lower-bound payload estimate exceeds the conservative memory budget of %2 (75% of installed RAM). Switch to tiled storage to continue.")
            .arg(memorySummary, mv::util::getNoBytesHumanReadable(safeMemoryBudgetBytes));
        updateMemoryCheck(mv::util::SeverityLevel::Error, memoryDescription, true);
    }
    else if (dense && combinedBytes > denseRecommendationThreshold)
    {
        const auto memoryDescription = tr("%1 Dense import may need additional working memory; tiled storage is recommended above 4 GiB.").arg(memorySummary);
        updateMemoryCheck(mv::util::SeverityLevel::Warning, memoryDescription, true);
    }
    else
    {
        updateMemoryCheck(mv::util::SeverityLevel::Info, memorySummary);
    }

}
