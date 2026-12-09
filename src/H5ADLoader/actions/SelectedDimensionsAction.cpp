#include "SelectedDimensionsAction.h"
#include "SelectedDimensionsTableModel.h"

#include <actions/WidgetActionWidget.h>

#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QVBoxLayout>

SelectedDimensionsAction::SelectedDimensionsAction(QObject* parent) :
    mv::gui::WidgetAction(parent, "Dimensions to import"),
    _model(std::make_unique<SelectedDimensionsTableModel>())
{
}

SelectedDimensionsAction::~SelectedDimensionsAction() = default;

void SelectedDimensionsAction::setDimensions(const std::uint32_t dimensionCount, const std::vector<QString>& dimensionNames, const std::vector<std::int32_t>& selectedDimensions)
{
    _dimensionCount = dimensionCount;
    _dimensionNames = dimensionNames;
    _model->setDimensions(dimensionCount, dimensionNames, selectedDimensions);
    emit selectedDimensionsChanged();
}

std::vector<std::int32_t> SelectedDimensionsAction::selectedDimensions() const
{
    return _model->dimensions();
}

void SelectedDimensionsAction::addDimensions(const std::vector<std::int32_t>& dimensions)
{
    _model->addDimensions(dimensions);
    if (_model->takeChanged())
        emit selectedDimensionsChanged();
}

void SelectedDimensionsAction::selectDimensions(const std::vector<std::int32_t>& dimensions)
{
    _model->setDimensions(_dimensionCount, _dimensionNames, dimensions);
    emit selectedDimensionsChanged();
}

void SelectedDimensionsAction::removeDimensions(const std::vector<std::int32_t>& dimensions)
{
    _model->removeDimensions(dimensions);
    if (_model->takeChanged())
        emit selectedDimensionsChanged();
}

void SelectedDimensionsAction::clearDimensions()
{
    removeDimensions(selectedDimensions());
}

void SelectedDimensionsAction::selectAllDimensions()
{
    std::vector<std::int32_t> all;
    all.reserve(_dimensionCount);
    for (std::uint32_t index = 0; index < _dimensionCount; ++index)
        all.push_back(static_cast<std::int32_t>(index));
    addDimensions(all);
}

QWidget* SelectedDimensionsAction::getWidget(QWidget* parent, const std::int32_t& widgetFlags)
{
    auto* widget = new mv::gui::WidgetActionWidget(parent, this, widgetFlags);
    auto* layout = new QVBoxLayout(widget);
    layout->setContentsMargins(0, 0, 0, 0);

    auto* search = new QLineEdit(widget);
    search->setPlaceholderText(tr("Search selected dimensions"));
    auto* table = new QTableView(widget);
    table->setObjectName(QStringLiteral("SelectedDimensionsTableView"));
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::ExtendedSelection);
    table->setAlternatingRowColors(true);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setDefaultSectionSize(22);
    table->setFixedHeight(300);
    auto* proxy = new QSortFilterProxyModel(table);
    proxy->setSourceModel(_model.get());
    proxy->setFilterKeyColumn(-1);
    proxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    proxy->setDynamicSortFilter(true);
    table->setModel(proxy);
    table->setSortingEnabled(true);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);

    auto* buttons = new QHBoxLayout();
    auto* clearAll = new QPushButton(tr("Clear all"), widget);
    auto* selectAll = new QPushButton(tr("Select all"), widget);
    buttons->addWidget(clearAll);
    buttons->addStretch(1);
    buttons->addWidget(selectAll);

    connect(search, &QLineEdit::textChanged, proxy, &QSortFilterProxyModel::setFilterFixedString);
    connect(clearAll, &QPushButton::clicked, this, &SelectedDimensionsAction::clearDimensions);
    connect(selectAll, &QPushButton::clicked, this, &SelectedDimensionsAction::selectAllDimensions);

    layout->addWidget(search);
    layout->addWidget(table, 1);
    layout->addLayout(buttons);
    return widget;
}
