#pragma once

#include <actions/WidgetAction.h>

#include <cstdint>
#include <memory>
#include <vector>

class SelectedDimensionsTableModel;
class QWidget;

/** @brief Displays and edits the committed H5AD dimensions that will be imported. */
class SelectedDimensionsAction final : public mv::gui::WidgetAction
{
    Q_OBJECT

public:
    explicit SelectedDimensionsAction(QObject* parent);
    ~SelectedDimensionsAction() override;

    /** Sets dimension names and restores the committed source-column indices. */
    void setDimensions(std::uint32_t dimensionCount, const std::vector<QString>& dimensionNames, const std::vector<std::int32_t>& selectedDimensions);

    /** Returns committed source-column indices in original matrix order. */
    std::vector<std::int32_t> selectedDimensions() const;

    /** Adds valid, previously uncommitted source-column indices. */
    void addDimensions(const std::vector<std::int32_t>& dimensions);

    /** Replaces the committed source-column indices. Invalid indices are ignored. */
    void selectDimensions(const std::vector<std::int32_t>& dimensions);

    /** Removes the specified source-column indices. */
    void removeDimensions(const std::vector<std::int32_t>& dimensions);

    /** Removes every committed dimension. */
    void clearDimensions();

    /** Commits every available dimension. */
    void selectAllDimensions();

signals:
    /** Emitted when the committed import selection changes. */
    void selectedDimensionsChanged();

protected:
    /** Creates the committed-dimension table and its removal controls. */
    QWidget* getWidget(QWidget* parent, const std::int32_t& widgetFlags) override;

private:
    std::unique_ptr<SelectedDimensionsTableModel> _model;
    std::uint32_t _dimensionCount = 0;
    std::vector<QString> _dimensionNames;
};
