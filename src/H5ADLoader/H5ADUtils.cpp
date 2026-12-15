#include "H5ADUtils.h"

#include "DataContainerInterface.h"

#include <CoreInterface.h>

#include <QDialogButtonBox>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMainWindow>
#include <QTextStream>
#include <QUuid>

#include <PointData/DimensionsPickerAction.h>
#include <PointData/storage/sparse/SparsePointsStorageBackend.h>
#include <PointData/storage/tiled/TiledPointsStorageBackend.h>
#include <util/BlobCodec.h>
#include <util/CodecRegistry.h>
#include <util/Serialization.h>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <atomic>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <list>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <time.h>
#endif

namespace H5AD
{
	using namespace mv;

	namespace
	{
		constexpr std::size_t tiledRowSize = 256;
		constexpr std::size_t tiledColumnSize = 256;

		bool isObservationPairMatrixName(QString name)
		{
			while (name.startsWith(QLatin1Char('/')))
				name.remove(0, 1);
			return name == QStringLiteral("obsp") || name.startsWith(QStringLiteral("obsp/"));
		}

		std::vector<std::uint64_t> buildCategoryRowOrder(const std::vector<std::int64_t>& categoryBySourceRow, const std::size_t categoryCount)
		{
			const auto getCategoryIndex = [categoryCount](const std::int64_t category) {
				if (category == -1)
					return categoryCount;
				if (category < 0 || static_cast<std::size_t>(category) >= categoryCount)
					throw std::runtime_error("Observation category code is outside the category labels");
				return static_cast<std::size_t>(category);
			};
			const auto rowCount = categoryBySourceRow.size();
			std::vector<std::uint64_t> counts(categoryCount + 1, 0);
			for (const auto category : categoryBySourceRow)
				++counts[getCategoryIndex(category)];

			std::vector<std::uint64_t> next(categoryCount + 1, 0);
			for (std::size_t category = 1; category < next.size(); ++category)
				next[category] = next[category - 1] + counts[category - 1];

			std::vector<std::uint64_t> rowOrder(rowCount);
			for (std::size_t sourceRow = 0; sourceRow < rowCount; ++sourceRow)
			{
				const auto category = getCategoryIndex(categoryBySourceRow[sourceRow]);
				rowOrder[static_cast<std::size_t>(next[category]++)] = static_cast<std::uint64_t>(sourceRow);
			}
			return rowOrder;
		}

		std::vector<std::uint64_t> buildCategoryRowOrder(const std::vector<QString>& labels)
		{
			QHash<QString, std::int64_t> categoryIndices;
			std::vector<std::int64_t> categoryBySourceRow;
			categoryBySourceRow.reserve(labels.size());
			for (const auto& label : labels)
			{
				auto category = categoryIndices.constFind(label);
				if (category == categoryIndices.cend())
				{
					const auto newIndex = static_cast<std::int64_t>(categoryIndices.size());
					categoryIndices.insert(label, newIndex);
					categoryBySourceRow.push_back(newIndex);
				}
				else
					categoryBySourceRow.push_back(category.value());
			}
			return buildCategoryRowOrder(categoryBySourceRow, static_cast<std::size_t>(categoryIndices.size()));
		}

		std::vector<QString> readCategoryLabels(H5::Group& group, const std::string& name)
		{
			std::vector<QString> labels;
			if (H5Utils::read_vector_string(group.openDataSet(name), labels))
				return labels;

			H5Utils::VectorHolder values;
			if (H5Utils::read_vector(group, name, values))
				values.visit([&labels](const auto& entries) {
					labels.reserve(entries.size());
					for (const auto value : entries)
						labels.push_back(QString::number(value));
				});
			return labels;
		}

		std::vector<std::uint64_t> createObservationRowOrder(H5::H5File& file, const QString& fieldName, const std::uint64_t expectedRows)
		{
			if (fieldName.isEmpty() || !file.nameExists("obs"))
				throw std::runtime_error("The selected observation order field is unavailable in obs");

			const auto components = fieldName.split('/', Qt::SkipEmptyParts);
			if (components.isEmpty())
				throw std::runtime_error("The selected observation order field has an invalid path");

			const auto obsType = file.getObjTypeByIdx([&file]() {
				for (hsize_t index = 0; index < file.getNumObjs(); ++index)
					if (file.getObjnameByIdx(index) == "obs")
						return index;
				return static_cast<hsize_t>(-1);
			}());
			if (obsType == H5G_DATASET)
			{
				std::map<std::string, std::vector<QVariant>> compound;
				const auto dataset = file.openDataSet("obs");
				if (!H5Utils::read_compound(dataset, compound))
					throw std::runtime_error("Unable to read the selected field from the obs table");
				const auto field = compound.find(components.last().toStdString());
				if (field == compound.cend() || field->second.size() != expectedRows)
					throw std::runtime_error("The selected obs field does not match the primary matrix rows");
				std::vector<QString> labels;
				labels.reserve(field->second.size());
				for (const auto& value : field->second)
					labels.push_back(value.toString());
				auto order = buildCategoryRowOrder(labels);
				return order;
			}
			if (obsType != H5G_GROUP)
				throw std::runtime_error("The selected observation order field is not stored in a supported obs table");

			auto group = file.openGroup("obs");
			for (int componentIndex = 0; componentIndex + 1 < components.size(); ++componentIndex)
				group = group.openGroup(components[componentIndex].toStdString());
			const auto name = components.last().toStdString();
			std::vector<std::int64_t> categoryCodes;
			std::vector<QString> categories;
			if (group.getObjTypeByIdx([&group, &name]() {
				for (hsize_t index = 0; index < group.getNumObjs(); ++index)
					if (group.getObjnameByIdx(index) == name)
						return index;
				return static_cast<hsize_t>(-1);
			}()) == H5G_GROUP)
			{
				auto categoryGroup = group.openGroup(name);
				if (!categoryGroup.nameExists("codes") || !categoryGroup.nameExists("categories") || !H5Utils::read_vector(categoryGroup, "codes", &categoryCodes))
					throw std::runtime_error("The selected obs category group has an unsupported encoding");
				categories = readCategoryLabels(categoryGroup, "categories");
			}
			else
			{
				auto dataset = group.openDataSet(name);
				if (H5Utils::read_vector_string(dataset, categories))
				{
					if (categories.size() != expectedRows)
						throw std::runtime_error("The selected obs field does not match the primary matrix rows");
					return buildCategoryRowOrder(categories);
				}

				const auto typeClass = dataset.getDataType().getClass();
				if ((typeClass != H5T_INTEGER && typeClass != H5T_ENUM && typeClass != H5T_FLOAT) || !dataset.attrExists("categories") || !group.nameExists("__categories"))
					throw std::runtime_error("The selected obs field is not a supported categorical column");
				if (typeClass == H5T_FLOAT)
				{
					std::vector<double> numericCodes;
					if (!H5Utils::read_vector(group, name, &numericCodes))
						throw std::runtime_error("Unable to read category codes for the selected obs field");
					categoryCodes.reserve(numericCodes.size());
					const auto int64Limit = std::ldexp(1.0, 63);
					for (const auto code : numericCodes)
					{
						if (!std::isfinite(code) || std::trunc(code) != code || code < -int64Limit || code >= int64Limit)
							throw std::runtime_error("The selected obs field contains a non-integer category code");
						categoryCodes.push_back(static_cast<std::int64_t>(code));
					}
				}
				else if (!H5Utils::read_vector(group, name, &categoryCodes))
					throw std::runtime_error("Unable to read category codes for the selected obs field");
				auto categoryGroup = group.openGroup("__categories");
				if (!categoryGroup.nameExists(name))
					throw std::runtime_error("Category labels for the selected obs field are unavailable");
				categories = readCategoryLabels(categoryGroup, name);
			}

			if (categoryCodes.size() != expectedRows)
				throw std::runtime_error("The selected obs category data does not match the primary matrix rows");
			auto order = buildCategoryRowOrder(categoryCodes, categories.size());
			return order;
		}

		std::uint64_t getH5ADObservationCount(H5::H5File& file)
		{
			if (!file.nameExists("X"))
				return 0;
			const auto objectIndex = [&file]() {
				for (hsize_t index = 0; index < file.getNumObjs(); ++index)
					if (file.getObjnameByIdx(index) == "X")
						return index;
				return static_cast<hsize_t>(-1);
			}();
			if (file.getObjTypeByIdx(objectIndex) == H5G_DATASET)
			{
				const auto dataset = file.openDataSet("X");
				const auto space = dataset.getSpace();
				if (space.getSimpleExtentNdims() != 2)
					return 0;
				hsize_t shape[2] = {};
				space.getSimpleExtentDims(shape);
				return shape[0];
			}
			if (file.getObjTypeByIdx(objectIndex) == H5G_GROUP)
			{
				auto group = file.openGroup("X");
				if (group.attrExists("shape"))
				{
					auto attribute = group.openAttribute("shape");
					const auto space = attribute.getSpace();
					if (space.getSimpleExtentNdims() == 1 && space.getSimpleExtentNpoints() == 2)
					{
						hsize_t shape[2] = {};
						attribute.read(H5::PredType::NATIVE_HSIZE, shape);
						return shape[0];
					}
				}
				if (group.nameExists("indptr"))
				{
					const auto indptr = group.openDataSet("indptr");
					const auto count = indptr.getSpace().getSimpleExtentNpoints();
					return count > 0 ? static_cast<std::uint64_t>(count - 1) : 0;
				}
			}
			return 0;
		}

		template<typename T>
		void reorderObservationRows(std::vector<T>& values, const std::uint64_t rows, const std::uint64_t columns, const std::vector<std::uint64_t>& rowOrder)
		{
			if (rowOrder.empty() || values.empty())
				return;
			if (rowOrder.size() != rows || rows * columns != values.size())
				throw std::runtime_error("Observation-aligned metadata does not match the selected row order");

			std::vector<std::uint8_t> visited(static_cast<std::size_t>(rows), 0);
			for (const auto sourceRow : rowOrder)
			{
				if (sourceRow >= rows)
					throw std::out_of_range("Observation row order contains an invalid source row");
				if (visited[static_cast<std::size_t>(sourceRow)])
					throw std::runtime_error("Observation row order contains duplicate source rows");
				visited[static_cast<std::size_t>(sourceRow)] = 1;
			}
			std::fill(visited.begin(), visited.end(), 0);
			std::vector<T> rowBuffer(static_cast<std::size_t>(columns));
			for (std::uint64_t startRow = 0; startRow < rows; ++startRow)
			{
				if (visited[static_cast<std::size_t>(startRow)])
					continue;
				std::move(values.begin() + static_cast<std::ptrdiff_t>(startRow * columns), values.begin() + static_cast<std::ptrdiff_t>((startRow + 1) * columns), rowBuffer.begin());
				auto destinationRow = startRow;
				while (true)
				{
					visited[static_cast<std::size_t>(destinationRow)] = 1;
					const auto sourceRow = rowOrder[static_cast<std::size_t>(destinationRow)];
					if (sourceRow == startRow)
					{
						std::move(rowBuffer.begin(), rowBuffer.end(), values.begin() + static_cast<std::ptrdiff_t>(destinationRow * columns));
						break;
					}
					std::move(values.begin() + static_cast<std::ptrdiff_t>(sourceRow * columns), values.begin() + static_cast<std::ptrdiff_t>((sourceRow + 1) * columns), values.begin() + static_cast<std::ptrdiff_t>(destinationRow * columns));
					destinationRow = sourceRow;
				}
			}
		}

		template<typename T>
		void reorderObservationColumns(std::vector<T>& values, const std::uint64_t rows, const std::uint64_t columns, const std::vector<std::uint64_t>& columnOrder)
		{
			if (columnOrder.empty() || values.empty())
				return;
			if (columnOrder.size() != columns || rows * columns != values.size())
				throw std::runtime_error("Observation-pair metadata does not match the selected row order");

			std::vector<std::uint8_t> visited(static_cast<std::size_t>(columns), 0);
			for (const auto sourceColumn : columnOrder)
			{
				if (sourceColumn >= columns)
					throw std::out_of_range("Observation-pair column order contains an invalid source column");
				if (visited[static_cast<std::size_t>(sourceColumn)])
					throw std::runtime_error("Observation-pair column order contains duplicate source columns");
				visited[static_cast<std::size_t>(sourceColumn)] = 1;
			}
			std::fill(visited.begin(), visited.end(), 0);
			std::vector<T> columnBuffer(1);
			for (std::uint64_t row = 0; row < rows; ++row)
			{
				std::fill(visited.begin(), visited.end(), 0);
				for (std::uint64_t startColumn = 0; startColumn < columns; ++startColumn)
				{
					if (visited[static_cast<std::size_t>(startColumn)])
						continue;
					const auto rowOffset = static_cast<std::size_t>(row * columns);
					columnBuffer[0] = std::move(values[rowOffset + static_cast<std::size_t>(startColumn)]);
					auto destinationColumn = startColumn;
					while (true)
					{
						visited[static_cast<std::size_t>(destinationColumn)] = 1;
						const auto sourceColumn = columnOrder[static_cast<std::size_t>(destinationColumn)];
						if (sourceColumn == startColumn)
						{
							values[rowOffset + static_cast<std::size_t>(destinationColumn)] = std::move(columnBuffer[0]);
							break;
						}
						values[rowOffset + static_cast<std::size_t>(destinationColumn)] = std::move(values[rowOffset + static_cast<std::size_t>(sourceColumn)]);
						destinationColumn = sourceColumn;
					}
				}
			}
		}

		void reorderClusterIndices(std::map<QString, std::vector<unsigned>>& categories, const std::vector<std::uint64_t>& sourceToDestination)
		{
			if (sourceToDestination.empty())
				return;
			for (auto& [name, rows] : categories)
			{
				for (auto& row : rows)
				{
					if (row >= sourceToDestination.size())
						throw std::out_of_range("Categorical obs row index is out of range");
					row = static_cast<unsigned>(sourceToDestination[row]);
				}
				std::sort(rows.begin(), rows.end());
			}
		}

		template<typename Value, typename Pointer>
		void reorderSparseCsrRows(std::vector<std::uint64_t>& indices, std::vector<Pointer>& rowPointers, std::vector<Value>& values, const std::vector<std::uint64_t>& rowOrder)
		{
			if (rowOrder.empty())
				return;
			if (rowPointers.size() != rowOrder.size() + 1 || indices.size() != values.size())
				throw std::runtime_error("Sparse matrix arrays do not match the selected observation order");

			std::vector<std::uint64_t> reorderedIndices;
			std::vector<Pointer> reorderedPointers(rowPointers.size(), 0);
			std::vector<Value> reorderedValues;
			reorderedIndices.reserve(indices.size());
			reorderedValues.reserve(values.size());
			for (std::size_t destinationRow = 0; destinationRow < rowOrder.size(); ++destinationRow)
			{
				const auto sourceRow = rowOrder[destinationRow];
				const auto first = static_cast<std::size_t>(rowPointers.at(static_cast<std::size_t>(sourceRow)));
				const auto last = static_cast<std::size_t>(rowPointers.at(static_cast<std::size_t>(sourceRow + 1)));
				if (last < first || last > values.size())
					throw std::runtime_error("Sparse matrix row pointers are invalid");
				for (auto entry = first; entry < last; ++entry)
				{
					reorderedIndices.push_back(indices[entry]);
					reorderedValues.push_back(std::move(values[entry]));
				}
				reorderedPointers[destinationRow + 1] = static_cast<Pointer>(reorderedIndices.size());
			}
		indices = std::move(reorderedIndices);
		rowPointers = std::move(reorderedPointers);
		values = std::move(reorderedValues);
		}

		class StripWorkerPool
		{
		public:
			explicit StripWorkerPool(const std::size_t workerCount)
			{
				_workers.reserve(workerCount);
				for (std::size_t workerIndex = 0; workerIndex < workerCount; ++workerIndex)
					_workers.emplace_back([this]() {
						while (true)
						{
							std::function<void()> job;
							{
								std::unique_lock lock(_mutex);
								_condition.wait(lock, [this]() { return _stopping || !_jobs.empty(); });
								if (_stopping && _jobs.empty())
									return;
								job = std::move(_jobs.front());
								_jobs.pop();
							}
							const auto activeWorkers = _activeWorkers.fetch_add(1, std::memory_order_relaxed) + 1;
							updateMaximumActiveWorkers(activeWorkers);
							job();
							_activeWorkers.fetch_sub(1, std::memory_order_relaxed);
						}
					});
			}

			~StripWorkerPool()
			{
				{
					const std::lock_guard lock(_mutex);
					_stopping = true;
				}
				_condition.notify_all();
				for (auto& worker : _workers)
					if (worker.joinable())
						worker.join();
			}

			template<typename Function>
			auto submit(Function&& function) -> std::future<std::invoke_result_t<Function>>
			{
				using Result = std::invoke_result_t<Function>;
				auto task = std::make_shared<std::packaged_task<Result()>>(std::forward<Function>(function));
				auto future = task->get_future();
				{
					const std::lock_guard lock(_mutex);
					if (_stopping)
						throw std::runtime_error("Strip worker pool is stopping");
					_jobs.emplace([task]() { (*task)(); });
				}
				_condition.notify_one();
				return future;
			}

			[[nodiscard]] std::size_t size() const { return _workers.size(); }
			[[nodiscard]] std::size_t maximumActiveWorkers() const { return _maximumActiveWorkers.load(std::memory_order_relaxed); }

		private:
			void updateMaximumActiveWorkers(const std::size_t value)
			{
				auto observed = _maximumActiveWorkers.load(std::memory_order_relaxed);
				while (observed < value && !_maximumActiveWorkers.compare_exchange_weak(observed, value, std::memory_order_relaxed))
				{}
			}

			std::vector<std::thread>          _workers;
			std::queue<std::function<void()>>  _jobs;
			std::mutex                        _mutex;
			std::condition_variable           _condition;
			std::atomic<std::size_t>          _activeWorkers = 0;
			std::atomic<std::size_t>          _maximumActiveWorkers = 0;
			bool                              _stopping = false;
		};

		std::uint64_t getCurrentThreadCpuTimeNanoseconds()
		{
#ifdef _WIN32
			FILETIME creationTime, exitTime, kernelTime, userTime;
			if (!GetThreadTimes(GetCurrentThread(), &creationTime, &exitTime, &kernelTime, &userTime))
				return 0;

			ULARGE_INTEGER kernelTicks, userTicks;
			kernelTicks.LowPart = kernelTime.dwLowDateTime;
			kernelTicks.HighPart = kernelTime.dwHighDateTime;
			userTicks.LowPart = userTime.dwLowDateTime;
			userTicks.HighPart = userTime.dwHighDateTime;
			return (kernelTicks.QuadPart + userTicks.QuadPart) * 100;
#elif defined(__unix__) || defined(__APPLE__)
			timespec cpuTime {};
			if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpuTime) != 0)
				return 0;
			return static_cast<std::uint64_t>(cpuTime.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(cpuTime.tv_nsec);
#else
			return 0;
#endif
		}

		bool shouldLoadClusterSet(const LoaderInfo& loaderInfo, const std::string& objectName)
		{
			if (!loaderInfo._filterClusterSets)
				return true;

			auto key = QString::fromLocal8Bit(objectName.c_str());
			while (key.startsWith('/'))
				key.remove(0, 1);
			if (key.startsWith("obs/"))
				key.remove(0, 4);
			else if (key == "obs")
				key.clear();

			if (key.isEmpty() || !loaderInfo._availableClusterSets.contains(key))
				return true;

			return loaderInfo._selectedClusterSets.contains(key);
		}

		PointData::ElementTypeSpecifier getTiledElementType(const H5::DataType& dataType, const int storageType)
		{
			if (storageType >= 0)
				return static_cast<PointData::ElementTypeSpecifier>(storageType);

			const auto dataClass = dataType.getClass();
			if (storageType == -2 && dataClass == H5T_FLOAT)
				return PointData::ElementTypeSpecifier::bfloat16;

			if (dataClass == H5T_FLOAT)
				return PointData::ElementTypeSpecifier::float32;

			if (dataClass == H5T_INTEGER || dataClass == H5T_ENUM)
			{
				const bool isSigned = H5Tget_sign(dataType.getId()) == H5T_SGN_2;
				switch (dataType.getSize())
				{
					case 1:
						return isSigned ? PointData::ElementTypeSpecifier::int8 : PointData::ElementTypeSpecifier::uint8;

					case 2:
						return isSigned ? PointData::ElementTypeSpecifier::int16 : PointData::ElementTypeSpecifier::uint16;

					default:
						return PointData::ElementTypeSpecifier::float32;
				}
			}

			throw std::runtime_error("Unsupported dense H5AD X data type");
		}

		std::size_t getTiledElementSize(const PointData::ElementTypeSpecifier elementType)
		{
			switch (elementType)
			{
				case PointData::ElementTypeSpecifier::bfloat16:
				case PointData::ElementTypeSpecifier::int16:
				case PointData::ElementTypeSpecifier::uint16:
					return 2;

				case PointData::ElementTypeSpecifier::int8:
				case PointData::ElementTypeSpecifier::uint8:
					return 1;

				default:
					return 4;
			}
		}

		template<typename T>
		T convertSparseValue(const float value)
		{
			if (!std::isfinite(value))
				return T {};

			const auto truncatedValue = std::trunc(static_cast<double>(value));
			const auto boundedValue = std::clamp(truncatedValue, static_cast<double>(std::numeric_limits<T>::lowest()), static_cast<double>(std::numeric_limits<T>::max()));
			return static_cast<T>(boundedValue);
		}

		void writeSparseTileValue(QByteArray& bytes, const std::size_t index, const PointData::ElementTypeSpecifier elementType, const float value)
		{
			switch (elementType)
			{
				case PointData::ElementTypeSpecifier::bfloat16:
					reinterpret_cast<biovault::bfloat16_t*>(bytes.data())[index] = value;
					break;

				case PointData::ElementTypeSpecifier::int16:
					reinterpret_cast<std::int16_t*>(bytes.data())[index] = convertSparseValue<std::int16_t>(value);
					break;

				case PointData::ElementTypeSpecifier::uint16:
					reinterpret_cast<std::uint16_t*>(bytes.data())[index] = convertSparseValue<std::uint16_t>(value);
					break;

				case PointData::ElementTypeSpecifier::int32:
					reinterpret_cast<std::int32_t*>(bytes.data())[index] = convertSparseValue<std::int32_t>(value);
					break;

				case PointData::ElementTypeSpecifier::uint32:
					reinterpret_cast<std::uint32_t*>(bytes.data())[index] = convertSparseValue<std::uint32_t>(value);
					break;

				case PointData::ElementTypeSpecifier::int8:
					reinterpret_cast<std::int8_t*>(bytes.data())[index] = convertSparseValue<std::int8_t>(value);
					break;

				case PointData::ElementTypeSpecifier::uint8:
					reinterpret_cast<std::uint8_t*>(bytes.data())[index] = convertSparseValue<std::uint8_t>(value);
					break;

				default:
					reinterpret_cast<float*>(bytes.data())[index] = value;
					break;
			}
		}

		template<typename T>
		void readTiledHyperslab(const H5::DataSet& dataset, const hsize_t* start, const hsize_t* count, const H5::DataType& readType, QByteArray& bytes)
		{
			const auto elementCount = static_cast<std::size_t>(count[0] * count[1]);
			std::vector<T> values(elementCount);
			H5::DataSpace fileSpace = dataset.getSpace();
			fileSpace.selectHyperslab(H5S_SELECT_SET, count, start);
			H5::DataSpace memorySpace(2, count);
			dataset.read(values.data(), readType, memorySpace, fileSpace);
			std::memcpy(bytes.data(), values.data(), static_cast<std::size_t>(bytes.size()));
		}

		H5::PredType getTiledReadType(const PointData::ElementTypeSpecifier elementType)
		{
			switch (elementType)
			{
			case PointData::ElementTypeSpecifier::float32:
			case PointData::ElementTypeSpecifier::bfloat16: return H5::PredType::NATIVE_FLOAT;
			case PointData::ElementTypeSpecifier::int32: return H5::PredType::NATIVE_INT32;
			case PointData::ElementTypeSpecifier::uint32: return H5::PredType::NATIVE_UINT32;
			case PointData::ElementTypeSpecifier::int16: return H5::PredType::NATIVE_INT16;
			case PointData::ElementTypeSpecifier::uint16: return H5::PredType::NATIVE_UINT16;
			case PointData::ElementTypeSpecifier::int8: return H5::PredType::NATIVE_INT8;
			case PointData::ElementTypeSpecifier::uint8: return H5::PredType::NATIVE_UINT8;
			}

			throw std::runtime_error("Unsupported tiled H5AD element type");
		}

		template<typename T>
		std::vector<T> readH5ADRange(const H5::DataSet& dataset, std::uint64_t offset, std::uint64_t count, const H5::DataType& readType);

		template<typename T>
		std::vector<std::uint8_t> readSparseValuesAs(const H5::DataSet& dataset, const std::uint64_t count, const H5::DataType& readType)
		{
			const auto typedValues = readH5ADRange<T>(dataset, 0, count, readType);
			std::vector<std::uint8_t> values(typedValues.size() * sizeof(T));
			if (!values.empty())
				std::memcpy(values.data(), typedValues.data(), values.size());
			return values;
		}

		std::vector<std::uint8_t> readSparseValues(const H5::DataSet& dataset, const std::uint64_t count, const PointData::ElementTypeSpecifier elementType)
		{
			if (elementType == PointData::ElementTypeSpecifier::bfloat16)
			{
				const auto floatValues = readH5ADRange<float>(dataset, 0, count, H5::PredType::NATIVE_FLOAT);
				std::vector<biovault::bfloat16_t> typedValues(floatValues.size());
				for (std::size_t index = 0; index < floatValues.size(); ++index)
					typedValues[index] = floatValues[index];
				std::vector<std::uint8_t> values(typedValues.size() * sizeof(biovault::bfloat16_t));
				if (!values.empty())
					std::memcpy(values.data(), typedValues.data(), values.size());
				return values;
			}

			const auto readType = getTiledReadType(elementType);
			switch (elementType)
			{
				case PointData::ElementTypeSpecifier::float32:
					return readSparseValuesAs<float>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::int32:
					return readSparseValuesAs<std::int32_t>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::uint32:
					return readSparseValuesAs<std::uint32_t>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::int16:
					return readSparseValuesAs<std::int16_t>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::uint16:
					return readSparseValuesAs<std::uint16_t>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::int8:
					return readSparseValuesAs<std::int8_t>(dataset, count, readType);

				case PointData::ElementTypeSpecifier::uint8:
					return readSparseValuesAs<std::uint8_t>(dataset, count, readType);

				default:
					throw std::runtime_error("Unsupported sparse H5AD element type");
			}
		}

		QByteArray readH5ADTile(const H5::DataSet& dataset, const PointData::ElementTypeSpecifier elementType, const std::uint64_t rowOffset, const std::uint64_t columnOffset, const std::uint64_t rows, const std::uint64_t columns)
		{
			const hsize_t start[] = { rowOffset, columnOffset };
			const hsize_t count[] = { rows, columns };
			QByteArray bytes(static_cast<qsizetype>(rows * columns * getTiledElementSize(elementType)), Qt::Uninitialized);

			if (elementType == PointData::ElementTypeSpecifier::bfloat16)
			{
				std::vector<float> values(static_cast<std::size_t>(rows * columns));
				H5::DataSpace fileSpace = dataset.getSpace();
				fileSpace.selectHyperslab(H5S_SELECT_SET, count, start);
				H5::DataSpace memorySpace(2, count);
				dataset.read(values.data(), H5::PredType::NATIVE_FLOAT, memorySpace, fileSpace);
				auto* destination = reinterpret_cast<biovault::bfloat16_t*>(bytes.data());
				for (std::size_t index = 0; index < values.size(); ++index)
					destination[index] = values[index];
			}
			else
			{
				const auto readType = getTiledReadType(elementType);
				switch (elementType)
				{
				case PointData::ElementTypeSpecifier::float32: readTiledHyperslab<float>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::int32: readTiledHyperslab<std::int32_t>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::uint32: readTiledHyperslab<std::uint32_t>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::int16: readTiledHyperslab<std::int16_t>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::uint16: readTiledHyperslab<std::uint16_t>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::int8: readTiledHyperslab<std::int8_t>(dataset, start, count, readType, bytes); break;
				case PointData::ElementTypeSpecifier::uint8: readTiledHyperslab<std::uint8_t>(dataset, start, count, readType, bytes); break;
				default: throw std::runtime_error("Unsupported tiled H5AD element type");
				}
			}

			return bytes;
		}

		QByteArray readH5ADSelectedTile(const H5::DataSet& dataset, const PointData::ElementTypeSpecifier elementType, const std::uint64_t rowOffset, const std::vector<std::int32_t>& selectedColumns, const std::vector<std::uint64_t>& rowOrder, const std::vector<std::uint64_t>& columnOrder, const std::uint64_t destinationColumnOffset, const std::uint64_t rows, const std::uint64_t columns)
		{
			const auto elementSize = getTiledElementSize(elementType);
			QByteArray bytes(static_cast<qsizetype>(rows * columns * elementSize), Qt::Uninitialized);
			std::vector<hsize_t> coordinates(static_cast<std::size_t>(rows * columns) * 2);
			for (std::uint64_t row = 0; row < rows; ++row)
				for (std::uint64_t column = 0; column < columns; ++column)
				{
					const auto destinationRow = rowOffset + row;
					const auto sourceRow = rowOrder.empty() ? destinationRow : rowOrder.at(static_cast<std::size_t>(destinationRow));
					const auto destinationColumn = destinationColumnOffset + column;
					const auto sourceColumn = !columnOrder.empty()
						? columnOrder.at(static_cast<std::size_t>(destinationColumn))
						: selectedColumns.empty() ? destinationColumn : static_cast<std::uint64_t>(selectedColumns.at(static_cast<std::size_t>(destinationColumn)));
					if (!selectedColumns.empty() && columnOrder.empty() && selectedColumns.at(static_cast<std::size_t>(destinationColumn)) < 0)
						throw std::out_of_range("Selected H5AD dimension index is out of range");
					const auto coordinate = static_cast<std::size_t>((row * columns + column) * 2);
					coordinates[coordinate] = static_cast<hsize_t>(sourceRow);
					coordinates[coordinate + 1] = static_cast<hsize_t>(sourceColumn);
				}
			H5::DataSpace fileSpace = dataset.getSpace();
			fileSpace.selectElements(H5S_SELECT_SET, static_cast<hsize_t>(rows * columns), coordinates.data());
			const hsize_t memoryDimensions[] = { rows, columns };
			H5::DataSpace memorySpace(2, memoryDimensions);
			auto readValues = [&](auto* destination, const H5::DataType& readType) {
				dataset.read(destination, readType, memorySpace, fileSpace);
			};
			if (elementType == PointData::ElementTypeSpecifier::bfloat16)
			{
				std::vector<float> values(static_cast<std::size_t>(rows * columns));
				readValues(values.data(), H5::PredType::NATIVE_FLOAT);
				auto* destination = reinterpret_cast<biovault::bfloat16_t*>(bytes.data());
				for (std::size_t index = 0; index < values.size(); ++index)
					destination[index] = values[index];
			}
			else
			{
				const auto readType = getTiledReadType(elementType);
				switch (elementType)
				{
				case PointData::ElementTypeSpecifier::float32: readValues(reinterpret_cast<float*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::int32: readValues(reinterpret_cast<std::int32_t*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::uint32: readValues(reinterpret_cast<std::uint32_t*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::int16: readValues(reinterpret_cast<std::int16_t*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::uint16: readValues(reinterpret_cast<std::uint16_t*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::int8: readValues(reinterpret_cast<std::int8_t*>(bytes.data()), readType); break;
				case PointData::ElementTypeSpecifier::uint8: readValues(reinterpret_cast<std::uint8_t*>(bytes.data()), readType); break;
				default: throw std::runtime_error("Unsupported tiled H5AD element type");
				}
			}
			return bytes;
		}

		template<typename T>
		void readTiledRowSelection(const H5::DataSet& dataset, const H5::DataType& readType, const H5::DataSpace& memorySpace, const H5::DataSpace& fileSpace, QByteArray& bytes)
		{
			const auto elementCount = static_cast<std::size_t>(memorySpace.getSimpleExtentNpoints());
			std::vector<T> values(elementCount);
			dataset.read(values.data(), readType, memorySpace, fileSpace);
			std::memcpy(bytes.data(), values.data(), static_cast<std::size_t>(bytes.size()));
		}

		QByteArray readH5ADOrderedTile(const H5::DataSet& dataset, const PointData::ElementTypeSpecifier elementType, const std::vector<std::uint64_t>& rowOrder, const std::uint64_t rowOffset, const std::uint64_t columnOffset, const std::uint64_t rows, const std::uint64_t columns)
		{
			std::vector<std::pair<std::uint64_t, std::uint64_t>> sourceRows;
			sourceRows.reserve(static_cast<std::size_t>(rows));
			for (std::uint64_t destinationRow = 0; destinationRow < rows; ++destinationRow)
			{
				const auto sourceRow = rowOrder.at(static_cast<std::size_t>(rowOffset + destinationRow));
				sourceRows.emplace_back(sourceRow, destinationRow);
			}
			std::sort(sourceRows.begin(), sourceRows.end());

			H5::DataSpace fileSpace = dataset.getSpace();
			fileSpace.selectNone();
			for (std::size_t first = 0; first < sourceRows.size();)
			{
				std::size_t last = first + 1;
				while (last < sourceRows.size() && sourceRows[last].first == sourceRows[last - 1].first + 1)
					++last;
				const hsize_t start[] = { sourceRows[first].first, columnOffset };
				const hsize_t count[] = { static_cast<hsize_t>(last - first), columns };
				fileSpace.selectHyperslab(H5S_SELECT_OR, count, start);
				first = last;
			}
			const hsize_t memoryDimensions[] = { rows, columns };
			H5::DataSpace memorySpace(2, memoryDimensions);
			const auto elementSize = getTiledElementSize(elementType);
			QByteArray sortedBytes(static_cast<qsizetype>(rows * columns * elementSize), Qt::Uninitialized);
			if (elementType == PointData::ElementTypeSpecifier::bfloat16)
			{
				std::vector<float> values(static_cast<std::size_t>(rows * columns));
				dataset.read(values.data(), H5::PredType::NATIVE_FLOAT, memorySpace, fileSpace);
				auto* destination = reinterpret_cast<biovault::bfloat16_t*>(sortedBytes.data());
				for (std::size_t index = 0; index < values.size(); ++index)
					destination[index] = values[index];
			}
			else
			{
				const auto readType = getTiledReadType(elementType);
				switch (elementType)
				{
				case PointData::ElementTypeSpecifier::float32: readTiledRowSelection<float>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::int32: readTiledRowSelection<std::int32_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::uint32: readTiledRowSelection<std::uint32_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::int16: readTiledRowSelection<std::int16_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::uint16: readTiledRowSelection<std::uint16_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::int8: readTiledRowSelection<std::int8_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				case PointData::ElementTypeSpecifier::uint8: readTiledRowSelection<std::uint8_t>(dataset, readType, memorySpace, fileSpace, sortedBytes); break;
				default: throw std::runtime_error("Unsupported tiled H5AD element type");
				}
			}

			QByteArray bytes(static_cast<qsizetype>(rows * columns * elementSize), Qt::Uninitialized);
			const auto rowBytes = static_cast<std::size_t>(columns * elementSize);
			for (std::size_t sortedRow = 0; sortedRow < sourceRows.size(); ++sortedRow)
				std::memcpy(bytes.data() + static_cast<std::size_t>(sourceRows[sortedRow].second) * rowBytes, sortedBytes.constData() + sortedRow * rowBytes, rowBytes);
			return bytes;
		}

		struct StagedPackedTile
		{
			std::uint64_t rowOffset = 0;
			std::uint64_t columnOffset = 0;
			std::uint64_t rows = 0;
			std::uint64_t columns = 0;
			std::size_t superTileIndex = 0;
			struct Strip
			{
				std::uint64_t rowOffset = 0;
				std::uint64_t columnOffset = 0;
				std::uint64_t rows = 0;
				std::uint64_t columns = 0;
				mv::util::PackedBlobBlock block;
			};
			std::vector<Strip> rowStrips;
			std::vector<Strip> columnStrips;
		};

		struct StagedPackedSuperTile
		{
			QString path;
		};

		struct DenseTilePayload
		{
			std::size_t tileIndex = 0;
			QByteArray bytes;
			std::uint64_t rows = 0;
			std::uint64_t columns = 0;
			std::size_t elementSize = 0;
		};

		struct DenseSuperTileResult
		{
			std::size_t superTileIndex = 0;
			QString path;
			std::uint64_t uncompressedBytes = 0;
			std::uint64_t encodeAndWriteMilliseconds = 0;
			std::uint64_t finalizeNanoseconds = 0;
			std::uint64_t rowStripPreparationNanoseconds = 0;
			std::uint64_t rowStripEncodeNanoseconds = 0;
			std::uint64_t rowStripWriteNanoseconds = 0;
			std::uint64_t rowStripCpuNanoseconds = 0;
			std::uint64_t rowWriterLockWaitNanoseconds = 0;
			std::uint64_t rowWriterLockHoldNanoseconds = 0;
			std::uint64_t columnStripPreparationNanoseconds = 0;
			std::uint64_t columnStripEncodeNanoseconds = 0;
			std::uint64_t columnStripWriteNanoseconds = 0;
			std::uint64_t columnStripCpuNanoseconds = 0;
			std::uint64_t columnWriterLockWaitNanoseconds = 0;
			std::uint64_t columnWriterLockHoldNanoseconds = 0;
			struct EncodedTile
			{
				std::size_t tileIndex = 0;
				std::vector<StagedPackedTile::Strip> rowStrips;
				std::vector<StagedPackedTile::Strip> columnStrips;
			};
			std::vector<EncodedTile> blocks;
		};

			DenseSuperTileResult encodeDenseSuperTile(const std::size_t superTileIndex, const QString& filePath, std::vector<DenseTilePayload> tiles, const mv::util::SharedCodec& codec, const mv::util::SharedCodec& rowCodec, const mv::util::SharedCodec& columnCodec, const std::uint64_t rowStripHeight, const std::uint64_t columnStripWidth, const std::function<void(std::uint64_t)>& onEncodedStrips = {}, StripWorkerPool* stripWorkerPool = nullptr)
		{
			const auto startTime = std::chrono::steady_clock::now();
			mv::util::PackedBlobFileWriter writer(filePath, codec);
			DenseSuperTileResult result;
			result.superTileIndex = superTileIndex;
			result.path = filePath;
			result.blocks.resize(tiles.size());

			if (rowStripHeight == 0 || columnStripWidth == 0 || !rowCodec || !columnCodec)
				throw std::runtime_error("Invalid strip encoding configuration");

			for (std::size_t tileIndex = 0; tileIndex < tiles.size(); ++tileIndex)
			{
				const auto& tile = tiles[tileIndex];
				if (tile.elementSize == 0 || tile.rows * tile.columns * tile.elementSize != static_cast<std::uint64_t>(tile.bytes.size()))
					throw std::runtime_error("Invalid tile payload geometry for row/column strip encoding");

				auto& encodedTile = result.blocks[tileIndex];
				encodedTile.tileIndex = tile.tileIndex;
				encodedTile.rowStrips.reserve(static_cast<std::size_t>(tile.rows / rowStripHeight + (tile.rows % rowStripHeight != 0)));
				encodedTile.columnStrips.reserve(static_cast<std::size_t>(tile.columns / columnStripWidth + (tile.columns % columnStripWidth != 0)));
				result.uncompressedBytes += static_cast<std::uint64_t>(tile.bytes.size()) * 3;
			}

			// Reuse one worker per orientation across the complete supertile.
			std::mutex writerMutex;
			constexpr std::size_t encodedStripBatchCapacity = 8 * 1024 * 1024;
			struct PendingStrip
			{
				std::size_t tileIndex = 0;
				std::uint64_t first = 0;
				std::uint64_t extent = 0;
				std::uint64_t uncompressedBytes = 0;
				QByteArray encodedBytes;
			};
			struct StripWorkerMetrics
			{
				bool rowOriented = false;
				std::uint64_t preparationNanoseconds = 0;
				std::uint64_t encodeNanoseconds = 0;
				std::uint64_t writeNanoseconds = 0;
				std::uint64_t lockWaitNanoseconds = 0;
				std::uint64_t lockHoldNanoseconds = 0;
				std::uint64_t cpuNanoseconds = 0;
			};
			auto encodeRows = [&](const std::size_t firstTile, const std::size_t lastTile) {
				StripWorkerMetrics workerMetrics;
				workerMetrics.rowOriented = true;
				const auto cpuStart = getCurrentThreadCpuTimeNanoseconds();
				std::vector<PendingStrip> batch;
				batch.reserve(64);
				std::size_t batchBytes = 0;
				auto appendBatch = [&]() {
					if (batch.empty())
						return;
					const auto encodedStripCount = static_cast<std::uint64_t>(batch.size());

					{
						const auto lockWaitStart = std::chrono::steady_clock::now();
						std::unique_lock lock(writerMutex);
						const auto lockAcquired = std::chrono::steady_clock::now();
						workerMetrics.lockWaitNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(lockAcquired - lockWaitStart).count());
						for (const auto& strip : batch)
						{
							mv::util::PackedBlobAppendTimings timings;
							const auto block = writer.appendEncoded(strip.encodedBytes, static_cast<std::size_t>(strip.uncompressedBytes), timings);
							workerMetrics.writeNanoseconds += timings.writeNanoseconds;
							const auto& tile = tiles[strip.tileIndex];
							result.blocks[strip.tileIndex].rowStrips.push_back({ strip.first, 0, strip.extent, tile.columns, block });
						}
						workerMetrics.lockHoldNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - lockAcquired).count());
					}
					if (onEncodedStrips)
						onEncodedStrips(encodedStripCount);

					batch.clear();
					batchBytes = 0;
				};
				for (std::size_t tileIndex = firstTile; tileIndex < lastTile; ++tileIndex)
				{
					const auto& tile = tiles[tileIndex];
					for (std::uint64_t firstRow = 0; firstRow < tile.rows; firstRow += rowStripHeight)
					{
						const auto preparationStart = std::chrono::steady_clock::now();
						const auto stripRows = std::min(rowStripHeight, tile.rows - firstRow);
						const auto byteOffset = firstRow * tile.columns * tile.elementSize;
						const auto byteCount = stripRows * tile.columns * tile.elementSize;
						QByteArray stripBytes(tile.bytes.constData() + byteOffset, static_cast<qsizetype>(byteCount));
						const auto preparationNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - preparationStart).count());
						const auto encodeStart = std::chrono::steady_clock::now();
						auto encodedBytes = rowCodec->encode(stripBytes);
						const auto encodeNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - encodeStart).count());
						workerMetrics.preparationNanoseconds += preparationNanoseconds;
						workerMetrics.encodeNanoseconds += encodeNanoseconds;
						batchBytes += static_cast<std::size_t>(encodedBytes.size()) + sizeof(std::uint64_t) * 2;
						batch.push_back({ tileIndex, firstRow, stripRows, byteCount, std::move(encodedBytes) });
						if (batchBytes >= encodedStripBatchCapacity)
							appendBatch();
					}
				}
				appendBatch();
				workerMetrics.cpuNanoseconds = getCurrentThreadCpuTimeNanoseconds() - cpuStart;
				return workerMetrics;
			};
			auto encodeColumns = [&](const std::size_t firstTile, const std::size_t lastTile) {
				StripWorkerMetrics workerMetrics;
				const auto cpuStart = getCurrentThreadCpuTimeNanoseconds();
				std::vector<PendingStrip> batch;
				batch.reserve(64);
				std::size_t batchBytes = 0;
				auto appendBatch = [&]() {
					if (batch.empty())
						return;
					const auto encodedStripCount = static_cast<std::uint64_t>(batch.size());

					{
						const auto lockWaitStart = std::chrono::steady_clock::now();
						std::unique_lock lock(writerMutex);
						const auto lockAcquired = std::chrono::steady_clock::now();
						workerMetrics.lockWaitNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(lockAcquired - lockWaitStart).count());
						for (const auto& strip : batch)
						{
							mv::util::PackedBlobAppendTimings timings;
							const auto block = writer.appendEncoded(strip.encodedBytes, static_cast<std::size_t>(strip.uncompressedBytes), timings);
							workerMetrics.writeNanoseconds += timings.writeNanoseconds;
							const auto& tile = tiles[strip.tileIndex];
							result.blocks[strip.tileIndex].columnStrips.push_back({ 0, strip.first, tile.rows, strip.extent, block });
						}
						workerMetrics.lockHoldNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - lockAcquired).count());
					}
					if (onEncodedStrips)
						onEncodedStrips(encodedStripCount);

					batch.clear();
					batchBytes = 0;
				};
				for (std::size_t tileIndex = firstTile; tileIndex < lastTile; ++tileIndex)
				{
					const auto& tile = tiles[tileIndex];
					for (std::uint64_t firstColumn = 0; firstColumn < tile.columns; firstColumn += columnStripWidth)
					{
						const auto preparationStart = std::chrono::steady_clock::now();
						const auto stripColumns = std::min(columnStripWidth, tile.columns - firstColumn);
						QByteArray stripBytes(static_cast<qsizetype>(tile.rows * stripColumns * tile.elementSize), Qt::Uninitialized);
						for (std::uint64_t row = 0; row < tile.rows; ++row)
						{
							const auto sourceOffset = (row * tile.columns + firstColumn) * tile.elementSize;
							const auto destinationOffset = row * stripColumns * tile.elementSize;
							std::memcpy(stripBytes.data() + destinationOffset, tile.bytes.constData() + sourceOffset, static_cast<std::size_t>(stripColumns * tile.elementSize));
						}
						const auto preparationNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - preparationStart).count());
						const auto encodeStart = std::chrono::steady_clock::now();
						auto encodedBytes = columnCodec->encode(stripBytes);
						const auto encodeNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - encodeStart).count());
						workerMetrics.preparationNanoseconds += preparationNanoseconds;
						workerMetrics.encodeNanoseconds += encodeNanoseconds;
						batchBytes += static_cast<std::size_t>(encodedBytes.size()) + sizeof(std::uint64_t) * 2;
						batch.push_back({ tileIndex, firstColumn, stripColumns, static_cast<std::uint64_t>(stripBytes.size()), std::move(encodedBytes) });
						if (batchBytes >= encodedStripBatchCapacity)
							appendBatch();
					}
				}
				appendBatch();
				workerMetrics.cpuNanoseconds = getCurrentThreadCpuTimeNanoseconds() - cpuStart;
				return workerMetrics;
			};
			std::vector<std::future<StripWorkerMetrics>> stripJobs;
			constexpr std::size_t tilesPerStripJob = 16;
			if (stripWorkerPool)
			{
				stripJobs.reserve(((tiles.size() + tilesPerStripJob - 1) / tilesPerStripJob) * 2);
				for (std::size_t firstTile = 0; firstTile < tiles.size(); firstTile += tilesPerStripJob)
				{
					const auto lastTile = std::min(tiles.size(), firstTile + tilesPerStripJob);
					stripJobs.push_back(stripWorkerPool->submit([&, firstTile, lastTile]() { return encodeRows(firstTile, lastTile); }));
					stripJobs.push_back(stripWorkerPool->submit([&, firstTile, lastTile]() { return encodeColumns(firstTile, lastTile); }));
				}
			}
			else
			{
				stripJobs.reserve(2);
				stripJobs.push_back(std::async(std::launch::async, [&]() { return encodeRows(0, tiles.size()); }));
				stripJobs.push_back(std::async(std::launch::async, [&]() { return encodeColumns(0, tiles.size()); }));
			}
			std::exception_ptr stripEncodingException;
			for (auto& stripJob : stripJobs)
				try
				{
					const auto workerMetrics = stripJob.get();
					if (workerMetrics.rowOriented)
					{
						result.rowStripPreparationNanoseconds += workerMetrics.preparationNanoseconds;
						result.rowStripEncodeNanoseconds += workerMetrics.encodeNanoseconds;
						result.rowStripWriteNanoseconds += workerMetrics.writeNanoseconds;
						result.rowWriterLockWaitNanoseconds += workerMetrics.lockWaitNanoseconds;
						result.rowWriterLockHoldNanoseconds += workerMetrics.lockHoldNanoseconds;
						result.rowStripCpuNanoseconds += workerMetrics.cpuNanoseconds;
					}
					else
					{
						result.columnStripPreparationNanoseconds += workerMetrics.preparationNanoseconds;
						result.columnStripEncodeNanoseconds += workerMetrics.encodeNanoseconds;
						result.columnStripWriteNanoseconds += workerMetrics.writeNanoseconds;
						result.columnWriterLockWaitNanoseconds += workerMetrics.lockWaitNanoseconds;
						result.columnWriterLockHoldNanoseconds += workerMetrics.lockHoldNanoseconds;
						result.columnStripCpuNanoseconds += workerMetrics.cpuNanoseconds;
					}
				}
				catch (...)
				{
					if (!stripEncodingException)
						stripEncodingException = std::current_exception();
				}
			if (stripEncodingException)
				std::rethrow_exception(stripEncodingException);

			const auto finalizeStart = std::chrono::steady_clock::now();
			writer.close();
			result.finalizeNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - finalizeStart).count());
			result.encodeAndWriteMilliseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count());
			return result;
		}

		struct StagedBlobReader
		{
			explicit StagedBlobReader(const QString& filePath, const mv::util::SharedCodec& codec) :
				reader(filePath, codec)
			{
			}

			std::mutex mutex;
			mv::util::PackedBlobFileReader reader;
		};

		struct StagedReadCache
		{
			std::mutex mutex;
			std::unordered_map<std::size_t, std::shared_ptr<StagedBlobReader>> readers;
		};

		struct StagedStripKey
		{
			std::size_t superTileIndex = 0;
			std::uint64_t offset = 0;
			bool operator==(const StagedStripKey& other) const { return superTileIndex == other.superTileIndex && offset == other.offset; }
		};

		struct StagedStripKeyHash
		{
			std::size_t operator()(const StagedStripKey& key) const
			{
				const auto a = std::hash<std::size_t>{}(key.superTileIndex);
				const auto b = std::hash<std::uint64_t>{}(key.offset);
				return a ^ (b + 0x9e3779b9 + (a << 6) + (a >> 2));
			}
		};

		struct StagedStripCache
		{
			struct Entry
			{
				std::shared_ptr<QByteArray> bytes;
				std::list<StagedStripKey>::iterator lruPosition;
			};
			std::mutex mutex;
			std::unordered_map<StagedStripKey, Entry, StagedStripKeyHash> entries;
			std::list<StagedStripKey> lru;
			std::uint64_t sizeBytes = 0;
			std::uint64_t capacityBytes = 0;
		};

		struct StagedPointData
		{
			std::uint64_t rows = 0;
			std::uint64_t columns = 0;
			std::size_t elementSize = 0;
		std::size_t rowTileSize = tiledRowSize;
		std::size_t columnTileSize = tiledColumnSize;
			std::uint64_t tileRows = 0;
			std::uint64_t tileColumns = 0;
			std::size_t superTileRows = 8;
			std::size_t superTileColumns = 8;
			std::size_t rowStripHeight = 32;
			std::size_t columnStripWidth = 32;
			mv::util::SharedCodec codec;
			QString stagingDirectory;
			std::vector<StagedPackedSuperTile> superTiles;
			std::vector<StagedPackedTile> tiles;
			mutable StagedReadCache readCache;
			mutable StagedStripCache stripCache;

			~StagedPointData()
			{
				{
					const std::lock_guard lock(readCache.mutex);
					readCache.readers.clear();
				}

				if (!stagingDirectory.isEmpty() && !QDir(stagingDirectory).removeRecursively())
					qWarning() << "Unable to remove H5AD staging directory:" << stagingDirectory;
			}
		};

		QString createStagingDirectory(const QString& stagingRoot, const std::uint64_t rows, const std::uint64_t columns, const std::size_t elementSize, const pointdata::storage::StorageBackendConfiguration& configuration, const mv::util::SharedCodec& codec)
		{
			if (stagingRoot.isEmpty())
				throw std::invalid_argument("H5AD staging requires an application-managed staging directory");

			const auto root = stagingRoot;
			const auto stagingDirectory = QDir(root).filePath(QUuid::createUuid().toString(QUuid::WithoutBraces));

			if (!QDir().mkpath(stagingDirectory))
				throw std::runtime_error(QString("Unable to create H5AD staging directory: %1").arg(stagingDirectory).toStdString());

			QFile manifest(QDir(stagingDirectory).filePath(QStringLiteral("manifest.txt")));
			if (!manifest.open(QIODevice::WriteOnly | QIODevice::Text))
				throw std::runtime_error(QString("Unable to create H5AD staging manifest: %1").arg(manifest.fileName()).toStdString());

			QTextStream stream(&manifest);
			stream << "Rows=" << rows << "\n";
			stream << "Columns=" << columns << "\n";
			stream << "ElementSize=" << elementSize << "\n";
			stream << "RowTileSize=" << configuration.rowTileSize << "\n";
			stream << "ColumnTileSize=" << configuration.columnTileSize << "\n";
			stream << "SuperTileRows=" << configuration.superTileRows << "\n";
			stream << "SuperTileColumns=" << configuration.superTileColumns << "\n";
			stream << "Storage=PackedRowColumnStripFiles\n";
			stream << "StorageLayout=RowColumnStrips\n";
			stream << "RowStripHeight=" << configuration.rowStripHeight << "\n";
			stream << "ColumnStripWidth=" << configuration.columnStripWidth << "\n";
			stream << "Codec=" << codec->getName() << "\n";
			return stagingDirectory;
		}

		mv::util::SharedCodec createStagingCodec(const QString& codecName, const int zstdCompressionLevel = 3)
		{
			auto* currentProject = mv::projects().getCurrentProject();
			if (!currentProject)
				throw std::runtime_error("Unable to create H5AD staging codec without an active project");

			const auto projectCodecName = mv::util::BlobCodec::typeToString(mv::util::codecRegistry().typeFromDisplayName(currentProject->getCompressionAction().getCodecTypeAction().getCurrentText()));
			const auto effectiveCodecName = codecName.isEmpty() ? projectCodecName : codecName;
			if (effectiveCodecName == QStringLiteral("zstd"))
			{
				auto codec = mv::util::codecRegistry().createCodec(nullptr, effectiveCodecName);
				auto* configurableCodec = dynamic_cast<mv::util::CompressionLevelConfigurableBlobCodec*>(codec.get());
				if (!configurableCodec || !configurableCodec->setCompressionLevel(std::clamp(zstdCompressionLevel, 1, 22)))
					throw std::runtime_error("The Zstandard codec rejected the selected compression level");
				return codec;
			}

			if (codecName.isEmpty() || codecName == projectCodecName)
				return currentProject->getCompressionAction().createCodec(nullptr);

			return mv::util::codecRegistry().createCodec(nullptr, codecName);
		}

		std::shared_ptr<StagedPointData> stageDenseData(const H5::DataSet& dataset, const PointData::ElementTypeSpecifier elementType, const std::uint64_t rows, const std::uint64_t sourceColumns, const QString& stagingRoot, const pointdata::storage::StorageBackendConfiguration& configuration, const H5AD::ProgressCallback& progress, H5AD::DenseStagingBenchmarkMetrics* benchmarkMetrics = nullptr, const int zstdCompressionLevel = 3, const std::vector<std::int32_t>& selectedColumns = {}, const std::vector<std::uint64_t>& rowOrder = {}, const std::vector<std::uint64_t>& columnOrder = {})
		{
			const auto stagingStartTime = std::chrono::steady_clock::now();
			const auto columns = selectedColumns.empty() ? sourceColumns : static_cast<std::uint64_t>(selectedColumns.size());
			const auto elementSize = getTiledElementSize(elementType);
			const auto staging = std::make_shared<StagedPointData>();
			staging->rows = rows;
			staging->columns = columns;
			staging->elementSize = elementSize;
			staging->rowTileSize = configuration.rowTileSize;
			staging->columnTileSize = configuration.columnTileSize;
			staging->superTileRows = configuration.superTileRows;
			staging->superTileColumns = configuration.superTileColumns;
			staging->rowStripHeight = configuration.rowStripHeight;
			staging->columnStripWidth = configuration.columnStripWidth;
			staging->stripCache.capacityBytes = std::min<std::uint64_t>(configuration.cacheCapacityBytes, 256ull * 1024ull * 1024ull);
			staging->tileRows = (rows + staging->rowTileSize - 1) / staging->rowTileSize;
			staging->tileColumns = (columns + staging->columnTileSize - 1) / staging->columnTileSize;
			staging->codec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
			const auto stagingDirectory = createStagingDirectory(stagingRoot, rows, columns, elementSize, configuration, staging->codec);
			staging->stagingDirectory = stagingDirectory;
			const auto tileCount = staging->tileRows * staging->tileColumns;
			staging->tiles.resize(static_cast<std::size_t>(tileCount));
			std::uint64_t completedTileCount = 0;
			std::uint64_t completedReadTileCount = 0;
			std::uint64_t inFlightBytes = 0;
			std::uint64_t maximumInFlightBytes = 0;
			std::uint64_t readMilliseconds = 0;
			std::uint64_t encodeAndWriteMilliseconds = 0;
			std::uint64_t stagedBytes = 0;
			std::uint64_t rowStripPreparationNanoseconds = 0;
			std::uint64_t rowStripEncodeNanoseconds = 0;
			std::uint64_t rowStripWriteNanoseconds = 0;
			std::uint64_t columnStripPreparationNanoseconds = 0;
			std::uint64_t columnStripEncodeNanoseconds = 0;
			std::uint64_t columnStripWriteNanoseconds = 0;
			std::uint64_t finalizeNanoseconds = 0;
			std::atomic<std::size_t> activeEncoders = 0;
			std::atomic<std::size_t> maximumActiveEncoders = 0;
			constexpr std::size_t maxInFlightSuperTiles = 8;
			constexpr std::uint64_t maxInFlightBytes = 256ull * 1024ull * 1024ull;
			std::deque<std::future<DenseSuperTileResult>> encodingJobs;
			float reportedProgress = 0.0f;
			auto lastProgressLog = stagingStartTime;
			auto reportProgress = [&](const float value, const QString& description = QStringLiteral("Staging dense HDF5 tiles")) {
				reportedProgress = std::max(reportedProgress, value);
				if (progress)
					progress(reportedProgress, description);
				const auto now = std::chrono::steady_clock::now();
				if (now - lastProgressLog >= std::chrono::seconds(10))
				{
					qInfo().noquote() << QStringLiteral("H5AD dense staging progress: read %1/%2 tiles; encoded %3/%2 tiles; HDF5 reads %4 ms; active encoders %5; queued supertiles %6; elapsed %7 ms")
						.arg(completedReadTileCount)
						.arg(tileCount)
						.arg(completedTileCount)
						.arg(readMilliseconds)
						.arg(activeEncoders.load(std::memory_order_relaxed))
						.arg(encodingJobs.size())
						.arg(std::chrono::duration_cast<std::chrono::milliseconds>(now - stagingStartTime).count());
					lastProgressLog = now;
				}
			};
			reportProgress(0.0f, QStringLiteral("Reading dense HDF5 tiles"));

			auto collectEncodedSuperTile = [&] {
				auto encoded = encodingJobs.front().get();
				encodingJobs.pop_front();
				inFlightBytes -= encoded.uncompressedBytes;
				encodeAndWriteMilliseconds += encoded.encodeAndWriteMilliseconds;
				rowStripPreparationNanoseconds += encoded.rowStripPreparationNanoseconds;
				rowStripEncodeNanoseconds += encoded.rowStripEncodeNanoseconds;
				rowStripWriteNanoseconds += encoded.rowStripWriteNanoseconds;
				columnStripPreparationNanoseconds += encoded.columnStripPreparationNanoseconds;
				columnStripEncodeNanoseconds += encoded.columnStripEncodeNanoseconds;
				columnStripWriteNanoseconds += encoded.columnStripWriteNanoseconds;
				finalizeNanoseconds += encoded.finalizeNanoseconds;
				staging->superTiles[encoded.superTileIndex] = { encoded.path };
				for (auto& encodedTile : encoded.blocks)
				{
					auto& tile = staging->tiles[encodedTile.tileIndex];
					tile.rowStrips = std::move(encodedTile.rowStrips);
					tile.columnStrips = std::move(encodedTile.columnStrips);
				}
				completedTileCount += encoded.blocks.size();
					reportProgress(static_cast<float>(0.8 + 0.2 * static_cast<double>(completedTileCount) / static_cast<double>(tileCount)), QStringLiteral("Encoding and writing dense supertiles"));
			};

			for (std::uint64_t superTileRow = 0; superTileRow < staging->tileRows; superTileRow += staging->superTileRows)
			{
				for (std::uint64_t superTileColumn = 0; superTileColumn < staging->tileColumns; superTileColumn += staging->superTileColumns)
				{
					const auto superTileIndex = static_cast<std::size_t>(superTileRow / staging->superTileRows * ((staging->tileColumns + staging->superTileColumns - 1) / staging->superTileColumns) + superTileColumn / staging->superTileColumns);
					const auto fileName = QStringLiteral("supertile_%1.ptpack").arg(superTileIndex, 8, 10, QLatin1Char('0'));
					const auto filePath = QDir(stagingDirectory).filePath(fileName);
					const auto lastTileRow = std::min<std::uint64_t>(staging->tileRows, superTileRow + staging->superTileRows);
					const auto lastTileColumn = std::min<std::uint64_t>(staging->tileColumns, superTileColumn + staging->superTileColumns);
					std::uint64_t superTileByteCount = 0;
					for (std::uint64_t tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
					{
						for (std::uint64_t tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
						{
							const auto rowOffset = tileRow * staging->rowTileSize;
							const auto columnOffset = tileColumn * staging->columnTileSize;
							const auto rowsInTile = std::min<std::uint64_t>(staging->rowTileSize, rows - rowOffset);
							const auto columnsInTile = std::min<std::uint64_t>(staging->columnTileSize, columns - columnOffset);
							superTileByteCount += rowsInTile * columnsInTile * elementSize;
						}
					}

				const auto encodedSuperTileByteCount = superTileByteCount * 3;
					while (!encodingJobs.empty() && (encodingJobs.size() >= maxInFlightSuperTiles || inFlightBytes >= maxInFlightBytes || encodedSuperTileByteCount > maxInFlightBytes - inFlightBytes))
						collectEncodedSuperTile();

					std::vector<DenseTilePayload> tilePayloads;
					tilePayloads.reserve(static_cast<std::size_t>((lastTileRow - superTileRow) * (lastTileColumn - superTileColumn)));

					for (std::uint64_t tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
					{
						for (std::uint64_t tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
						{
							reportProgress(static_cast<float>(0.8 * static_cast<double>(completedReadTileCount) / static_cast<double>(tileCount)), QStringLiteral("Reading dense HDF5 tiles"));

							const auto rowOffset = tileRow * staging->rowTileSize;
							const auto columnOffset = tileColumn * staging->columnTileSize;
							const auto tileRows = std::min<std::uint64_t>(staging->rowTileSize, rows - rowOffset);
							const auto tileColumns = std::min<std::uint64_t>(staging->columnTileSize, columns - columnOffset);
							const auto readStartTime = std::chrono::steady_clock::now();
							QByteArray bytes;
							if (selectedColumns.empty() && columnOrder.empty())
								bytes = rowOrder.empty()
									? readH5ADTile(dataset, elementType, rowOffset, columnOffset, tileRows, tileColumns)
									: readH5ADOrderedTile(dataset, elementType, rowOrder, rowOffset, columnOffset, tileRows, tileColumns);
							else
								bytes = readH5ADSelectedTile(dataset, elementType, rowOffset, selectedColumns, rowOrder, columnOrder, columnOffset, tileRows, tileColumns);
							readMilliseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - readStartTime).count());
							stagedBytes += static_cast<std::uint64_t>(bytes.size());

							const auto tileIndex = static_cast<std::size_t>(tileRow * staging->tileColumns + tileColumn);
							staging->tiles[tileIndex] = { rowOffset, columnOffset, tileRows, tileColumns, superTileIndex, {} };
							tilePayloads.push_back({ tileIndex, bytes, tileRows, tileColumns, elementSize });
							++completedReadTileCount;
						}
					}

					const auto codec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					const auto rowCodec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					const auto columnCodec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					staging->superTiles.resize(std::max(staging->superTiles.size(), superTileIndex + 1));
					inFlightBytes += encodedSuperTileByteCount;
					maximumInFlightBytes = std::max(maximumInFlightBytes, inFlightBytes);
					const auto rowStripHeight = static_cast<std::uint64_t>(staging->rowStripHeight);
					const auto columnStripWidth = static_cast<std::uint64_t>(staging->columnStripWidth);
					encodingJobs.emplace_back(std::async(std::launch::async, [superTileIndex, filePath, tilePayloads = std::move(tilePayloads), codec, rowCodec, columnCodec, rowStripHeight, columnStripWidth, &activeEncoders, &maximumActiveEncoders]() mutable {
						struct ActiveEncoder
						{
							std::atomic<std::size_t>& active;
							explicit ActiveEncoder(std::atomic<std::size_t>& count) : active(count) { active.fetch_add(1, std::memory_order_relaxed); }
							~ActiveEncoder() { active.fetch_sub(1, std::memory_order_relaxed); }
						} activeEncoder(activeEncoders);
						const auto active = activeEncoders.load(std::memory_order_relaxed);
						auto observed = maximumActiveEncoders.load(std::memory_order_relaxed);
						while (observed < active && !maximumActiveEncoders.compare_exchange_weak(observed, active, std::memory_order_relaxed))
						{}
						return encodeDenseSuperTile(superTileIndex, filePath, std::move(tilePayloads), codec, rowCodec, columnCodec, rowStripHeight, columnStripWidth);
					}));
					if (benchmarkMetrics)
						benchmarkMetrics->maximumQueuedSuperTiles = std::max(benchmarkMetrics->maximumQueuedSuperTiles, encodingJobs.size());
				}
			}

			while (!encodingJobs.empty())
				collectEncodedSuperTile();

			const auto datasetProperties = dataset.getCreatePlist();
			const auto sourceType = dataset.getDataType();
			QString sourceLayout = QStringLiteral("contiguous");
			QString sourceElementType = QStringLiteral("other");
			switch (sourceType.getClass())
			{
				case H5T_FLOAT: sourceElementType = QStringLiteral("float"); break;
				case H5T_INTEGER: sourceElementType = QStringLiteral("integer"); break;
				case H5T_ENUM: sourceElementType = QStringLiteral("enum"); break;
				case H5T_STRING: sourceElementType = QStringLiteral("string"); break;
				case H5T_COMPOUND: sourceElementType = QStringLiteral("compound"); break;
				default: break;
			}
			if (datasetProperties.getLayout() == H5D_CHUNKED)
			{
				hsize_t sourceChunkDimensions[2] = {};
				datasetProperties.getChunk(2, sourceChunkDimensions);
				sourceLayout = QStringLiteral("chunked %1x%2").arg(sourceChunkDimensions[0]).arg(sourceChunkDimensions[1]);
				if (benchmarkMetrics)
				{
					benchmarkMetrics->sourceChunkRows = sourceChunkDimensions[0];
					benchmarkMetrics->sourceChunkColumns = sourceChunkDimensions[1];
				}
			}
			const auto totalMilliseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stagingStartTime).count());
			std::uint64_t packedFileBytes = 0;
			std::uint64_t rowStripCount = 0;
			std::uint64_t columnStripCount = 0;
			for (const auto& superTile : staging->superTiles)
				packedFileBytes += static_cast<std::uint64_t>(QFileInfo(superTile.path).size());
			for (const auto& tile : staging->tiles)
			{
				rowStripCount += tile.rowStrips.size();
				columnStripCount += tile.columnStrips.size();
			}
			const auto appendCount = rowStripCount + columnStripCount;
			const auto codecInputBytes = stagedBytes * 2ull;
			if (benchmarkMetrics)
			{
				benchmarkMetrics->sourceLayout = sourceLayout;
				benchmarkMetrics->sourceElementType = sourceElementType;
				benchmarkMetrics->sourceElementSizeBytes = sourceType.getSize();
				benchmarkMetrics->codecName = staging->codec->getName();
				benchmarkMetrics->targetElementType = static_cast<int>(elementType);
				benchmarkMetrics->elementSizeBytes = elementSize;
				benchmarkMetrics->elapsedMilliseconds = totalMilliseconds;
				benchmarkMetrics->hdf5ReadMilliseconds = readMilliseconds;
				benchmarkMetrics->encodeAndWriteWorkerMilliseconds = encodeAndWriteMilliseconds;
				benchmarkMetrics->stagedBytes = stagedBytes;
				benchmarkMetrics->codecInputBytes = codecInputBytes;
				benchmarkMetrics->packedFileBytes = packedFileBytes;
				benchmarkMetrics->tileCount = tileCount;
				benchmarkMetrics->superTileCount = staging->superTiles.size();
				benchmarkMetrics->rowStripCount = rowStripCount;
				benchmarkMetrics->columnStripCount = columnStripCount;
				benchmarkMetrics->rowStripPreparationNanoseconds = rowStripPreparationNanoseconds;
				benchmarkMetrics->rowStripEncodeNanoseconds = rowStripEncodeNanoseconds;
				benchmarkMetrics->rowStripWriteNanoseconds = rowStripWriteNanoseconds;
				benchmarkMetrics->columnStripPreparationNanoseconds = columnStripPreparationNanoseconds;
				benchmarkMetrics->columnStripEncodeNanoseconds = columnStripEncodeNanoseconds;
				benchmarkMetrics->columnStripWriteNanoseconds = columnStripWriteNanoseconds;
				benchmarkMetrics->finalizeNanoseconds = finalizeNanoseconds;
				benchmarkMetrics->maximumInFlightBytes = maximumInFlightBytes;
				benchmarkMetrics->maximumActiveEncoders = maximumActiveEncoders.load(std::memory_order_relaxed);
			}
			qInfo().noquote() << QStringLiteral("H5AD dense staging: %1 MiB in %2 ms; HDF5 reads %3 ms; encode/write %4 worker-ms; row strips: prepare %5 worker-ms, codec %6 worker-ms, write %7 worker-ms; column strips: prepare %8 worker-ms, codec %9 worker-ms, write %10 worker-ms; file finalize %11 worker-ms; encoder peak %12/%13; source %14; %15 tiles; %16 packed MiB; strip size %17; %18 row and %19 column strips; matrix %20x%21; tile %22x%23; supertile %24x%25; codec %26; codec input %27 MiB; append calls %28; Zstandard level %29")
				.arg(static_cast<double>(stagedBytes) / (1024.0 * 1024.0), 0, 'f', 1)
				.arg(totalMilliseconds)
				.arg(readMilliseconds)
				.arg(encodeAndWriteMilliseconds)
				.arg(static_cast<double>(rowStripPreparationNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(rowStripEncodeNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(rowStripWriteNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripPreparationNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripEncodeNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripWriteNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(finalizeNanoseconds) / 1.0e6, 0, 'f', 1)
				.arg(maximumActiveEncoders.load(std::memory_order_relaxed))
				.arg(maxInFlightSuperTiles)
				.arg(sourceLayout)
				.arg(tileCount)
				.arg(static_cast<double>(packedFileBytes) / (1024.0 * 1024.0), 0, 'f', 1)
				.arg(QStringLiteral("%1x%2").arg(staging->rowStripHeight).arg(staging->columnStripWidth))
				.arg(rowStripCount)
				.arg(columnStripCount)
				.arg(rows)
				.arg(columns)
				.arg(staging->rowTileSize)
				.arg(staging->columnTileSize)
				.arg(staging->superTileRows)
				.arg(staging->superTileColumns)
				.arg(staging->codec->getName())
				.arg(static_cast<double>(codecInputBytes) / (1024.0 * 1024.0), 0, 'f', 1)
				.arg(appendCount)
				.arg(staging->codec->getName() == QStringLiteral("zstd") ? zstdCompressionLevel : 0);
			return staging;
		}

		std::shared_ptr<StagedBlobReader> getStagedBlobReader(const StagedPointData& staging, const std::size_t superTileIndex)
		{
			if (superTileIndex >= staging.superTiles.size())
				throw std::out_of_range("Requested block references a missing H5AD packed super-tile");

			const std::lock_guard cacheLock(staging.readCache.mutex);
			auto readerIt = staging.readCache.readers.find(superTileIndex);
			if (readerIt != staging.readCache.readers.end())
				return readerIt->second;

			const auto& superTile = staging.superTiles[superTileIndex];
			auto reader = std::make_shared<StagedBlobReader>(superTile.path, staging.codec);
			staging.readCache.readers.emplace(superTileIndex, reader);
			return reader;
		}

		QByteArray readStagedBlock(const StagedPointData& staging, const std::size_t superTileIndex, const mv::util::PackedBlobBlock& block)
		{
			const StagedStripKey key { superTileIndex, block.offset };
			{
				const std::lock_guard cacheLock(staging.stripCache.mutex);
				auto cached = staging.stripCache.entries.find(key);
				if (cached != staging.stripCache.entries.end())
				{
					staging.stripCache.lru.splice(staging.stripCache.lru.begin(), staging.stripCache.lru, cached->second.lruPosition);
					return *cached->second.bytes;
				}
			}

			const auto reader = getStagedBlobReader(staging, superTileIndex);
			QByteArray decoded;
			{
				const std::lock_guard readerLock(reader->mutex);
				{
					const std::lock_guard cacheLock(staging.stripCache.mutex);
					auto cached = staging.stripCache.entries.find(key);
					if (cached != staging.stripCache.entries.end())
					{
						staging.stripCache.lru.splice(staging.stripCache.lru.begin(), staging.stripCache.lru, cached->second.lruPosition);
						return *cached->second.bytes;
					}
				}
				decoded = reader->reader.read(block);
			}

			if (static_cast<std::uint64_t>(decoded.size()) <= staging.stripCache.capacityBytes)
			{
				const std::lock_guard cacheLock(staging.stripCache.mutex);
				while (!staging.stripCache.lru.empty() && staging.stripCache.sizeBytes + static_cast<std::uint64_t>(decoded.size()) > staging.stripCache.capacityBytes)
				{
					const auto oldestKey = staging.stripCache.lru.back();
					const auto oldest = staging.stripCache.entries.find(oldestKey);
					if (oldest != staging.stripCache.entries.end())
					{
						staging.stripCache.sizeBytes -= static_cast<std::uint64_t>(oldest->second.bytes->size());
						staging.stripCache.entries.erase(oldest);
					}
					staging.stripCache.lru.pop_back();
				}
				staging.stripCache.lru.push_front(key);
				auto bytes = std::make_shared<QByteArray>(decoded);
				staging.stripCache.sizeBytes += static_cast<std::uint64_t>(bytes->size());
				staging.stripCache.entries.emplace(key, StagedStripCache::Entry { std::move(bytes), staging.stripCache.lru.begin() });
			}
			return decoded;
		}

		QByteArray readStagedRange(const StagedPointData& staging, const std::uint64_t firstRow, const std::uint64_t rowCount, const std::uint64_t firstColumn, const std::uint64_t columnCount)
		{
			if (firstRow > staging.rows || rowCount > staging.rows - firstRow || firstColumn > staging.columns || columnCount > staging.columns - firstColumn)
				throw std::out_of_range("Requested H5AD staged range is out of bounds");
			if (rowCount == 0 || columnCount == 0)
				return {};
			if (rowCount > static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max()) / columnCount / staging.elementSize)
				throw std::overflow_error("Requested H5AD staged range exceeds the supported size");

			QByteArray output(static_cast<qsizetype>(rowCount * columnCount * staging.elementSize), Qt::Uninitialized);
			auto* outputBytes = output.data();
			const auto lastRow = firstRow + rowCount;
			const auto lastColumn = firstColumn + columnCount;
			const auto firstTileRow = firstRow / staging.rowTileSize;
			const auto lastTileRow = (lastRow - 1) / staging.rowTileSize;
			const auto firstTileColumn = firstColumn / staging.columnTileSize;
			const auto lastTileColumn = (lastColumn - 1) / staging.columnTileSize;
			const auto processTile = [&](const std::uint64_t tileRow, const std::uint64_t tileColumn) {
				const auto tileIndex = static_cast<std::size_t>(tileRow * staging.tileColumns + tileColumn);
				const auto& tile = staging.tiles.at(tileIndex);
				const auto tileFirstRow = std::max(firstRow, tile.rowOffset);
				const auto tileLastRow = std::min(lastRow, tile.rowOffset + tile.rows);
				const auto tileFirstColumn = std::max(firstColumn, tile.columnOffset);
				const auto tileLastColumn = std::min(lastColumn, tile.columnOffset + tile.columns);
				if (tile.rowStrips.empty() || tile.columnStrips.empty())
					throw std::runtime_error("Row/column strip metadata is missing for an H5AD tile");

				std::uint64_t rowCost = 0;
				for (const auto& strip : tile.rowStrips)
					if (strip.rowOffset < tileLastRow - tile.rowOffset && strip.rowOffset + strip.rows > tileFirstRow - tile.rowOffset)
						rowCost += strip.block.uncompressedSize;
				std::uint64_t columnCost = 0;
				for (const auto& strip : tile.columnStrips)
					if (strip.columnOffset < tileLastColumn - tile.columnOffset && strip.columnOffset + strip.columns > tileFirstColumn - tile.columnOffset)
						columnCost += strip.block.uncompressedSize;

				const auto copyStrip = [&](const StagedPackedTile::Strip& strip, const bool rowOriented) {
					const auto stripStart = rowOriented ? strip.rowOffset : strip.columnOffset;
					const auto requestStart = rowOriented ? tileFirstRow - tile.rowOffset : tileFirstColumn - tile.columnOffset;
					const auto requestEnd = rowOriented ? tileLastRow - tile.rowOffset : tileLastColumn - tile.columnOffset;
					const auto stripExtent = rowOriented ? strip.rows : strip.columns;
					if (stripStart >= requestEnd || stripStart + stripExtent <= requestStart)
						return;

					const auto stripBytes = readStagedBlock(staging, tile.superTileIndex, strip.block);
					if (stripBytes.size() != static_cast<qsizetype>(strip.block.uncompressedSize))
						throw std::runtime_error("Decoded H5AD strip has an unexpected size");
					const auto localFirstRow = rowOriented ? std::max(tileFirstRow - tile.rowOffset, strip.rowOffset) : tileFirstRow - tile.rowOffset;
					const auto localLastRow = rowOriented ? std::min(tileLastRow - tile.rowOffset, strip.rowOffset + strip.rows) : tileLastRow - tile.rowOffset;
					const auto localFirstColumn = tileFirstColumn - tile.columnOffset;
					const auto localLastColumn = tileLastColumn - tile.columnOffset;
					for (auto row = localFirstRow; row < localLastRow; ++row)
					{
						const auto copyFirstColumn = rowOriented ? localFirstColumn : std::max(localFirstColumn, strip.columnOffset);
						const auto copyLastColumn = rowOriented ? localLastColumn : std::min(localLastColumn, strip.columnOffset + strip.columns);
						const auto sourceColumn = rowOriented ? copyFirstColumn : copyFirstColumn - strip.columnOffset;
						const auto sourceRow = rowOriented ? row - strip.rowOffset : row;
						const auto sourceWidth = rowOriented ? tile.columns : strip.columns;
						const auto destinationOffset = ((tile.rowOffset + row - firstRow) * columnCount + (tile.columnOffset + copyFirstColumn - firstColumn)) * staging.elementSize;
						const auto sourceOffset = (sourceRow * sourceWidth + sourceColumn) * staging.elementSize;
						const auto copyBytes = (copyLastColumn - copyFirstColumn) * staging.elementSize;
						std::memcpy(outputBytes + destinationOffset, stripBytes.constData() + sourceOffset, static_cast<std::size_t>(copyBytes));
					}
				};

				if (rowCost <= columnCost)
				{
					for (const auto& strip : tile.rowStrips)
						copyStrip(strip, true);
				}
				else
				{
					for (const auto& strip : tile.columnStrips)
						copyStrip(strip, false);
				}
			};

			constexpr std::size_t maxConcurrentStripReads = 8;
			std::deque<std::future<void>> rangeJobs;
			for (auto tileRow = firstTileRow; tileRow <= lastTileRow; ++tileRow)
			{
				for (auto tileColumn = firstTileColumn; tileColumn <= lastTileColumn; ++tileColumn)
				{
					rangeJobs.emplace_back(std::async(std::launch::async, processTile, tileRow, tileColumn));
					if (rangeJobs.size() >= maxConcurrentStripReads)
					{
						rangeJobs.front().get();
						rangeJobs.pop_front();
					}
				}
			}
			while (!rangeJobs.empty())
			{
				rangeJobs.front().get();
				rangeJobs.pop_front();
			}
			return output;
		}

		QByteArray readStagedTile(const StagedPointData& staging, const std::uint64_t rowOffset, const std::uint64_t columnOffset, const std::uint64_t rows, const std::uint64_t columns)
		{
			const auto tileRow = rowOffset / staging.rowTileSize;
			const auto tileColumn = columnOffset / staging.columnTileSize;
			const auto tileIndex = static_cast<std::size_t>(tileRow * staging.tileColumns + tileColumn);
			if (tileIndex >= staging.tiles.size())
				throw std::out_of_range("Requested tile is not present in H5AD packed staging");

			const auto& tile = staging.tiles[tileIndex];
			if (tile.rowOffset != rowOffset || tile.columnOffset != columnOffset || tile.rows != rows || tile.columns != columns)
				throw std::out_of_range("Requested tile does not match H5AD packed staging geometry");
			if (tile.superTileIndex >= staging.superTiles.size())
				throw std::out_of_range("Requested tile references a missing H5AD packed super-tile");
			return readStagedRange(staging, rowOffset, rows, columnOffset, columns);
		}

		std::unique_ptr<mv::pointdata::storage::PointsStorageBackend> createStagedTiledBackend(const std::uint64_t rows, const std::uint64_t columns, const Points::ElementTypeSpecifier elementType, const mv::pointdata::storage::StorageBackendConfiguration& configuration, const std::shared_ptr<StagedPointData>& staging)
		{
			auto creation = std::make_shared<mv::pointdata::storage::TiledStorageBackendCreationOptions>();
			creation->rows = rows;
			creation->columns = columns;
			creation->elementSize = getTiledElementSize(elementType);
			creation->elementTypeIndex = static_cast<std::uint32_t>(elementType);
			creation->rowTileSize = configuration.rowTileSize;
			creation->columnTileSize = configuration.columnTileSize;
			creation->cacheCapacity = configuration.cacheCapacity;
			creation->cacheCapacityBytes = configuration.cacheCapacityBytes;
			creation->packedTiles = configuration.packedTiles;
			creation->superTileRows = configuration.superTileRows;
			creation->superTileColumns = configuration.superTileColumns;
			creation->tileCodecName = configuration.tileCodecName;
			creation->loaderThreadSafe = true;
			creation->generator = [staging](const std::uint64_t rowOffset, const std::uint64_t columnOffset, const std::uint64_t tileRows, const std::uint64_t tileColumns) {
				return readStagedTile(*staging, rowOffset, columnOffset, tileRows, tileColumns);
			};
			auto tiledStorage = mv::pointdata::storage::TiledPointsStorageBackend::create(*creation);
			auto tiledBackend = std::make_unique<mv::pointdata::storage::TiledPointsStorageBackend>(tiledStorage, static_cast<std::uint32_t>(elementType));
			tiledBackend->setRangeLoader([staging](const std::uint64_t firstRow, const std::uint64_t rowCount, const std::uint64_t firstColumn, const std::uint64_t columnCount) {
				return readStagedRange(*staging, firstRow, rowCount, firstColumn, columnCount);
			});
			return tiledBackend;
		}

		template<typename T>
		std::vector<T> readH5ADRange(const H5::DataSet& dataset, const std::uint64_t offset, const std::uint64_t count, const H5::DataType& readType)
		{
			std::vector<T> values(static_cast<std::size_t>(count));
			const hsize_t start[] = { offset };
			const hsize_t extent[] = { count };
			H5::DataSpace fileSpace = dataset.getSpace();
			fileSpace.selectHyperslab(H5S_SELECT_SET, extent, start);
			H5::DataSpace memorySpace(1, extent);
			dataset.read(values.data(), readType, memorySpace, fileSpace);
			return values;
		}

		template<typename T>
		std::vector<T> readH5ADSelection(const H5::DataSet& dataset, const std::vector<std::uint64_t>& positions, const H5::DataType& readType)
		{
			if (positions.empty())
				return {};
			std::vector<hsize_t> coordinates;
			coordinates.reserve(positions.size());
			for (const auto position : positions)
				coordinates.push_back(static_cast<hsize_t>(position));
			std::vector<T> values(positions.size());
			H5::DataSpace fileSpace = dataset.getSpace();
			fileSpace.selectElements(H5S_SELECT_SET, static_cast<hsize_t>(coordinates.size()), coordinates.data());
			const hsize_t memoryDimensions[] = { static_cast<hsize_t>(positions.size()) };
			H5::DataSpace memorySpace(1, memoryDimensions);
			dataset.read(values.data(), readType, memorySpace, fileSpace);
			return values;
		}

		std::shared_ptr<StagedPointData> stageSparseData(const H5::DataSet& dataSet, const H5::DataSet& indicesSet, const H5::DataSet& indptrSet, const std::uint64_t rows, const std::uint64_t columns, const std::uint64_t sourceColumns, const std::vector<std::int32_t>& selectedDimensions, const QString& stagingRoot, const PointData::ElementTypeSpecifier elementType, const pointdata::storage::StorageBackendConfiguration& configuration, const std::size_t bucketingThreadCount, const std::size_t stagingThreadCount, const std::size_t rowChunkTileFactor, const H5AD::ProgressCallback& progress, const int zstdCompressionLevel, H5AD::SparseStagingBenchmarkMetrics* benchmark, const std::vector<std::uint64_t>& rowOrder = {})
		{
			struct SparseTileEntry
			{
				std::uint64_t index = 0;
				std::uint64_t row = 0;
			};
			struct PendingEncoding
			{
				std::future<DenseSuperTileResult> future;
				std::uint64_t bytes = 0;
			};
			struct ActiveCounter
			{
				std::atomic<std::size_t>& counter;
				explicit ActiveCounter(std::atomic<std::size_t>& activeCounter) : counter(activeCounter) { counter.fetch_add(1, std::memory_order_relaxed); }
				~ActiveCounter() { counter.fetch_sub(1, std::memory_order_relaxed); }
			};
			struct ScopeExit
			{
				std::function<void()> callback;
				~ScopeExit() { if (callback) callback(); }
			};

			const auto elementSize = getTiledElementSize(elementType);
			std::vector<std::int64_t> columnRemap;
			if (!selectedDimensions.empty() && selectedDimensions.size() < sourceColumns)
			{
				columnRemap.assign(static_cast<std::size_t>(sourceColumns), -1);
				for (std::size_t destination = 0; destination < selectedDimensions.size(); ++destination)
				{
					const auto source = selectedDimensions[destination];
					if (source < 0 || static_cast<std::uint64_t>(source) >= sourceColumns)
						throw std::out_of_range("Selected H5AD dimension index is out of range");
					columnRemap[static_cast<std::size_t>(source)] = static_cast<std::int64_t>(destination);
				}
			}
			const auto sourceValueCount = static_cast<std::uint64_t>(dataSet.getSpace().getSimpleExtentNpoints());
			const auto sourceValueElementSize = dataSet.getDataType().getSize();
			const auto sourceIndexElementSize = indicesSet.getDataType().getSize();
			const auto sourcePointerElementSize = indptrSet.getDataType().getSize();
			std::uint64_t totalEncodedStripCount = 0;
			const auto configuredTileRows = (rows + configuration.rowTileSize - 1) / configuration.rowTileSize;
			const auto configuredTileColumns = (columns + configuration.columnTileSize - 1) / configuration.columnTileSize;
			for (std::uint64_t tileRow = 0; tileRow < configuredTileRows; ++tileRow)
			{
				const auto tileHeight = std::min<std::uint64_t>(configuration.rowTileSize, rows - tileRow * configuration.rowTileSize);
				totalEncodedStripCount += (tileHeight / configuration.rowStripHeight + (tileHeight % configuration.rowStripHeight != 0)) * configuredTileColumns;
			}
			for (std::uint64_t tileColumn = 0; tileColumn < configuredTileColumns; ++tileColumn)
			{
				const auto tileWidth = std::min<std::uint64_t>(configuration.columnTileSize, columns - tileColumn * configuration.columnTileSize);
				totalEncodedStripCount += (tileWidth / configuration.columnStripWidth + (tileWidth % configuration.columnStripWidth != 0)) * configuredTileRows;
			}
			std::atomic<std::uint64_t> completedEncodedStripCount = 0;
			const auto staging = std::make_shared<StagedPointData>();
			staging->rows = rows;
			staging->columns = columns;
			staging->elementSize = elementSize;
			staging->rowTileSize = configuration.rowTileSize;
			staging->columnTileSize = configuration.columnTileSize;
			staging->superTileRows = configuration.superTileRows;
			staging->superTileColumns = configuration.superTileColumns;
			staging->rowStripHeight = configuration.rowStripHeight;
			staging->columnStripWidth = configuration.columnStripWidth;
			staging->stripCache.capacityBytes = std::min<std::uint64_t>(configuration.cacheCapacityBytes, 256ull * 1024ull * 1024ull);
			staging->tileRows = (rows + staging->rowTileSize - 1) / staging->rowTileSize;
			staging->tileColumns = (columns + staging->columnTileSize - 1) / staging->columnTileSize;
			staging->codec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
			const auto stagingDirectory = createStagingDirectory(stagingRoot, rows, columns, elementSize, configuration, staging->codec);
			staging->stagingDirectory = stagingDirectory;
			const auto tileCount = staging->tileRows * staging->tileColumns;
			staging->tiles.resize(static_cast<std::size_t>(tileCount));
			std::uint64_t completedTileCount = 0;
			const auto effectiveBucketingWorkerCount = std::max<std::size_t>(1, bucketingThreadCount);
			const auto maxPendingEncoders = std::max<std::size_t>(1, stagingThreadCount);
			const auto detectedWorkerCount = std::thread::hardware_concurrency();
			const auto stripWorkerCount = std::max<std::size_t>(1, std::min<std::size_t>(64, detectedWorkerCount == 0 ? 1 : detectedWorkerCount));
			auto stripWorkerPool = std::make_unique<StripWorkerPool>(stripWorkerCount);
			const auto requestedChunkTileRows = std::max<std::size_t>(staging->superTileRows, rowChunkTileFactor);
			const auto chunkTileRows = ((requestedChunkTileRows + staging->superTileRows - 1) / staging->superTileRows) * staging->superTileRows;
			constexpr std::uint64_t maxPendingTileBytes = 8ull * 1024ull * 1024ull * 1024ull;
			const auto columnSuperTileCount = (staging->tileColumns + staging->superTileColumns - 1) / staging->superTileColumns;
			std::deque<PendingEncoding> pending;
			std::uint64_t pendingBytes = 0;
			std::atomic<std::uint64_t> hdf5ReadMilliseconds = 0;
			std::atomic<std::uint64_t> indptrReadMilliseconds = 0;
			std::atomic<std::uint64_t> indicesReadMilliseconds = 0;
			std::atomic<std::uint64_t> valuesReadMilliseconds = 0;
			std::atomic<std::uint64_t> hdf5ReadCalls = 0;
			std::atomic<std::uint64_t> indptrReadCalls = 0;
			std::atomic<std::uint64_t> indicesReadCalls = 0;
			std::atomic<std::uint64_t> valuesReadCalls = 0;
			std::atomic<std::uint64_t> stagedNonZeroCount = 0;
			std::atomic<std::uint64_t> bucketingWorkerMilliseconds = 0;
			std::atomic<std::uint64_t> materializationWorkerMilliseconds = 0;
			std::atomic<std::uint64_t> encodeAndWriteWorkerMilliseconds = 0;
			std::atomic<std::uint64_t> rowStripPreparationNanoseconds = 0;
			std::atomic<std::uint64_t> rowStripEncodeNanoseconds = 0;
			std::atomic<std::uint64_t> rowStripWriteNanoseconds = 0;
			std::atomic<std::uint64_t> rowStripWorkerCpuNanoseconds = 0;
			std::atomic<std::uint64_t> rowWriterLockWaitNanoseconds = 0;
			std::atomic<std::uint64_t> rowWriterLockHoldNanoseconds = 0;
			std::atomic<std::uint64_t> columnStripPreparationNanoseconds = 0;
			std::atomic<std::uint64_t> columnStripEncodeNanoseconds = 0;
			std::atomic<std::uint64_t> columnStripWriteNanoseconds = 0;
			std::atomic<std::uint64_t> columnStripWorkerCpuNanoseconds = 0;
			std::atomic<std::uint64_t> columnWriterLockWaitNanoseconds = 0;
			std::atomic<std::uint64_t> columnWriterLockHoldNanoseconds = 0;
			std::atomic<std::uint64_t> pendingFutureWaitNanoseconds = 0;
			std::atomic<std::uint64_t> finalizeNanoseconds = 0;
			std::atomic<std::size_t> activeBucketers = 0;
			std::atomic<std::size_t> maximumActiveBucketers = 0;
			std::atomic<std::size_t> activeEncoders = 0;
			std::atomic<std::size_t> maximumActiveEncoders = 0;
			std::atomic<std::size_t> maximumPendingSuperTiles = 0;
			std::atomic<std::uint64_t> maximumPendingBytes = 0;
			const auto stagingStart = std::chrono::steady_clock::now();
			bool stagingCompleted = false;
			const auto updateBenchmark = [&]() {
				if (!benchmark)
					return;
				std::uint64_t packedFileBytes = 0;
				for (const auto& superTile : staging->superTiles)
					packedFileBytes += static_cast<std::uint64_t>(QFileInfo(superTile.path).size());
				benchmark->sourceElementType = dataSet.getDataType().getClass() == H5T_FLOAT ? QStringLiteral("float") : QStringLiteral("numeric");
				benchmark->codecName = staging->codec->getName();
				benchmark->storedEntryCount = stagedNonZeroCount.load(std::memory_order_relaxed);
				benchmark->inputValueBytes = sourceValueCount * sourceValueElementSize;
				benchmark->inputIndexBytes = sourceValueCount * sourceIndexElementSize;
				benchmark->inputPointerBytes = (rows + 1) * sourcePointerElementSize;
				benchmark->denseEquivalentBytes = rows * columns * elementSize;
				benchmark->stagedBytes = benchmark->denseEquivalentBytes;
				benchmark->codecInputBytes = rows * columns * elementSize * 2ull;
				benchmark->packedFileBytes = packedFileBytes;
				benchmark->tileCount = staging->tiles.size();
				benchmark->superTileCount = staging->superTiles.size();
				benchmark->chunkCount = (staging->tileRows + chunkTileRows - 1) / chunkTileRows;
				benchmark->rowsPerChunk = chunkTileRows * staging->rowTileSize;
				benchmark->hdf5ReadCalls = hdf5ReadCalls.load(std::memory_order_relaxed);
				benchmark->indptrReadCalls = indptrReadCalls.load(std::memory_order_relaxed);
				benchmark->indicesReadCalls = indicesReadCalls.load(std::memory_order_relaxed);
				benchmark->valuesReadCalls = valuesReadCalls.load(std::memory_order_relaxed);
				benchmark->hdf5ReadMilliseconds = hdf5ReadMilliseconds.load(std::memory_order_relaxed);
				benchmark->indptrReadMilliseconds = indptrReadMilliseconds.load(std::memory_order_relaxed);
				benchmark->indicesReadMilliseconds = indicesReadMilliseconds.load(std::memory_order_relaxed);
				benchmark->valuesReadMilliseconds = valuesReadMilliseconds.load(std::memory_order_relaxed);
				benchmark->bucketingMilliseconds = bucketingWorkerMilliseconds.load(std::memory_order_relaxed);
				benchmark->materializationWorkerMilliseconds = materializationWorkerMilliseconds.load(std::memory_order_relaxed);
				benchmark->encodeAndWriteWorkerMilliseconds = encodeAndWriteWorkerMilliseconds.load(std::memory_order_relaxed);
				benchmark->rowStripPreparationNanoseconds = rowStripPreparationNanoseconds.load(std::memory_order_relaxed);
				benchmark->rowStripEncodeNanoseconds = rowStripEncodeNanoseconds.load(std::memory_order_relaxed);
				benchmark->rowStripWriteNanoseconds = rowStripWriteNanoseconds.load(std::memory_order_relaxed);
				benchmark->rowStripWorkerCpuNanoseconds = rowStripWorkerCpuNanoseconds.load(std::memory_order_relaxed);
				benchmark->rowWriterLockWaitNanoseconds = rowWriterLockWaitNanoseconds.load(std::memory_order_relaxed);
				benchmark->rowWriterLockHoldNanoseconds = rowWriterLockHoldNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnStripPreparationNanoseconds = columnStripPreparationNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnStripEncodeNanoseconds = columnStripEncodeNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnStripWriteNanoseconds = columnStripWriteNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnStripWorkerCpuNanoseconds = columnStripWorkerCpuNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnWriterLockWaitNanoseconds = columnWriterLockWaitNanoseconds.load(std::memory_order_relaxed);
				benchmark->columnWriterLockHoldNanoseconds = columnWriterLockHoldNanoseconds.load(std::memory_order_relaxed);
				benchmark->pendingFutureWaitNanoseconds = pendingFutureWaitNanoseconds.load(std::memory_order_relaxed);
				benchmark->finalizeNanoseconds = finalizeNanoseconds.load(std::memory_order_relaxed);
				benchmark->elapsedMilliseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stagingStart).count());
				benchmark->maximumPendingBytes = maximumPendingBytes.load(std::memory_order_relaxed);
				benchmark->pendingByteLimit = maxPendingTileBytes;
				benchmark->maximumActiveBucketers = maximumActiveBucketers.load(std::memory_order_relaxed);
				benchmark->maximumActiveEncoders = maximumActiveEncoders.load(std::memory_order_relaxed);
				benchmark->maximumPendingEncoders = maxPendingEncoders;
				benchmark->maximumPendingSuperTiles = maximumPendingSuperTiles.load(std::memory_order_relaxed);
				benchmark->bucketingWorkers = effectiveBucketingWorkerCount;
				benchmark->stagingWorkers = maxPendingEncoders;
				benchmark->stripWorkerPoolSize = stripWorkerCount;
				benchmark->maximumActiveStripWorkers = stripWorkerPool ? stripWorkerPool->maximumActiveWorkers() : 0;
				benchmark->completed = stagingCompleted;
			};
			ScopeExit benchmarkScope { updateBenchmark };
			float reportedProgress = 0.0f;
			float lastProgressCallbackValue = 0.0f;
			float sourceProgress = 0.0f;
			auto lastProgressLog = stagingStart;
			auto lastProgressCallbackUpdate = stagingStart;
			bool hasReportedProgress = false;
			const QString currentChunkDescription = QStringLiteral("Staging sparse HDF5 data");
			auto reportProgress = [&](const float value, const QString& description = QStringLiteral("Staging sparse HDF5 data")) {
				reportedProgress = std::max(reportedProgress, value);
				const auto now = std::chrono::steady_clock::now();
				if (!hasReportedProgress || now - lastProgressCallbackUpdate >= std::chrono::milliseconds(200) || reportedProgress >= 1.0f)
				{
					lastProgressCallbackValue = reportedProgress;
					lastProgressCallbackUpdate = now;
					hasReportedProgress = true;
				}
				if (progress)
					progress(lastProgressCallbackValue, description);
				if (now - lastProgressLog >= std::chrono::seconds(10))
				{
					qInfo().noquote() << QStringLiteral("H5AD sparse CSR staging progress: encoded %1/%2 tiles; HDF5 reads %3 ms; active bucketers %4/%5; encoders %6/%7; queued supertiles %8/%9; pending payload %10 MiB (peak %11 MiB); elapsed %12 ms; writer lock wait row/column %13/%14 ms; queue wait %15 ms")
						.arg(completedTileCount)
						.arg(tileCount)
						.arg(hdf5ReadMilliseconds.load(std::memory_order_relaxed))
						.arg(activeBucketers.load(std::memory_order_relaxed))
						.arg(effectiveBucketingWorkerCount)
						.arg(activeEncoders.load(std::memory_order_relaxed))
						.arg(maxPendingEncoders)
						.arg(pending.size())
						.arg(maxPendingEncoders)
						.arg(static_cast<double>(pendingBytes) / (1024.0 * 1024.0), 0, 'f', 1)
						.arg(static_cast<double>(maximumPendingBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0), 0, 'f', 1)
						.arg(std::chrono::duration_cast<std::chrono::milliseconds>(now - stagingStart).count())
						.arg(static_cast<double>(rowWriterLockWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
						.arg(static_cast<double>(columnWriterLockWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
						.arg(static_cast<double>(pendingFutureWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1);
					lastProgressLog = now;
				}
			};
			auto updateMaximum = [](std::atomic<std::size_t>& maximum, const std::size_t value) {
				auto observed = maximum.load(std::memory_order_relaxed);
				while (observed < value && !maximum.compare_exchange_weak(observed, value, std::memory_order_relaxed))
				{}
			};
			auto collectReady = [&]() {
				const auto waitStart = std::chrono::steady_clock::now();
				auto lastReportedStripCount = completedEncodedStripCount.load(std::memory_order_relaxed);
				std::size_t readyIndex = pending.size();
				while (readyIndex == pending.size())
				{
					for (std::size_t pendingIndex = 0; pendingIndex < pending.size(); ++pendingIndex)
						if (pending[pendingIndex].future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
						{
							readyIndex = pendingIndex;
							break;
						}
					if (readyIndex < pending.size())
						break;

					const auto currentStripCount = completedEncodedStripCount.load(std::memory_order_relaxed);
					if (totalEncodedStripCount > 0 && currentStripCount != lastReportedStripCount)
					{
						const auto encodedProgress = static_cast<float>(currentStripCount) / static_cast<float>(totalEncodedStripCount);
						reportProgress(0.5f * (sourceProgress + encodedProgress), currentChunkDescription);
						lastReportedStripCount = currentStripCount;
					}
					if (!pending.empty())
						pending.front().future.wait_for(std::chrono::milliseconds(50));
				}
				auto completedJob = std::move(pending[readyIndex]);
				auto encoded = completedJob.future.get();
				const auto waitNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count());
				pendingFutureWaitNanoseconds.fetch_add(waitNanoseconds, std::memory_order_relaxed);
				if (waitNanoseconds >= 1000000000ull)
					qInfo().noquote() << QStringLiteral("H5AD sparse CSR staging waited %1 ms for supertile %2; %3/%4 tiles encoded, pending payload %5 MiB")
						.arg(static_cast<double>(waitNanoseconds) / 1.0e6, 0, 'f', 1)
						.arg(encoded.superTileIndex)
						.arg(completedTileCount)
						.arg(tileCount)
						.arg(static_cast<double>(pendingBytes) / (1024.0 * 1024.0), 0, 'f', 1);
				encodeAndWriteWorkerMilliseconds.fetch_add(encoded.encodeAndWriteMilliseconds, std::memory_order_relaxed);
				rowStripPreparationNanoseconds.fetch_add(encoded.rowStripPreparationNanoseconds, std::memory_order_relaxed);
				rowStripEncodeNanoseconds.fetch_add(encoded.rowStripEncodeNanoseconds, std::memory_order_relaxed);
				rowStripWriteNanoseconds.fetch_add(encoded.rowStripWriteNanoseconds, std::memory_order_relaxed);
				rowStripWorkerCpuNanoseconds.fetch_add(encoded.rowStripCpuNanoseconds, std::memory_order_relaxed);
				rowWriterLockWaitNanoseconds.fetch_add(encoded.rowWriterLockWaitNanoseconds, std::memory_order_relaxed);
				rowWriterLockHoldNanoseconds.fetch_add(encoded.rowWriterLockHoldNanoseconds, std::memory_order_relaxed);
				columnStripPreparationNanoseconds.fetch_add(encoded.columnStripPreparationNanoseconds, std::memory_order_relaxed);
				columnStripEncodeNanoseconds.fetch_add(encoded.columnStripEncodeNanoseconds, std::memory_order_relaxed);
				columnStripWriteNanoseconds.fetch_add(encoded.columnStripWriteNanoseconds, std::memory_order_relaxed);
				columnStripWorkerCpuNanoseconds.fetch_add(encoded.columnStripCpuNanoseconds, std::memory_order_relaxed);
				columnWriterLockWaitNanoseconds.fetch_add(encoded.columnWriterLockWaitNanoseconds, std::memory_order_relaxed);
				columnWriterLockHoldNanoseconds.fetch_add(encoded.columnWriterLockHoldNanoseconds, std::memory_order_relaxed);
				finalizeNanoseconds.fetch_add(encoded.finalizeNanoseconds, std::memory_order_relaxed);
				pendingBytes -= completedJob.bytes;
				pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(readyIndex));
				staging->superTiles[encoded.superTileIndex] = { encoded.path };
				for (auto& encodedTile : encoded.blocks)
				{
					auto& tile = staging->tiles[encodedTile.tileIndex];
					tile.rowStrips = std::move(encodedTile.rowStrips);
					tile.columnStrips = std::move(encodedTile.columnStrips);
					++completedTileCount;
				}
				const auto encodedProgress = static_cast<float>(completedTileCount) / static_cast<float>(tileCount);
				reportProgress(0.5f * (sourceProgress + encodedProgress), currentChunkDescription);
			};
			reportProgress(0.0f, currentChunkDescription);

			for (std::uint64_t superTileRow = 0; superTileRow < staging->tileRows; superTileRow += chunkTileRows)
			{
				reportProgress(reportedProgress, currentChunkDescription);
				const auto sourceRowOffset = superTileRow * staging->rowTileSize;
				const auto lastTileRow = std::min<std::uint64_t>(staging->tileRows, superTileRow + chunkTileRows);
				const auto superTileRowCount = std::min<std::uint64_t>((lastTileRow - superTileRow) * staging->rowTileSize, rows - sourceRowOffset);
				const auto readStart = std::chrono::steady_clock::now();
				const auto pointerReadStart = std::chrono::steady_clock::now();
				std::vector<std::uint64_t> indptr;
				std::vector<std::uint64_t> indices;
				std::vector<float> values;
				std::vector<std::uint64_t> entryPositions;
				std::uint64_t valueCount = 0;
				std::uint64_t sourceEntryOffset = 0;
				if (rowOrder.empty())
				{
					indptr = readH5ADRange<std::uint64_t>(indptrSet, sourceRowOffset, superTileRowCount + 1, H5::PredType::NATIVE_UINT64);
					sourceEntryOffset = indptr.front();
					valueCount = indptr.back() - sourceEntryOffset;
					for (auto& pointer : indptr)
						pointer -= sourceEntryOffset;
				}
				else
				{
					std::vector<std::uint64_t> pointerPositions;
					pointerPositions.reserve(static_cast<std::size_t>(superTileRowCount * 2));
					for (std::uint64_t outputRow = sourceRowOffset; outputRow < sourceRowOffset + superTileRowCount; ++outputRow)
					{
						const auto sourceRow = rowOrder.at(static_cast<std::size_t>(outputRow));
						if (sourceRow >= rows)
							throw std::out_of_range("Sparse H5AD row order contains an invalid source row");
						pointerPositions.push_back(sourceRow);
						pointerPositions.push_back(sourceRow + 1);
					}
					std::sort(pointerPositions.begin(), pointerPositions.end());
					pointerPositions.erase(std::unique(pointerPositions.begin(), pointerPositions.end()), pointerPositions.end());
					const auto selectedPointers = readH5ADSelection<std::uint64_t>(indptrSet, pointerPositions, H5::PredType::NATIVE_UINT64);
					const auto getPointer = [&pointerPositions, &selectedPointers](const std::uint64_t position) {
						const auto it = std::lower_bound(pointerPositions.cbegin(), pointerPositions.cend(), position);
						if (it == pointerPositions.cend() || *it != position)
							throw std::runtime_error("Sparse H5AD row pointer is missing");
						return selectedPointers[static_cast<std::size_t>(std::distance(pointerPositions.cbegin(), it))];
					};

					indptr.resize(static_cast<std::size_t>(superTileRowCount) + 1, 0);
					for (std::uint64_t localRow = 0; localRow < superTileRowCount; ++localRow)
					{
						const auto sourceRow = rowOrder.at(static_cast<std::size_t>(sourceRowOffset + localRow));
						const auto firstEntry = getPointer(sourceRow);
						const auto lastEntry = getPointer(sourceRow + 1);
						if (lastEntry < firstEntry)
							throw std::runtime_error("Sparse H5AD row pointers are not monotonic");
						const auto rowEntryCount = lastEntry - firstEntry;
						if (rowEntryCount > std::numeric_limits<std::size_t>::max() - entryPositions.size())
							throw std::overflow_error("Sparse H5AD row chunk is too large to reorder");
						for (auto entry = firstEntry; entry < lastEntry; ++entry)
							entryPositions.push_back(entry);
						indptr[static_cast<std::size_t>(localRow + 1)] = entryPositions.size();
					}
					valueCount = static_cast<std::uint64_t>(entryPositions.size());
				}
				indptrReadMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - pointerReadStart).count()), std::memory_order_relaxed);
				hdf5ReadCalls.fetch_add(1, std::memory_order_relaxed);
				indptrReadCalls.fetch_add(1, std::memory_order_relaxed);
				auto componentReadStart = std::chrono::steady_clock::now();
				indices = valueCount > 0
					? (rowOrder.empty() ? readH5ADRange<std::uint64_t>(indicesSet, sourceEntryOffset, valueCount, H5::PredType::NATIVE_UINT64) : readH5ADSelection<std::uint64_t>(indicesSet, entryPositions, H5::PredType::NATIVE_UINT64))
					: std::vector<std::uint64_t>();
				indicesReadMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - componentReadStart).count()), std::memory_order_relaxed);
				if (valueCount > 0)
				{
					hdf5ReadCalls.fetch_add(1, std::memory_order_relaxed);
					indicesReadCalls.fetch_add(1, std::memory_order_relaxed);
				}
				componentReadStart = std::chrono::steady_clock::now();
				values = valueCount > 0
					? (rowOrder.empty() ? readH5ADRange<float>(dataSet, sourceEntryOffset, valueCount, H5::PredType::NATIVE_FLOAT) : readH5ADSelection<float>(dataSet, entryPositions, H5::PredType::NATIVE_FLOAT))
					: std::vector<float>();
				valuesReadMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - componentReadStart).count()), std::memory_order_relaxed);
				if (valueCount > 0)
				{
					hdf5ReadCalls.fetch_add(1, std::memory_order_relaxed);
					valuesReadCalls.fetch_add(1, std::memory_order_relaxed);
				}
				hdf5ReadMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - readStart).count()), std::memory_order_relaxed);
				sourceProgress = static_cast<float>(lastTileRow) / static_cast<float>(staging->tileRows);
				const auto encodedProgress = static_cast<float>(completedTileCount) / static_cast<float>(tileCount);
				reportProgress(0.5f * (sourceProgress + encodedProgress), currentChunkDescription);

				const auto activeWorkerCount = std::max<std::size_t>(1, std::min<std::size_t>(effectiveBucketingWorkerCount, static_cast<std::size_t>(superTileRowCount)));
				std::vector<std::vector<std::vector<SparseTileEntry>>> entriesByWorkerAndColumn(activeWorkerCount, std::vector<std::vector<SparseTileEntry>>(static_cast<std::size_t>(columnSuperTileCount)));
				std::vector<std::future<void>> bucketJobs;
				bucketJobs.reserve(activeWorkerCount);
				const auto bucketingStart = std::chrono::steady_clock::now();
				for (std::size_t workerIndex = 0; workerIndex < activeWorkerCount; ++workerIndex)
				{
					const auto firstRow = superTileRowCount * workerIndex / activeWorkerCount;
					const auto lastRow = superTileRowCount * (workerIndex + 1) / activeWorkerCount;
					bucketJobs.emplace_back(std::async(std::launch::async, [&, workerIndex, firstRow, lastRow]() {
					ActiveCounter activeCounter(activeBucketers);
					const auto active = activeBucketers.load(std::memory_order_relaxed);
						updateMaximum(maximumActiveBucketers, active);
						auto& workerBuckets = entriesByWorkerAndColumn[workerIndex];
						for (auto row = firstRow; row < lastRow; ++row)
						{
							const auto begin = indptr[static_cast<std::size_t>(row)];
							const auto end = indptr[static_cast<std::size_t>(row + 1)];
							for (auto index = begin; index < end; ++index)
							{
								auto& column = indices[static_cast<std::size_t>(index)];
								if (!columnRemap.empty())
								{
									if (column >= columnRemap.size())
										throw std::runtime_error("CSR H5AD column index exceeds matrix dimensions");
									const auto mappedColumn = columnRemap[static_cast<std::size_t>(column)];
									if (mappedColumn < 0)
									{
										column = std::numeric_limits<std::uint64_t>::max();
										continue;
									}
									column = static_cast<std::uint64_t>(mappedColumn);
								}
								if (column == std::numeric_limits<std::uint64_t>::max())
									continue;
								if (column >= columns)
									throw std::runtime_error("CSR H5AD column index exceeds matrix dimensions");
								const auto tileColumn = column / staging->columnTileSize;
								const auto columnSuperTile = tileColumn / staging->superTileColumns;
								workerBuckets[static_cast<std::size_t>(columnSuperTile)].push_back({ index, row });
							}
						}
					}));
				}
				std::exception_ptr bucketingException;
				for (auto& job : bucketJobs)
					try { job.get(); } catch (...) { if (!bucketingException) bucketingException = std::current_exception(); }
				if (bucketingException)
					std::rethrow_exception(bucketingException);
				stagedNonZeroCount.fetch_add(valueCount, std::memory_order_relaxed);
				bucketingWorkerMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - bucketingStart).count()), std::memory_order_relaxed);
				reportProgress(0.5f * (sourceProgress + encodedProgress), currentChunkDescription);

				auto sharedIndices = std::make_shared<std::vector<std::uint64_t>>(std::move(indices));
				auto sharedValues = std::make_shared<std::vector<float>>(std::move(values));
				for (std::uint64_t columnSuperTileIndex = 0; columnSuperTileIndex < columnSuperTileCount; ++columnSuperTileIndex)
				{
					const auto superTileIndex = staging->superTiles.size();
					const auto fileName = QStringLiteral("supertile_%1.ptpack").arg(superTileIndex, 8, 10, QLatin1Char('0'));
					const auto filePath = QDir(stagingDirectory).filePath(fileName);
					const auto superTileColumn = columnSuperTileIndex * staging->superTileColumns;
					const auto lastTileColumn = std::min<std::uint64_t>(staging->tileColumns, superTileColumn + staging->superTileColumns);
					const auto tileColumnCount = lastTileColumn - superTileColumn;
					std::uint64_t outputBytes = 0;
					for (auto tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
						for (auto tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
							outputBytes += std::min<std::uint64_t>(staging->rowTileSize, rows - tileRow * staging->rowTileSize) * std::min<std::uint64_t>(staging->columnTileSize, columns - tileColumn * staging->columnTileSize) * elementSize;
					const auto encodedOutputBytes = outputBytes * 3;
					while (!pending.empty() && (pending.size() >= maxPendingEncoders || pendingBytes + encodedOutputBytes > maxPendingTileBytes))
						collectReady();

					std::vector<std::vector<SparseTileEntry>> entriesForColumnByWorker;
					entriesForColumnByWorker.reserve(activeWorkerCount);
					for (auto& workerBuckets : entriesByWorkerAndColumn)
						entriesForColumnByWorker.push_back(std::move(workerBuckets[static_cast<std::size_t>(columnSuperTileIndex)]));

					staging->superTiles.resize(superTileIndex + 1);
					for (auto tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
						for (auto tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
						{
							const auto tileRowOffset = tileRow * staging->rowTileSize;
							const auto tileColumnOffset = tileColumn * staging->columnTileSize;
							const auto tileRowCount = std::min<std::uint64_t>(staging->rowTileSize, rows - tileRowOffset);
							const auto tileColumnValueCount = std::min<std::uint64_t>(staging->columnTileSize, columns - tileColumnOffset);
							const auto tileIndex = static_cast<std::size_t>(tileRow * staging->tileColumns + tileColumn);
							staging->tiles[tileIndex] = { tileRowOffset, tileColumnOffset, tileRowCount, tileColumnValueCount, superTileIndex, {} };
						}

					const auto codec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					const auto rowCodec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					const auto columnCodec = createStagingCodec(configuration.tileCodecName, zstdCompressionLevel);
					const auto rowStripHeight = static_cast<std::uint64_t>(staging->rowStripHeight);
					const auto columnStripWidth = static_cast<std::uint64_t>(staging->columnStripWidth);
					pending.push_back({ std::async(std::launch::async, [&, superTileIndex, superTileRow, lastTileRow, superTileColumn, lastTileColumn, tileColumnCount, filePath, entriesForColumnByWorker = std::move(entriesForColumnByWorker), sharedIndices, sharedValues, codec, rowCodec, columnCodec, rowStripHeight, columnStripWidth]() mutable {
						ActiveCounter activeCounter(activeEncoders);
						const auto active = activeEncoders.load(std::memory_order_relaxed);
						updateMaximum(maximumActiveEncoders, active);
						const auto materializationStart = std::chrono::steady_clock::now();
						const auto tileBufferCount = static_cast<std::size_t>((lastTileRow - superTileRow) * tileColumnCount);
						std::vector<QByteArray> tileBuffers(tileBufferCount);
						for (auto tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
							for (auto tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
							{
								const auto tileRowCount = std::min<std::uint64_t>(staging->rowTileSize, rows - tileRow * staging->rowTileSize);
								const auto tileColumnValueCount = std::min<std::uint64_t>(staging->columnTileSize, columns - tileColumn * staging->columnTileSize);
								auto& bytes = tileBuffers[static_cast<std::size_t>((tileRow - superTileRow) * tileColumnCount + tileColumn - superTileColumn)];
								bytes = QByteArray(static_cast<qsizetype>(tileRowCount * tileColumnValueCount * elementSize), Qt::Uninitialized);
								std::memset(bytes.data(), 0, static_cast<std::size_t>(bytes.size()));
							}
						for (const auto& workerEntries : entriesForColumnByWorker)
							for (const auto& entry : workerEntries)
							{
								const auto tileRow = superTileRow + entry.row / staging->rowTileSize;
								const auto column = (*sharedIndices)[static_cast<std::size_t>(entry.index)];
								const auto tileColumn = column / staging->columnTileSize;
								const auto tileColumnValueCount = std::min<std::uint64_t>(staging->columnTileSize, columns - tileColumn * staging->columnTileSize);
								auto& bytes = tileBuffers[static_cast<std::size_t>((tileRow - superTileRow) * tileColumnCount + tileColumn - superTileColumn)];
								writeSparseTileValue(bytes, static_cast<std::size_t>((entry.row % staging->rowTileSize) * tileColumnValueCount + column % staging->columnTileSize), elementType, (*sharedValues)[static_cast<std::size_t>(entry.index)]);
							}
						materializationWorkerMilliseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - materializationStart).count()), std::memory_order_relaxed);
						std::vector<DenseTilePayload> payloads;
						payloads.reserve(tileBufferCount);
						for (auto tileRow = superTileRow; tileRow < lastTileRow; ++tileRow)
							for (auto tileColumn = superTileColumn; tileColumn < lastTileColumn; ++tileColumn)
							{
								const auto tileIndex = static_cast<std::size_t>(tileRow * staging->tileColumns + tileColumn);
								payloads.push_back({ tileIndex, std::move(tileBuffers[static_cast<std::size_t>((tileRow - superTileRow) * tileColumnCount + tileColumn - superTileColumn)]), staging->tiles[tileIndex].rows, staging->tiles[tileIndex].columns, elementSize });
							}
						auto result = encodeDenseSuperTile(superTileIndex, filePath, std::move(payloads), codec, rowCodec, columnCodec, rowStripHeight, columnStripWidth, [&](const std::uint64_t encodedStripCount) {
							completedEncodedStripCount.fetch_add(encodedStripCount, std::memory_order_relaxed);
						}, stripWorkerPool.get());
						return result;
					}), encodedOutputBytes });
					pendingBytes += encodedOutputBytes;
					updateMaximum(maximumPendingSuperTiles, pending.size());
					auto observedPendingBytes = maximumPendingBytes.load(std::memory_order_relaxed);
					while (pendingBytes > observedPendingBytes && !maximumPendingBytes.compare_exchange_weak(observedPendingBytes, pendingBytes, std::memory_order_relaxed))
					{}
				}
			}
			while (!pending.empty())
				collectReady();
			std::uint64_t packedFileBytes = 0;
			std::uint64_t rowStripCount = 0;
			std::uint64_t columnStripCount = 0;
			for (const auto& superTile : staging->superTiles)
				packedFileBytes += static_cast<std::uint64_t>(QFileInfo(superTile.path).size());
			for (const auto& tile : staging->tiles)
			{
				rowStripCount += tile.rowStrips.size();
				columnStripCount += tile.columnStrips.size();
			}
				const auto appendCount = rowStripCount + columnStripCount;
				const auto codecInputBytes = rows * columns * elementSize * 2ull;
			stagingCompleted = true;
				qInfo().noquote() << QStringLiteral("H5AD strip synchronization: row writer lock wait/hold %1/%2 ms; column writer lock wait/hold %3/%4 ms; pending supertile future wait %5 ms")
					.arg(static_cast<double>(rowWriterLockWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
					.arg(static_cast<double>(rowWriterLockHoldNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
					.arg(static_cast<double>(columnWriterLockWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
					.arg(static_cast<double>(columnWriterLockHoldNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
					.arg(static_cast<double>(pendingFutureWaitNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1);
				qInfo().noquote() << QStringLiteral("H5AD strip worker pool: %1 threads, maximum active %2; row worker CPU %3 ms; column worker CPU %4 ms")
					.arg(stripWorkerCount)
					.arg(stripWorkerPool ? stripWorkerPool->maximumActiveWorkers() : 0)
					.arg(static_cast<double>(rowStripWorkerCpuNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
					.arg(static_cast<double>(columnStripWorkerCpuNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1);
			qInfo().noquote() << QStringLiteral("H5AD sparse CSR staging: %1 nonzero values across %2 tiles in %3 chunks (%4 tile rows each); HDF5 reads %5 ms; bucketing %6 worker-ms; tile materialization %7 worker-ms; compression/write %8 worker-ms; row strips: prepare %9 worker-ms, codec %10 worker-ms, write %11 worker-ms; column strips: prepare %12 worker-ms, codec %13 worker-ms, write %14 worker-ms; file finalize %15 worker-ms; maximum concurrent bucketers %16/%17; encoders %18/%19; elapsed %20 ms; %21 packed MiB; strip size %22; %23 row and %24 column strips; matrix %25x%26; tile %27x%28; supertile %29x%30; codec %31; dense codec input %32 MiB; append calls %33; Zstandard level %34")
				.arg(stagedNonZeroCount.load(std::memory_order_relaxed))
				.arg(staging->tiles.size())
				.arg((staging->tileRows + chunkTileRows - 1) / chunkTileRows)
				.arg(chunkTileRows)
				.arg(hdf5ReadMilliseconds.load(std::memory_order_relaxed))
				.arg(bucketingWorkerMilliseconds.load(std::memory_order_relaxed))
				.arg(materializationWorkerMilliseconds.load(std::memory_order_relaxed))
				.arg(encodeAndWriteWorkerMilliseconds.load(std::memory_order_relaxed))
				.arg(static_cast<double>(rowStripPreparationNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(rowStripEncodeNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(rowStripWriteNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripPreparationNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripEncodeNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(columnStripWriteNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(static_cast<double>(finalizeNanoseconds.load(std::memory_order_relaxed)) / 1.0e6, 0, 'f', 1)
				.arg(maximumActiveBucketers.load(std::memory_order_relaxed))
				.arg(effectiveBucketingWorkerCount)
				.arg(maximumActiveEncoders.load(std::memory_order_relaxed))
				.arg(maxPendingEncoders)
				.arg(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stagingStart).count())
				.arg(static_cast<double>(packedFileBytes) / (1024.0 * 1024.0), 0, 'f', 1)
					.arg(QStringLiteral("%1x%2 strip").arg(staging->rowStripHeight).arg(staging->columnStripWidth))
				.arg(rowStripCount)
				.arg(columnStripCount)
				.arg(rows)
				.arg(columns)
				.arg(staging->rowTileSize)
				.arg(staging->columnTileSize)
				.arg(staging->superTileRows)
				.arg(staging->superTileColumns)
				.arg(staging->codec->getName())
				.arg(static_cast<double>(codecInputBytes) / (1024.0 * 1024.0), 0, 'f', 1)
				.arg(appendCount)
				.arg(staging->codec->getName() == QStringLiteral("zstd") ? zstdCompressionLevel : 0);

			return staging;
		}

		bool loadSparseDataAsTiled(H5::Group& group, LoaderInfo& loaderInfo, const int storageType, const H5AD::ProgressCallback& progress)
		{
			if (!ContainsSparseMatrix(group) || !group.attrExists("shape"))
				return false;

			if (group.attrExists("encoding-type"))
			{
				std::string encodingType;
				auto encodingAttribute = group.openAttribute("encoding-type");
				encodingAttribute.read(encodingAttribute.getDataType(), encodingType);
				if (encodingType != "csr_matrix")
					return false;
			}

			H5::Attribute shapeAttribute = group.openAttribute("shape");
			hsize_t shape[2] = {};
			H5::DataSpace shapeSpace = shapeAttribute.getSpace();
			if (shapeSpace.getSimpleExtentNdims() != 1 || shapeSpace.getSimpleExtentNpoints() != 2)
				return false;
			shapeAttribute.read(H5::PredType::NATIVE_HSIZE, shape);

			const auto rowCount = static_cast<std::uint64_t>(shape[0]);
			const auto sourceColumnCount = static_cast<std::uint64_t>(shape[1]);
			const auto& selectedDimensions = loaderInfo._selectedDimensionIndices;
			const auto columnCount = selectedDimensions.empty() ? sourceColumnCount : static_cast<std::uint64_t>(selectedDimensions.size());
			const auto dataSet = group.openDataSet("data");
			const auto indicesSet = group.openDataSet("indices");
			const auto indptrSet = group.openDataSet("indptr");
			const auto& configuration = loaderInfo._tiledStorageConfiguration;
			const auto elementType = getTiledElementType(dataSet.getDataType(), storageType);
			auto* benchmark = loaderInfo._importBenchmark ? &loaderInfo._importBenchmark->sparseStaging : nullptr;
			const auto staging = stageSparseData(dataSet, indicesSet, indptrSet, rowCount, columnCount, sourceColumnCount, selectedDimensions, loaderInfo._stagingDirectory, elementType, configuration, loaderInfo._bucketingThreadCount, loaderInfo._stagingThreadCount, loaderInfo._rowChunkTileFactor, progress, loaderInfo._zstdCompressionLevel, benchmark, loaderInfo._observationRowOrder);
			const auto backendStart = std::chrono::steady_clock::now();
			auto backend = createStagedTiledBackend(rowCount, columnCount, elementType, configuration, staging);
			if (benchmark)
				benchmark->backendConstructionNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - backendStart).count());
			const auto initializeStart = std::chrono::steady_clock::now();
			loaderInfo._pointsDataset->initializeStorageBackend(std::move(backend));
			if (benchmark)
				benchmark->datasetBackendInitializationNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - initializeStart).count());
			if (!selectedDimensions.empty() && selectedDimensions.size() < loaderInfo._originalDimensionNames.size())
			{
				std::vector<QString> names;
				names.reserve(selectedDimensions.size());
				for (const auto index : selectedDimensions)
				{
					if (index < 0 || static_cast<std::size_t>(index) >= loaderInfo._originalDimensionNames.size())
						throw std::out_of_range("Selected H5AD dimension index is out of range");
					names.push_back(loaderInfo._originalDimensionNames[static_cast<std::size_t>(index)]);
				}
				loaderInfo._pointsDataset->setDimensionNames(names);
			}
			else
				loaderInfo._pointsDataset->setDimensionNames(loaderInfo._originalDimensionNames);
			loaderInfo._pointsDataset->setProperty("Sample Names", loaderInfo._sampleNames);
			return true;
		}

		bool loadSparseDataAsSparse(H5::Group& group, LoaderInfo& loaderInfo, const H5AD::ProgressCallback& progress)
		{
			if (!ContainsSparseMatrix(group) || !group.attrExists("shape"))
				return false;

			bool columnCompressed = false;
			if (group.attrExists("encoding-type"))
			{
				std::string encodingType;
				auto encodingAttribute = group.openAttribute("encoding-type");
				encodingAttribute.read(encodingAttribute.getDataType(), encodingType);
				if (encodingType != "csr_matrix" && encodingType != "csc_matrix")
					return false;
				columnCompressed = encodingType == "csc_matrix";
			}

			const auto shapeAttribute = group.openAttribute("shape");
			const auto shapeSpace = shapeAttribute.getSpace();
			if (shapeSpace.getSimpleExtentNdims() != 1 || shapeSpace.getSimpleExtentNpoints() != 2)
				return false;

			hsize_t shape[2] = {};
			shapeAttribute.read(H5::PredType::NATIVE_HSIZE, shape);
			const auto rows        = static_cast<std::uint64_t>(shape[0]);
			const auto sourceColumns = static_cast<std::uint64_t>(shape[1]);
			auto columns = sourceColumns;
			const auto dataSet     = group.openDataSet("data");
			const auto indicesSet  = group.openDataSet("indices");
			const auto indptrSet   = group.openDataSet("indptr");
			const auto dataSpace    = dataSet.getSpace();
			const auto indicesSpace = indicesSet.getSpace();
			const auto indptrSpace   = indptrSet.getSpace();
			if (dataSpace.getSimpleExtentNdims() != 1 || indicesSpace.getSimpleExtentNdims() != 1 || indptrSpace.getSimpleExtentNdims() != 1 || dataSpace.getSimpleExtentNpoints() != indicesSpace.getSimpleExtentNpoints())
				return false;

			const auto storedEntryCount = static_cast<std::uint64_t>(dataSpace.getSimpleExtentNpoints());
			const auto compressedSize   = columnCompressed ? sourceColumns : rows;
			if (compressedSize >= std::numeric_limits<std::uint64_t>::max() || compressedSize + 1 > std::numeric_limits<std::size_t>::max() || compressedSize + 1 > static_cast<std::uint64_t>(std::numeric_limits<hssize_t>::max()) || storedEntryCount > std::numeric_limits<std::size_t>::max() ||
				indptrSpace.getSimpleExtentNpoints() != static_cast<hssize_t>(compressedSize + 1))
				return false;
			const auto elementType = getTiledElementType(dataSet.getDataType(), loaderInfo._storageType);
			const auto elementSize = getTiledElementSize(elementType);
			if (storedEntryCount > std::numeric_limits<std::size_t>::max() / elementSize || storedEntryCount > static_cast<std::uint64_t>(std::numeric_limits<qsizetype>::max()) / elementSize)
				throw std::overflow_error("Sparse H5AD values exceed the supported array size");

			if (progress)
				progress(0.0f, QStringLiteral("Reading sparse HDF5 matrix"));
			auto pointers = readH5ADRange<std::uint64_t>(indptrSet, 0, compressedSize + 1, H5::PredType::NATIVE_UINT64);
			auto indices  = storedEntryCount > 0 ? readH5ADRange<std::uint64_t>(indicesSet, 0, storedEntryCount, H5::PredType::NATIVE_UINT64) : std::vector<std::uint64_t>();
			auto values   = readSparseValues(dataSet, storedEntryCount, elementType);
			const auto& configuration = loaderInfo._sparseStorageConfiguration;
			const auto storeRows = configuration.storeRowCompressed && !configuration.columnCompressed;
			const auto storeColumns = configuration.storeColumnCompressed || configuration.columnCompressed;
			if (!storeRows && !storeColumns)
				throw std::invalid_argument("Sparse import must store CSR, CSC, or both");

			std::vector<std::uint64_t> rowPointers, columnIndices, columnPointers, rowIndices;
			std::vector<std::uint8_t> rowValues, columnValues;
			if (columnCompressed)
			{
				columnPointers = std::move(pointers);
				rowIndices = std::move(indices);
				columnValues = std::move(values);
			}
			else
			{
				rowPointers = std::move(pointers);
				columnIndices = std::move(indices);
				rowValues = std::move(values);
			}

			if (!loaderInfo._selectedDimensionIndices.empty() && loaderInfo._selectedDimensionIndices.size() < sourceColumns)
			{
				std::vector<std::int64_t> remap(static_cast<std::size_t>(sourceColumns), -1);
				for (std::size_t destination = 0; destination < loaderInfo._selectedDimensionIndices.size(); ++destination)
				{
					const auto source = loaderInfo._selectedDimensionIndices[destination];
					if (source < 0 || static_cast<std::uint64_t>(source) >= sourceColumns)
						throw std::out_of_range("Selected H5AD dimension index is out of range");
					remap[static_cast<std::size_t>(source)] = static_cast<std::int64_t>(destination);
				}
				if (columnCompressed)
				{
					std::vector<std::uint64_t> filteredPointers(loaderInfo._selectedDimensionIndices.size() + 1, 0);
					std::vector<std::uint64_t> filteredRows;
					std::vector<std::uint8_t> filteredValues;
					for (std::size_t destination = 0; destination < loaderInfo._selectedDimensionIndices.size(); ++destination)
					{
						const auto sourceColumn = static_cast<std::uint64_t>(loaderInfo._selectedDimensionIndices[destination]);
						for (auto index = columnPointers[static_cast<std::size_t>(sourceColumn)]; index < columnPointers[static_cast<std::size_t>(sourceColumn + 1)]; ++index)
						{
							filteredRows.push_back(rowIndices[static_cast<std::size_t>(index)]);
							const auto valueOffset = static_cast<std::size_t>(index) * elementSize;
							filteredValues.insert(filteredValues.end(), columnValues.begin() + valueOffset, columnValues.begin() + valueOffset + elementSize);
						}
						filteredPointers[destination + 1] = filteredRows.size();
					}
					columnPointers = std::move(filteredPointers);
					rowIndices = std::move(filteredRows);
					columnValues = std::move(filteredValues);
				}
				else
				{
					std::vector<std::uint64_t> filteredIndices;
					std::vector<std::uint8_t> filteredValues;
					std::vector<std::uint64_t> filteredPointers(rows + 1, 0);
					for (std::uint64_t row = 0; row < rows; ++row)
					{
						for (auto index = rowPointers[static_cast<std::size_t>(row)]; index < rowPointers[static_cast<std::size_t>(row + 1)]; ++index)
						{
							const auto sourceColumn = columnIndices[static_cast<std::size_t>(index)];
							if (sourceColumn >= remap.size() || remap[static_cast<std::size_t>(sourceColumn)] < 0)
								continue;
							filteredIndices.push_back(static_cast<std::uint64_t>(remap[static_cast<std::size_t>(sourceColumn)]));
							const auto valueOffset = static_cast<std::size_t>(index) * elementSize;
							filteredValues.insert(filteredValues.end(), rowValues.begin() + valueOffset, rowValues.begin() + valueOffset + elementSize);
						}
						filteredPointers[static_cast<std::size_t>(row + 1)] = filteredIndices.size();
					}
					rowPointers = std::move(filteredPointers);
					columnIndices = std::move(filteredIndices);
					rowValues = std::move(filteredValues);
				}
				columns = loaderInfo._selectedDimensionIndices.size();
			}

			if (!loaderInfo._observationRowOrder.empty())
			{
				if (columnCompressed)
				{
					for (auto& sourceRow : rowIndices)
					{
					if (sourceRow >= loaderInfo._sourceToObservationRow.size())
						throw std::out_of_range("Sparse CSC H5AD row index exceeds the observation count");
					sourceRow = loaderInfo._sourceToObservationRow[static_cast<std::size_t>(sourceRow)];
					}
				}
				else
				{
					std::vector<std::uint64_t> orderedPointers(rows + 1, 0);
					std::vector<std::uint64_t> orderedIndices;
					std::vector<std::uint8_t> orderedValues;
					orderedIndices.reserve(columnIndices.size());
					orderedValues.reserve(rowValues.size());
					for (std::uint64_t destinationRow = 0; destinationRow < rows; ++destinationRow)
					{
						const auto sourceRow = loaderInfo._observationRowOrder.at(static_cast<std::size_t>(destinationRow));
						const auto first = rowPointers.at(static_cast<std::size_t>(sourceRow));
						const auto last = rowPointers.at(static_cast<std::size_t>(sourceRow + 1));
						if (last < first)
							throw std::runtime_error("Sparse CSR H5AD row pointers are not monotonic");
						for (auto entry = first; entry < last; ++entry)
						{
							orderedIndices.push_back(columnIndices.at(static_cast<std::size_t>(entry)));
							const auto valueOffset = static_cast<std::size_t>(entry) * elementSize;
							orderedValues.insert(orderedValues.end(), rowValues.begin() + valueOffset, rowValues.begin() + valueOffset + elementSize);
						}
						orderedPointers[static_cast<std::size_t>(destinationRow + 1)] = orderedIndices.size();
					}
					rowPointers = std::move(orderedPointers);
					columnIndices = std::move(orderedIndices);
					rowValues = std::move(orderedValues);
				}
			}

			const auto needRows = storeRows && columnCompressed;
			const auto needColumns = storeColumns && !columnCompressed;
			if (needRows || needColumns)
			{
				const auto destinationCompressedSize = columnCompressed ? rows : columns;
				if (destinationCompressedSize >= std::numeric_limits<std::size_t>::max())
					throw std::overflow_error("Sparse import has too many compressed pointers");
				auto& destinationPointers = needRows ? rowPointers : columnPointers;
				auto& destinationIndices = needRows ? columnIndices : rowIndices;
				auto& destinationValues = needRows ? rowValues : columnValues;
				const auto& sourcePointers = columnCompressed ? columnPointers : rowPointers;
				const auto& sourceIndices = columnCompressed ? rowIndices : columnIndices;
				const auto& sourceValues = columnCompressed ? columnValues : rowValues;
				destinationPointers.assign(static_cast<std::size_t>(destinationCompressedSize) + 1, 0);
				for (const auto index : sourceIndices)
					++destinationPointers[static_cast<std::size_t>(index + 1)];
				for (std::size_t index = 1; index < destinationPointers.size(); ++index)
					destinationPointers[index] += destinationPointers[index - 1];
				auto next = destinationPointers;
				destinationIndices.resize(sourceIndices.size());
				destinationValues.resize(sourceValues.size());
				const auto sourceCompressedSize = columnCompressed ? columns : rows;
				for (std::uint64_t outer = 0; outer < sourceCompressedSize; ++outer)
				{
					for (auto index = sourcePointers[static_cast<std::size_t>(outer)]; index < sourcePointers[static_cast<std::size_t>(outer + 1)]; ++index)
					{
						const auto inner = sourceIndices[static_cast<std::size_t>(index)];
						const auto destination = next[static_cast<std::size_t>(inner)]++;
						destinationIndices[static_cast<std::size_t>(destination)] = outer;
						std::memcpy(destinationValues.data() + static_cast<std::size_t>(destination) * elementSize, sourceValues.data() + static_cast<std::size_t>(index) * elementSize, elementSize);
					}
				}
			}

			std::unique_ptr<mv::pointdata::storage::SparsePointsStorageBackend> sparseBackend;
			if (storeRows && storeColumns)
				sparseBackend = std::make_unique<mv::pointdata::storage::SparsePointsStorageBackend>(rows, columns, static_cast<std::uint32_t>(elementType), elementSize,
					std::move(rowPointers), std::move(columnIndices), std::move(rowValues), std::move(columnPointers), std::move(rowIndices), std::move(columnValues));
			else if (storeRows)
				sparseBackend = std::make_unique<mv::pointdata::storage::SparsePointsStorageBackend>(rows, columns, mv::pointdata::storage::SparseMatrixLayout::RowCompressed, static_cast<std::uint32_t>(elementType), elementSize, std::move(rowPointers), std::move(columnIndices), std::move(rowValues));
			else
				sparseBackend = std::make_unique<mv::pointdata::storage::SparsePointsStorageBackend>(rows, columns, mv::pointdata::storage::SparseMatrixLayout::ColumnCompressed, static_cast<std::uint32_t>(elementType), elementSize, std::move(columnPointers), std::move(rowIndices), std::move(columnValues));
			loaderInfo._pointsDataset->initializeStorageBackend(std::move(sparseBackend));
			if (!loaderInfo._selectedDimensionIndices.empty() && loaderInfo._selectedDimensionIndices.size() < loaderInfo._originalDimensionNames.size())
			{
				std::vector<QString> names;
				names.reserve(loaderInfo._selectedDimensionIndices.size());
				for (const auto index : loaderInfo._selectedDimensionIndices)
					names.push_back(loaderInfo._originalDimensionNames[static_cast<std::size_t>(index)]);
				loaderInfo._pointsDataset->setDimensionNames(names);
			}
			else
				loaderInfo._pointsDataset->setDimensionNames(loaderInfo._originalDimensionNames);
			loaderInfo._pointsDataset->setProperty("Sample Names", loaderInfo._sampleNames);
			if (progress)
				progress(1.0f, QStringLiteral("Finished loading sparse HDF5 matrix"));
			return true;
		}

		bool loadDenseDataAsTiled(const H5::DataSet& dataset, LoaderInfo& loaderInfo, const int storageType, const H5AD::ProgressCallback& progress)
		{
			const auto dataSpace = dataset.getSpace();
			if (dataSpace.getSimpleExtentNdims() != 2)
				return false;

			hsize_t dimensions[2] = {};
			dataSpace.getSimpleExtentDims(dimensions);
			if (dimensions[0] == 0 || dimensions[1] == 0 || loaderInfo._sourceFileName.isEmpty())
				return false;

			const auto elementType = getTiledElementType(dataset.getDataType(), storageType);
			const auto& configuration = loaderInfo._tiledStorageConfiguration;
			const auto sourceDataset = dataset;
			const auto totalRows = static_cast<std::uint64_t>(dimensions[0]);
			const auto sourceColumns = static_cast<std::uint64_t>(dimensions[1]);
			const auto& selectedColumns = loaderInfo._selectedDimensionIndices;
			const auto totalColumns = selectedColumns.empty() ? sourceColumns : static_cast<std::uint64_t>(selectedColumns.size());
			auto effectiveSelection = selectedColumns.size() < sourceColumns ? selectedColumns : std::vector<std::int32_t>{};
			const auto staging = stageDenseData(sourceDataset, elementType, totalRows, sourceColumns, loaderInfo._stagingDirectory, configuration, progress, loaderInfo._importBenchmark ? &loaderInfo._importBenchmark->denseStaging : nullptr, loaderInfo._zstdCompressionLevel, effectiveSelection, loaderInfo._observationRowOrder);
			loaderInfo._pointsDataset->initializeStorageBackend(createStagedTiledBackend(totalRows, totalColumns, elementType, configuration, staging));
			if (!selectedColumns.empty() && selectedColumns.size() < loaderInfo._originalDimensionNames.size())
			{
				std::vector<QString> names;
				names.reserve(selectedColumns.size());
				for (const auto index : selectedColumns)
				{
					if (index < 0 || static_cast<std::size_t>(index) >= loaderInfo._originalDimensionNames.size())
						throw std::out_of_range("Selected H5AD dimension index is out of range");
					names.push_back(loaderInfo._originalDimensionNames[static_cast<std::size_t>(index)]);
				}
				loaderInfo._pointsDataset->setDimensionNames(names);
			}
			else
				loaderInfo._pointsDataset->setDimensionNames(loaderInfo._originalDimensionNames);
			loaderInfo._pointsDataset->setProperty("Sample Names", loaderInfo._sampleNames);
			return true;
		}
	}

	struct compareStringsAsNumbers {
		bool operator()(const std::string& a, const std::string& b) const
		{
			try
			{
				if (H5Utils::is_number(a) && H5Utils::is_number(b))
				{
					double d_a = strtod(a.c_str(), nullptr);
					double d_b = strtod(b.c_str(), nullptr);
					return d_a < d_b;
				}
				return a < b;
			}
			catch (...)
			{

			}
		}
	};


	void CreateColorVector(std::size_t nrOfColors, std::vector<QColor>& colors)
	{

		if (nrOfColors)
		{
			colors.resize(nrOfColors);
			std::size_t index = 0;
			for (std::size_t i = 0; i < nrOfColors; ++i)
			{
				const float h = std::min<float>((1.0 * i / (nrOfColors + 1)), 1.0f);
				if (h > 1 || h < 0)
				{
					int bp = 0;
					bp++;
				}
				colors[i] = QColor::fromHsvF(h, 0.5f, 1.0f);
			}
		}
		else
			colors.clear();
	}

	namespace
	{
		template<typename T>
		bool readDenseMatrixWithProgress(const H5::DataSet& dataset, H5Utils::MultiDimensionalData<T>& matrixData, const ProgressCallback& progress)
		{
			const auto fileSpace = dataset.getSpace();
			if (fileSpace.getSimpleExtentNdims() != 2)
			{
				if (progress)
					progress(0.0f, QStringLiteral("Reading dense HDF5 matrix"));

				const auto readSucceeded = H5Utils::read_multi_dimensional_data(dataset, matrixData);
				if (progress)
					progress(0.8f, QStringLiteral("Read dense HDF5 matrix"));
				return readSucceeded;
			}

			hsize_t dimensions[2] = {};
			fileSpace.getSimpleExtentDims(dimensions);
			const auto rows = static_cast<std::uint64_t>(dimensions[0]);
			const auto columns = static_cast<std::uint64_t>(dimensions[1]);
			if (columns != 0 && rows > std::numeric_limits<std::size_t>::max() / columns)
				throw std::length_error("Dense HDF5 matrix exceeds the addressable memory size");

			matrixData.size = { dimensions[0], dimensions[1] };
			const auto totalElementCount = static_cast<std::size_t>(rows * columns);
			if (progress)
				progress(0.0f, QStringLiteral("Reading dense HDF5 matrix"));
			matrixData.data.clear();
			matrixData.data.reserve(totalElementCount);

			if (rows == 0 || columns == 0)
			{
				if (progress)
					progress(0.8f, QStringLiteral("Read dense HDF5 matrix"));
				return true;
			}

			constexpr std::uint64_t targetChunkBytes = 16ull * 1024ull * 1024ull;
			const auto chunkRows = std::max<std::uint64_t>(1, targetChunkBytes / sizeof(T) / columns);
			for (std::uint64_t rowOffset = 0; rowOffset < rows;)
			{
				const auto rowsInChunk = std::min<std::uint64_t>(chunkRows, rows - rowOffset);
				const hsize_t start[] = { rowOffset, 0 };
				const hsize_t count[] = { rowsInChunk, columns };
				auto chunkFileSpace = dataset.getSpace();
				chunkFileSpace.selectHyperslab(H5S_SELECT_SET, count, start);
				H5::DataSpace memorySpace(2, count);
				const auto destinationOffset = static_cast<std::size_t>(rowOffset * columns);
				const auto chunkElementCount = static_cast<std::size_t>(rowsInChunk * columns);
				matrixData.data.resize(destinationOffset + chunkElementCount);

				if constexpr (!std::numeric_limits<T>::is_specialized)
				{
					std::vector<float> floatChunk(chunkElementCount);
					dataset.read(floatChunk.data(), H5::PredType::NATIVE_FLOAT, memorySpace, chunkFileSpace);
					for (std::size_t index = 0; index < chunkElementCount; ++index)
						matrixData.data[destinationOffset + index] = floatChunk[index];
				}
				else
					dataset.read(matrixData.data.data() + destinationOffset, H5Utils::getH5DataType<T>(), memorySpace, chunkFileSpace);

				if (progress)
					progress(static_cast<float>(0.8 * static_cast<double>(rowOffset + rowsInChunk) / static_cast<double>(rows)), QStringLiteral("Reading dense HDF5 matrix"));
				rowOffset += rowsInChunk;
			}

			return true;
		}

		template<typename T>
		bool readVectorWithProgress(H5::Group& group, const std::string& name, std::vector<T>& values, const ProgressCallback& progress, const float progressStart, const float progressEnd)
		{
			if (!group.exists(name))
				return false;

			auto dataset = group.openDataSet(name);
			const auto fileSpace = dataset.getSpace();
			if (fileSpace.getSimpleExtentNdims() != 1)
			{
				if (progress)
					progress(progressStart, QStringLiteral("Reading sparse HDF5 arrays"));

				const auto readSucceeded = H5Utils::read_vector(group, name, &values);
				if (progress)
					progress(progressEnd, QStringLiteral("Read sparse HDF5 arrays"));
				return readSucceeded;
			}

			hsize_t dimensions[1] = {};
			fileSpace.getSimpleExtentDims(dimensions);
			if (dimensions[0] > std::numeric_limits<std::size_t>::max())
				throw std::length_error("Sparse HDF5 array exceeds the addressable memory size");

			const auto totalElementCount = static_cast<std::size_t>(dimensions[0]);
			values.clear();
			if (progress)
				progress(progressStart, QStringLiteral("Reading sparse HDF5 arrays"));
			values.reserve(totalElementCount);

			if (totalElementCount == 0)
			{
				if (progress)
					progress(progressEnd, QStringLiteral("Read sparse HDF5 arrays"));
				return true;
			}

			constexpr std::uint64_t targetChunkBytes = 16ull * 1024ull * 1024ull;
			const auto chunkElements = std::max<std::uint64_t>(1, targetChunkBytes / sizeof(T));
			const auto totalElements = static_cast<std::uint64_t>(totalElementCount);
			for (std::uint64_t offset = 0; offset < totalElements;)
			{
				const auto count = std::min<std::uint64_t>(chunkElements, totalElements - offset);
				const hsize_t start[] = { offset };
				const hsize_t selection[] = { count };
				auto chunkFileSpace = dataset.getSpace();
				chunkFileSpace.selectHyperslab(H5S_SELECT_SET, selection, start);
				H5::DataSpace memorySpace(1, selection);
				const auto destinationOffset = static_cast<std::size_t>(offset);
				values.resize(destinationOffset + static_cast<std::size_t>(count));
				dataset.read(values.data() + destinationOffset, H5Utils::getH5DataType<T>(), memorySpace, chunkFileSpace);

				if (progress)
					progress(progressStart + (progressEnd - progressStart) * static_cast<float>(offset + count) / static_cast<float>(totalElements), QStringLiteral("Reading sparse HDF5 arrays"));
				offset += count;
			}

			return true;
		}

		template<typename T>
		void populateDenseMatrixFromSparseArrays(Dataset<Points> pointsDataset, const std::vector<std::uint64_t>& columnIndices, const std::vector<std::uint32_t>& rowOffsets, const std::vector<T>& values, const ProgressCallback& progress)
		{
			const auto numberOfRows = static_cast<std::int64_t>(pointsDataset->getNumPoints());
			const auto numberOfColumns = pointsDataset->getNumDimensions();
			const auto rowsPerChunk = std::max<std::int64_t>(1, numberOfRows / 100);
			if (progress)
				progress(0.9f, QStringLiteral("Populating dense HDF5 matrix"));

			pointsDataset->visitFromBeginToEnd([&](const auto beginOfData, const auto) {
				for (std::int64_t rowOffset = 0; rowOffset < numberOfRows;)
				{
					const auto rowsInChunk = std::min<std::int64_t>(rowsPerChunk, numberOfRows - rowOffset);
					const auto endRow = rowOffset + rowsInChunk;
					#pragma omp parallel for schedule(dynamic,1)
					for (std::int64_t row = rowOffset; row < endRow; ++row)
					{
						const auto start = rowOffsets[static_cast<std::size_t>(row)];
						const auto end = rowOffsets[static_cast<std::size_t>(row + 1)];
						const auto pointOffset = static_cast<std::uint64_t>(row) * numberOfColumns;
						for (std::uint64_t index = start; index < end; ++index)
						{
							const auto column = columnIndices[static_cast<std::size_t>(index)];
							if (column < numberOfColumns)
							{
								const double value = values[static_cast<std::size_t>(index)];
								if (value != 0.0)
									beginOfData[pointOffset + column] = value;
							}
						}
					}

					if (progress)
						progress(0.9f + 0.1f * static_cast<float>(endRow) / static_cast<float>(numberOfRows), QStringLiteral("Populating dense HDF5 matrix"));
					rowOffset = endRow;
				}
			});
			if (progress)
				progress(1.0f, QStringLiteral("Finished loading dense HDF5 matrix"));
		}
	}

	
	template<typename T>
	void LoadDataAs(const H5::DataSet& dataset, LoaderInfo &loaderInfo, bool optimize_storage_size = false, bool allow_lossy_storage = false, const ProgressCallback& progress = {})
	{
		static_assert(sizeof(T) <= 4);
		H5Utils::MultiDimensionalData<T> mdd;
		float selectionProgressStart = 0.8f;
		
		if(!std::numeric_limits<T>::is_specialized)
		{
			// bfloat16
			H5Utils::MultiDimensionalData<float> mdd_float;
			
			readDenseMatrixWithProgress(dataset, mdd_float, progress);
			{
				if (mdd_float.size.size() == 2)
				{
					mdd.size = mdd_float.size;
					mdd.data.resize(mdd_float.data.size());
					const auto valueCount = static_cast<std::ptrdiff_t>(mdd.data.size());
					#pragma omp parallel for
					for (std::ptrdiff_t i = 0; i < valueCount; ++i)
						mdd.data[i] = mdd_float.data[i];
					if (progress)
						progress(0.85f, QStringLiteral("Converting dense HDF5 matrix"));
					selectionProgressStart = 0.85f;
				}
			}
		}
		else
		{
			readDenseMatrixWithProgress(dataset, mdd, progress);
		}

		if (mdd.size.size() == 2)
			
		if(optimize_storage_size)
		{
			auto sizeOfT = sizeof(T);
			auto minmax_pair = std::minmax_element(mdd.data.cbegin(), mdd.data.cend());
			T minVal = *(minmax_pair.first);
			T maxVal = *(minmax_pair.second);
			if (*(minmax_pair.first) < 0)
			{
				//signed
				if (H5Utils::in_range<std::int8_t>(minVal, maxVal))
				{
					if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(mdd.data))
					{
						mdd.data.clear();
						mdd.size.clear();
						//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
						LoadDataAs<std::int8_t>(dataset, loaderInfo, false, false, progress);
						return;
					}
					else
					{
						if (allow_lossy_storage)
						{
							mdd.data.clear();
							mdd.size.clear();
							//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
							LoadDataAs<biovault::bfloat16_t>(dataset, loaderInfo, false, false, progress);
							return;
						}
							
					}
				}
				else if ((sizeOfT > 2) && H5Utils::in_range<std::int16_t>(minVal, maxVal))
				{
					if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(mdd.data))
					{
						mdd.data.clear();
						mdd.size.clear();
						//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
						LoadDataAs<std::int16_t>(dataset, loaderInfo, false, false, progress);
						return;
					}
					else
					{
						if (allow_lossy_storage)
						{
							mdd.data.clear();
							mdd.size.clear();
							//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
							LoadDataAs<biovault::bfloat16_t>(dataset, loaderInfo, false, false, progress);
							return;
						}
					}
				}
			}
			else
			{
				//unsigned
				if (H5Utils::in_range<std::uint8_t>(minVal, maxVal))
				{
					if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(mdd.data))
					{
						mdd.data.clear();
						mdd.size.clear();
						//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
						LoadDataAs<std::uint8_t>(dataset, loaderInfo, false, false, progress);
						return;
					}
					else
					{
						if (allow_lossy_storage)
						{
							mdd.data.clear();
							mdd.size.clear();
							//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
							LoadDataAs<biovault::bfloat16_t>(dataset, loaderInfo, false, false, progress);
							return;
						}
					}
				}
				else if ((sizeOfT > 2) && (H5Utils::in_range<std::uint16_t>(minVal, maxVal)))
				{
					if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(mdd.data))
					{
						mdd.data.clear();
						mdd.size.clear();
						//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
						LoadDataAs<std::uint16_t>(dataset, loaderInfo, false, false, progress);
						return;
					}
					else
					{
						if (allow_lossy_storage)
						{
							mdd.data.clear();
							mdd.size.clear();
							//reload the data since it will be moved later and even if it was copied later it would consume less memory (but more time)
							LoadDataAs<biovault::bfloat16_t>(dataset, loaderInfo, false, false, progress);
							return;
						}
					}
				}
			}
		}
		
		if (mdd.size.size() == 2)
		{
			
			loaderInfo._pointsDataset->setDataElementType<T>(); // not sure this is needed since we move data below but it shouldn't hurt either
			std::vector<QString> dimensionNames = loaderInfo._originalDimensionNames;
			const auto sourceColumns = mdd.size[1];
			const auto restrictColumns = !loaderInfo._selectedDimensionIndices.empty() && loaderInfo._selectedDimensionIndices.size() < sourceColumns;
			if (restrictColumns || !loaderInfo._observationRowOrder.empty())
			{
				const auto rows = static_cast<std::uint64_t>(mdd.size[0]);
				if (restrictColumns)
				{
					const auto outputColumns = loaderInfo._selectedDimensionIndices.size();
					constexpr std::uint64_t targetChunkBytes = 16ull * 1024ull * 1024ull;
					const auto rowsPerChunk = std::max<std::uint64_t>(1, targetChunkBytes / sizeof(T) / outputColumns);
					std::vector<T> selectedData;
					selectedData.reserve(static_cast<std::size_t>(rows * outputColumns));
					for (std::uint64_t rowOffset = 0; rowOffset < rows;)
					{
						const auto rowsInChunk = std::min<std::uint64_t>(rowsPerChunk, rows - rowOffset);
						const auto destinationOffset = static_cast<std::size_t>(rowOffset * outputColumns);
						const auto chunkElementCount = static_cast<std::size_t>(rowsInChunk * outputColumns);
						selectedData.resize(destinationOffset + chunkElementCount);
						for (std::uint64_t destinationRow = rowOffset; destinationRow < rowOffset + rowsInChunk; ++destinationRow)
						{
							const auto sourceRow = loaderInfo._observationRowOrder.empty() ? destinationRow : loaderInfo._observationRowOrder.at(static_cast<std::size_t>(destinationRow));
							for (std::size_t destinationColumn = 0; destinationColumn < outputColumns; ++destinationColumn)
							{
								const auto sourceColumn = loaderInfo._selectedDimensionIndices[destinationColumn];
								if (sourceColumn < 0 || static_cast<std::size_t>(sourceColumn) >= sourceColumns)
									throw std::out_of_range("Selected H5AD dimension index is out of range");
								selectedData[static_cast<std::size_t>(destinationRow * outputColumns + destinationColumn)] = mdd.data[static_cast<std::size_t>(sourceRow * sourceColumns + static_cast<std::size_t>(sourceColumn))];
							}
						}
						if (progress)
							progress(selectionProgressStart + static_cast<float>(0.12 * static_cast<double>(rowOffset + rowsInChunk) / static_cast<double>(rows)), QStringLiteral("Applying selected dimensions"));
						rowOffset += rowsInChunk;
					}
					mdd.data = std::move(selectedData);
					mdd.size[1] = outputColumns;
					dimensionNames.clear();
					dimensionNames.reserve(outputColumns);
					for (const auto sourceColumn : loaderInfo._selectedDimensionIndices)
						dimensionNames.push_back(loaderInfo._originalDimensionNames[static_cast<std::size_t>(sourceColumn)]);
				}
				else
					reorderObservationRows(mdd.data, rows, sourceColumns, loaderInfo._observationRowOrder);
			}
			loaderInfo._pointsDataset->setData(std::move(mdd.data), mdd.size[1]);
			loaderInfo._pointsDataset->setDimensionNames(dimensionNames);
			loaderInfo._pointsDataset->setProperty("Sample Names", loaderInfo._sampleNames);
			if (progress)
				progress(1.0f, QStringLiteral("Finished loading dense HDF5 matrix"));
		}
	}

	void LoadData(const H5::DataSet& dataset, LoaderInfo &loaderInfo, int storageType, const ProgressCallback& progress)
	{
		if(storageType < 0) // use native format
		{
			H5::DataType datatype = dataset.getDataType();
			H5T_class_t class_type = datatype.getClass();
			 if (class_type == H5T_FLOAT)
			{
				LoadDataAs<float>(dataset, loaderInfo, false, false, progress);
			}
			else if ((class_type == H5T_INTEGER) || (class_type == H5T_ENUM))
			{
				if(H5Tget_sign(class_type))
				{
					// signed
					switch(datatype.getSize())
					{
						case 1: LoadDataAs<std::int8_t>(dataset, loaderInfo, false, false, progress); break;
						case 2: LoadDataAs<std::int16_t>(dataset, loaderInfo, false, false, progress); break;
						//case 4: LoadDataAs<std::int32_t>(dataset, pointsDataset); break;
						default: LoadDataAs<float>(dataset, loaderInfo, false, false, progress); break;
					}
				}
				else
				{
					// unsigned
					switch (datatype.getSize())
					{
						case 1: LoadDataAs<std::uint8_t>(dataset, loaderInfo, false, false, progress); break;
						case 2: LoadDataAs<std::uint16_t>(dataset, loaderInfo, false, false, progress); break;
						//case 4: LoadDataAs<std::uint32_t>(dataset, pointsDataset); break;
						default: LoadDataAs<float>(dataset, loaderInfo, false, false, progress); break;
					}
				}
			}
		}
		else
		{
			PointData::ElementTypeSpecifier newTargetType = (PointData::ElementTypeSpecifier)storageType;
			switch (newTargetType)
			{
			case PointData::ElementTypeSpecifier::float32: LoadDataAs<float>(dataset, loaderInfo, false, false, progress); break;
			case PointData::ElementTypeSpecifier::bfloat16: LoadDataAs<biovault::bfloat16_t>(dataset, loaderInfo, false, false, progress); break;
			case PointData::ElementTypeSpecifier::int16: LoadDataAs<std::int16_t>(dataset, loaderInfo, false, false, progress); break;
			case PointData::ElementTypeSpecifier::uint16: LoadDataAs<std::uint16_t>(dataset, loaderInfo, false, false, progress); break;
			case PointData::ElementTypeSpecifier::int8: LoadDataAs<std::int8_t>(dataset, loaderInfo, false, false, progress); break;
			case PointData::ElementTypeSpecifier::uint8: LoadDataAs<std::uint8_t>(dataset, loaderInfo, false, false, progress); break;
			}
		}
	}

	template<typename T>
	void LoadDataAs(H5::Group& group, LoaderInfo &datasetInfo, bool optimize_storage_size = false, bool allow_lossy_storage = false, const ProgressCallback& progress = {})
	{
		static_assert(sizeof(T) <= 4);
		bool result = true;
		
		std::vector<T> data;
		std::vector<std::uint64_t> indices;
		std::vector<std::uint32_t> indptr;
		std::vector<biovault::bfloat16_t> bf16data;
		
		if(!std::numeric_limits<T>::is_specialized)
		{
			// bfloat16
			std::vector<float> float_data;
			result &= readVectorWithProgress(group, "data", float_data, progress, 0.0f, 0.45f);
			data.resize(float_data.size());
			const auto valueCount = static_cast<std::ptrdiff_t>(data.size());
			#pragma omp parallel for
			for (std::ptrdiff_t i = 0; i < valueCount; ++i)
				data[i] = float_data[i];
			if (progress)
				progress(0.5f, QStringLiteral("Converting sparse HDF5 values"));
		}
		else 
		{
			result &= readVectorWithProgress(group, "data", data, progress, 0.0f, 0.45f);
		}
		
		int sizeOfT = sizeof(T);
		if(result && optimize_storage_size && (sizeOfT > 1))
		{
			auto minmax_pair = std::minmax_element(data.cbegin(), data.cend());
			T minVal = *(minmax_pair.first);
			T maxVal = *(minmax_pair.second);
			if( *(minmax_pair.first) < 0)
			{
				//signed
				if(H5Utils::in_range<std::int8_t>(minVal,maxVal))
				{
					if(H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(data))
					{
						data.clear();
						return LoadDataAs<std::int8_t>(group, datasetInfo, false, false, progress);
						
					}
					
					
				}
				else if(sizeOfT > 2)
				{
					if (H5Utils::in_range<std::int16_t>(minVal,maxVal))
					{
						if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(data))
						{
							data.clear();
							return LoadDataAs<std::int16_t>(group, datasetInfo, false, false, progress);
						}
							
					}

					
				}
			}
			else
			{
				//unsigned
				if (H5Utils::in_range<std::uint8_t>(minVal,maxVal))
				{
					if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(data))
					{
						data.clear();
						return LoadDataAs<std::uint8_t>(group, datasetInfo, false, false, progress);
					}
					
				}
				else if (sizeOfT > 2)
				{
					if (H5Utils::in_range<std::uint16_t>(minVal,maxVal))
					{
						if (H5Utils::is_integer(minVal) && H5Utils::is_integer(maxVal) && H5Utils::contains_only_integers(data))
						{
							data.clear();
							return LoadDataAs<std::uint16_t>(group, datasetInfo, false, false, progress);
						}
						
					}
				}
			}
			if (allow_lossy_storage)
			{
				bf16data.resize(data.size());
				const auto valueCount = static_cast<std::ptrdiff_t>(data.size());
				#pragma omp parallel for
				for (std::ptrdiff_t i = 0; i < valueCount; ++i)
					bf16data[i] = data[i];
				data.clear();
				if (progress)
					progress(0.55f, QStringLiteral("Converting sparse HDF5 values"));
			}
		}

		if (result)
			result &= readVectorWithProgress(group, "indices", indices, progress, 0.55f, 0.7f);
		if (result)
			result &= readVectorWithProgress(group, "indptr", indptr, progress, 0.7f, 0.8f);


		Dataset<Points> pointsDataset = datasetInfo._pointsDataset;
		auto selectedDimensionNames = datasetInfo._originalDimensionNames;
		std::vector<std::ptrdiff_t>& dimensionIndices = datasetInfo._selectedDimensionsLUT;
		const auto& originalDimensionNames = datasetInfo._originalDimensionNames;
		const auto& selectedDimensionIndices = datasetInfo._selectedDimensionIndices;
		const auto selectedCount = selectedDimensionIndices.empty() ? originalDimensionNames.size() : selectedDimensionIndices.size();
		if (selectedCount == 0)
		{
			if (progress)
				progress(1.0f, QStringLiteral("No dimensions selected"));
			datasetInfo = {};
			mv::data().removeDataset(pointsDataset);
			return;
		}
		if (selectedCount < originalDimensionNames.size())
		{
			dimensionIndices.assign(originalDimensionNames.size(), -1);
			selectedDimensionNames.clear();
			selectedDimensionNames.reserve(selectedCount);
			for (std::size_t destinationIndex = 0; destinationIndex < selectedCount; ++destinationIndex)
			{
				const auto sourceIndex = selectedDimensionIndices.empty() ? destinationIndex : static_cast<std::size_t>(selectedDimensionIndices[destinationIndex]);
				if (sourceIndex >= originalDimensionNames.size())
					throw std::out_of_range("Selected H5AD dimension index is out of range");
				dimensionIndices[sourceIndex] = static_cast<std::ptrdiff_t>(destinationIndex);
				selectedDimensionNames.push_back(originalDimensionNames[sourceIndex]);
			}

			assert(data.size() == indices.size());
			const auto totalValues = static_cast<std::int64_t>(indices.size());
			const auto valuesPerChunk = std::max<std::int64_t>(1, totalValues / 100);
			for (std::int64_t offset = 0; offset < totalValues;)
			{
				const auto valuesInChunk = std::min(valuesPerChunk, totalValues - offset);
				const auto end = offset + valuesInChunk;
				#pragma omp parallel for
				for (std::int64_t i = offset; i < end; ++i)
				{
					const auto oldColumnIndex = indices[static_cast<std::size_t>(i)];
					const auto newColumnIndex = oldColumnIndex < dimensionIndices.size() ? dimensionIndices[oldColumnIndex] : -1;
					if (newColumnIndex < 0)
					{
						indices[static_cast<std::size_t>(i)] = std::numeric_limits<std::uint64_t>::max();
						data[static_cast<std::size_t>(i)] = 0;
					}
					else
						indices[static_cast<std::size_t>(i)] = static_cast<std::uint64_t>(newColumnIndex);
				}
				if (progress)
					progress(0.8f + 0.03f * static_cast<float>(end) / static_cast<float>(totalValues), QStringLiteral("Applying selected dimensions"));
				offset = end;
			}
		}



		if (result && !datasetInfo._observationRowOrder.empty())
		{
			if (data.empty() && !bf16data.empty())
				reorderSparseCsrRows(indices, indptr, bf16data, datasetInfo._observationRowOrder);
			else
				reorderSparseCsrRows(indices, indptr, data, datasetInfo._observationRowOrder);
		}

		if (result)
		{
			if (progress)
				progress(0.85f, QStringLiteral("Allocating dense HDF5 matrix"));
			if(data.empty() && bf16data.size())
				pointsDataset->setDataElementType<biovault::bfloat16_t>();
			else
				pointsDataset->setDataElementType<T>();
			DataContainerInterface dci(pointsDataset);
			std::uint64_t xsize = indptr.size() > 0 ? indptr.size() - 1 : 0;
			std::uint64_t ysize = selectedDimensionNames.size();
			dci.resize(xsize, ysize);
			if (data.empty() && bf16data.size())
				populateDenseMatrixFromSparseArrays(pointsDataset, indices, indptr, bf16data, progress);
			else
				populateDenseMatrixFromSparseArrays(pointsDataset, indices, indptr, data, progress);
			pointsDataset->setDimensionNames(selectedDimensionNames);
		}

		
	}

	void LoadData(H5::Group& group, LoaderInfo &datasetInfo, int storageType, const ProgressCallback& progress)
	{
		
		if (storageType < 0) // use native or optimized storage type		
		{

			H5::DataSet dataset = group.openDataSet("data");
			H5::DataType datatype = dataset.getDataType();
			H5T_class_t class_type = datatype.getClass();
			dataset.close();

			if (class_type == H5T_FLOAT)
			{
				LoadDataAs<float>(group, datasetInfo, storageType <= -2, storageType == -2, progress);
			}
			else if ((class_type == H5T_INTEGER) || (class_type == H5T_ENUM))
			{
				if (H5Tget_sign(class_type))
				{
					// signed
					switch (datatype.getSize())
					{
					case 1: return LoadDataAs<std::int8_t>(group, datasetInfo, storageType <= -2, storageType == -2, progress);
					case 2:return LoadDataAs<std::int16_t>(group, datasetInfo, storageType <= -2, storageType <= -2, progress);
				//	case 4: return LoadDataAs<std::int32_t>(group, datasetInfo, storageType <= -2, storageType <= -2);
					default: return LoadDataAs<float>(group, datasetInfo, storageType <= -2, storageType <= -2, progress);
					}
				}
				else
				{
					// unsigned
					switch (datatype.getSize())
					{
					case 1: return LoadDataAs<std::uint8_t>(group, datasetInfo, storageType <= -2, storageType == -2, progress);
					case 2: return LoadDataAs<std::uint16_t>(group, datasetInfo, storageType <= -2, storageType == -2, progress);
				//	case 4: return LoadDataAs<std::uint32_t>(group, datasetInfo, storageType <= -2, storageType == -2);
					default: return LoadDataAs<float>(group, datasetInfo, storageType <= -2, storageType == -2, progress);
					}
				}
			}
		}
		else
		{
			PointData::ElementTypeSpecifier newTargetType = (PointData::ElementTypeSpecifier)storageType;
			switch (newTargetType)
			{
			case PointData::ElementTypeSpecifier::float32: return LoadDataAs<float>(group, datasetInfo, false, false, progress);
			case PointData::ElementTypeSpecifier::bfloat16: return LoadDataAs<biovault::bfloat16_t>(group, datasetInfo, false, false, progress);
			case PointData::ElementTypeSpecifier::int16: return LoadDataAs<std::int16_t>(group, datasetInfo, false, false, progress);
			case PointData::ElementTypeSpecifier::uint16: return LoadDataAs<std::uint16_t>(group, datasetInfo, false, false, progress);
			case PointData::ElementTypeSpecifier::int8: return LoadDataAs<std::int8_t>(group, datasetInfo, false, false, progress);
			case PointData::ElementTypeSpecifier::uint8: return LoadDataAs<std::uint8_t>(group, datasetInfo, false, false, progress);
			}
		}
		
	}

	std::string LoadIndexStrings(H5::DataSet& dataset, std::vector<QString>& result)
	{
		result.clear();
		std::map<std::string, std::vector<QVariant> > compoundMap;
		if (H5Utils::read_compound(dataset, compoundMap))
		{
			std::vector<std::string> indexNames(2);
			indexNames[0] = "index";
			indexNames[1] = "_index";
			for (std::size_t i = 0; i < 2; ++i)
			{
				std::string currentIndexName = indexNames[i];
				for (auto component = compoundMap.cbegin(); component != compoundMap.cend(); ++component)
				{
					if (component->first == currentIndexName)
					{
						std::size_t nrOfItems = component->second.size();
						result.resize(nrOfItems);
						for (std::size_t i = 0; i < nrOfItems; ++i)
							result[i] = component->second[i].toString();
						return currentIndexName;
					}
				}
			}
		}
		return std::string();
	}

	std::string LoadIndexStrings(H5::Group& group, std::vector<QString>& result)
	{
		/* order to look for is
		   -  value of _index attribute
		   -  _index dataset
		   -  index dataset
		*/
		std::vector<std::string> indexObjectNames;
		indexObjectNames.reserve(3);
		if (group.attrExists("_index"))
		{
			auto attribute = group.openAttribute("_index");
			std::string objectName;
			attribute.read(attribute.getDataType(), objectName);
			indexObjectNames.push_back(objectName);
		}
		indexObjectNames.push_back("_index");
		indexObjectNames.push_back("index");

		auto nrOfObjects = group.getNumObjs();
		for (std::size_t i = 0; i < indexObjectNames.size(); ++i)
		{
			std::string currentIndexName = indexObjectNames[i];
			for (auto go = 0; go < nrOfObjects; ++go)
			{
				std::string objectName = group.getObjnameByIdx(go);
				H5G_obj_t objectType = group.getObjTypeByIdx(go);

				if ((objectType == H5G_DATASET) && (objectName == currentIndexName))
				{
					H5::DataSet dataSet = group.openDataSet(objectName);

					H5Utils::read_vector_string(dataSet, result);
					return currentIndexName;
				}
			}
		}

		return std::string();
	}

	bool ContainsSparseMatrix(H5::Group& group)
	{
		bool hasData = H5Utils::contains_name(group, "data");
		bool hasIndices = H5Utils::contains_name(group, "indices");
		bool hasIndicesPtr = H5Utils::contains_name(group, "indptr");

		return hasData && hasIndices && hasIndicesPtr;
	}

	bool LoadSparseMatrix(H5::Group& group, LoaderInfo &loaderInfo)
	{
		bool loadSuccess = false;

		auto nrOfObjects = group.getNumObjs();
		auto h5groupName = group.getObjName();

		if (nrOfObjects <= 2)
			return loadSuccess;

		if (!ContainsSparseMatrix(group))
			return loadSuccess;

		H5Utils::VectorHolder data;
		H5Utils::VectorHolder indices;
		H5Utils::VectorHolder indptr;

		bool readDataSuccess = H5Utils::read_vector(group, "data", data);
		bool readIndicesSuccess = H5Utils::read_vector(group, "indices", indices);
		bool readIndicesPtrSuccess = H5Utils::read_vector(group, "indptr", indptr);

		if(!(readDataSuccess && readIndicesSuccess && readIndicesPtrSuccess))
			return loadSuccess;

		std::uint64_t xsize = indptr.size() > 0 ? indptr.size() - 1 : 0;
		const auto isObservationPairMatrix = isObservationPairMatrixName(QString::fromLocal8Bit(h5groupName.c_str()));

		if(xsize != loaderInfo._pointsDataset->getNumPoints())
			return loadSuccess;

		std::uint64_t ysize = indices.size() > 0 ? indices.visit<std::uint64_t>([](auto& vec) { return static_cast<std::uint64_t>(*std::max_element(vec.cbegin(), vec.cend())); }) + 1 : 0;
		if (group.attrExists("shape"))
		{
			const auto shapeAttribute = group.openAttribute("shape");
			const auto shapeSpace = shapeAttribute.getSpace();
			if (shapeSpace.getSimpleExtentNdims() == 1 && shapeSpace.getSimpleExtentNpoints() == 2)
			{
				hsize_t shape[2] = {};
				shapeAttribute.read(H5::PredType::NATIVE_HSIZE, shape);
				ysize = static_cast<std::uint64_t>(shape[1]);
			}
		}
		if (!loaderInfo._observationRowOrder.empty())
		{
			const auto sourceRowOffsets = indptr.getVectorAs<std::uint64_t>();
			std::vector<std::uint64_t> orderedEntryPositions;
			std::vector<std::uint64_t> orderedRowOffsets(static_cast<std::size_t>(xsize) + 1, 0);
			orderedEntryPositions.reserve(indices.size());
			for (std::uint64_t destinationRow = 0; destinationRow < xsize; ++destinationRow)
			{
				const auto sourceRow = loaderInfo._observationRowOrder.at(static_cast<std::size_t>(destinationRow));
				if (sourceRow >= xsize || sourceRow + 1 >= sourceRowOffsets.size())
					throw std::out_of_range("Sparse observation row order contains an invalid source row");
				const auto first = sourceRowOffsets[static_cast<std::size_t>(sourceRow)];
				const auto last = sourceRowOffsets[static_cast<std::size_t>(sourceRow + 1)];
				if (last < first || last > data.size() || last > indices.size())
					throw std::runtime_error("Sparse observation metadata has invalid row pointers");
				for (auto entry = first; entry < last; ++entry)
					orderedEntryPositions.push_back(entry);
				orderedRowOffsets[static_cast<std::size_t>(destinationRow + 1)] = orderedEntryPositions.size();
			}

			data.visit([&orderedEntryPositions](auto& dataValues) {
				using Value = typename std::decay_t<decltype(dataValues)>::value_type;
				std::vector<Value> orderedData;
				orderedData.reserve(orderedEntryPositions.size());
				for (const auto entry : orderedEntryPositions)
					orderedData.push_back(std::move(dataValues.at(static_cast<std::size_t>(entry))));
				dataValues = std::move(orderedData);
			});
			indices.visit([&loaderInfo, &orderedEntryPositions, isObservationPairMatrix, xsize, ysize](auto& columnIndices) {
				using Index = typename std::decay_t<decltype(columnIndices)>::value_type;
				std::vector<Index> orderedColumns;
				orderedColumns.reserve(orderedEntryPositions.size());
				for (const auto entry : orderedEntryPositions)
				{
					auto column = columnIndices.at(static_cast<std::size_t>(entry));
					if (isObservationPairMatrix && ysize == xsize)
					{
						const auto sourceColumn = static_cast<std::size_t>(column);
						if (sourceColumn >= loaderInfo._sourceToObservationRow.size())
							throw std::out_of_range("Sparse observation-pair column index is out of range");
						column = static_cast<Index>(loaderInfo._sourceToObservationRow[sourceColumn]);
					}
					orderedColumns.push_back(column);
				}
				columnIndices = std::move(orderedColumns);
			});
			indptr.visit([&orderedRowOffsets](auto& rowOffsets) {
				using Pointer = typename std::decay_t<decltype(rowOffsets)>::value_type;
				std::vector<Pointer> convertedOffsets;
				convertedOffsets.reserve(orderedRowOffsets.size());
				for (const auto offset : orderedRowOffsets)
					convertedOffsets.push_back(static_cast<Pointer>(offset));
				rowOffsets = std::move(convertedOffsets);
			});
		}

		// Data name
		QString numericalDatasetName = QString(h5groupName.c_str()) /* + " (numerical)" */;
		while (numericalDatasetName[0] == '/')
			numericalDatasetName.remove(0, 1);
		while (numericalDatasetName[0] == '\\')
			numericalDatasetName.remove(0, 1);

		// Create Dataset
		Dataset<Points> numericalDataset = mv::data().createDerivedDataset(numericalDatasetName, loaderInfo._pointsDataset); // core->addDataset("Points", numericalDatasetName, parent);
		numericalDataset->setProperty("Sample Names", loaderInfo._sampleNames);

		data.visit([&numericalDataset](auto& vec) {
			typedef typename std::decay_t<decltype(vec)> v;
			numericalDataset->setDataElementType<typename v::value_type>();
			});

		auto exceedsXGigabytes = [](size_t length, size_t gigabytes = 4) -> bool{
			constexpr size_t BYTES_PER_GB = 1024ll * 1024 * 1024;
			const size_t maxBytes = gigabytes * BYTES_PER_GB;

			// Get size of the type
			const size_t elementSize = sizeof(float);

			// Check for multiplication overflow
			if (length > std::numeric_limits<size_t>::max() / elementSize) {
				return true;
			}

			// Calculate total size and compare
			const size_t totalBytes = length * elementSize;
			return totalBytes > maxBytes;
		};

		if (exceedsXGigabytes(xsize * ysize, 4))
		{
			qDebug() << "H5AD loader: Store sparse data as sparse";

			// Store sparse data as sparse
			std::vector<float> data_float = data.getVectorAs<float>();
			std::vector<size_t> column_index = indices.getVectorAs<size_t>();
			std::vector<size_t> row_offset = indptr.getVectorAs<size_t>();

			auto numericalDataset_p = static_cast<Points*>(numericalDataset.getDataset());

			Points::Experimental::setSparseData(numericalDataset_p, xsize, ysize, std::move(column_index), std::move(row_offset), std::move(data_float));

			// Experimental: other plugins cannot yet handle this sparse data
			numericalDataset->lock();
		}
		else
		{
			qDebug() << "H5AD loader: Store sparse data as dense";

			// Store sparse data as dense
			DataContainerInterface dci(numericalDataset);
			dci.resize(xsize, ysize);
			dci.set_sparse_row_data(indices, indptr, data, TRANSFORM::None());
		}
		events().notifyDatasetDataChanged(numericalDataset);

		// Dimension names
		std::vector<QString> dimensionNames(ysize);
		for (std::size_t l = 0; l < ysize; ++l)
			dimensionNames[l] = QString::number(l);

		numericalDataset->setDimensionNames(dimensionNames);

		events().notifyDatasetDataChanged(numericalDataset);
		
		return loadSuccess;
	}

	bool LoadCategories(H5::Group& group, std::map<std::string, std::vector<QString>>& categories)
	{
		if (!group.exists("__categories"))
			return false;

		H5::Group categoriesGroup = group.openGroup("__categories");

		auto nrOfObjects = categoriesGroup.getNumObjs();
		for (auto go = 0; go < nrOfObjects; ++go)
		{
			std::string objectName1 = categoriesGroup.getObjnameByIdx(go);
			if (objectName1[0] == '\\')
				objectName1.erase(objectName1.begin());
			H5G_obj_t objectType1 = categoriesGroup.getObjTypeByIdx(go);

			if (objectType1 == H5G_DATASET)
			{
				H5::DataSet dataSet = categoriesGroup.openDataSet(objectName1);
				std::vector<QString> items;
				if (H5Utils::read_vector_string(dataSet, items))
					categories[objectName1] = items;
				else
				{
					H5Utils::VectorHolder numericalVector;
					if (H5Utils::read_vector(categoriesGroup, objectName1, numericalVector))
					{
						std::vector<QString> strings(numericalVector.size());
						numericalVector.visit([&strings](const auto& vec)
							{
								for (std::size_t i = 0; i < vec.size(); ++i)
									strings[i] = QString::number(vec[i]);
							});
						categories[objectName1] = strings;
					}

				}
			}
		}

		return (!categories.empty());
	}

	DataHierarchyItem* GetDerivedDataset(const QString& name, Dataset<Points>& pointsDataset)
	{
		const auto& children = pointsDataset->getDataHierarchyItem().getChildren();
		for (auto it = children.begin(); it != children.end(); ++it)
		{
			if ((*it)->getId() == name)
			{
				return *it;
			}

			if((*it)->getDataset()->getGuiName() == name)
		    {
				return *it;
		    }
		}
		return nullptr;
	}

	bool LoadCodedCategories(H5::Group& group, std::map<QString, std::vector<unsigned>>& result)
	{
		auto nrOfObjects = group.getNumObjs();
		if ((nrOfObjects == 2) && (group.getObjnameByIdx(0) == "categories") && (group.getObjnameByIdx(1) == "codes"))
		{
			H5G_obj_t objectTypeCategories = group.getObjTypeByIdx(0);
			H5G_obj_t objectTypeCodes = group.getObjTypeByIdx(1);
			H5::DataSet catDataset = group.openDataSet("categories");
			std::vector<QString> catValues;
			H5Utils::read_vector_string(catDataset, catValues);

			H5::DataSet codesDataset = group.openDataSet("codes");
			auto datasetClass = codesDataset.getDataType().getClass();

			std::vector<QString> categories;
			if (datasetClass == H5T_INTEGER)
			{
				std::vector<std::int64_t> values;

				if (H5Utils::read_vector(group, "codes", &values))
				{

					for (unsigned i = 0; i < values.size(); ++i)
					{
						std::int64_t value = values[i];
						if (value == -1)
							result[QStringLiteral("NA")].push_back(i);
						else if (value >= 0 && static_cast<std::size_t>(value) < catValues.size())
							result[catValues[value]].push_back(i);
						else
						{
							result.clear();
							return  false;
						}
					}
					return  true;
				}
			}
		}
		result.clear();
		return false;
	}



	bool load_X(std::unique_ptr<H5::H5File>& h5fILE, LoaderInfo &loaderInfo, int storageType, ProgressCallback progress)
	{
		try
		{
			if (!loaderInfo._observationOrderBy.isEmpty())
			{
				if (progress)
					progress(0.0f, QStringLiteral("Ordering observations by obs/%1").arg(loaderInfo._observationOrderBy));
				const auto matrixRows = getH5ADObservationCount(*h5fILE);
				loaderInfo._observationRowOrder = createObservationRowOrder(*h5fILE, loaderInfo._observationOrderBy, matrixRows);
				if (loaderInfo._observationRowOrder.size() != matrixRows)
					throw std::runtime_error("The selected obs category does not match the primary matrix rows");
				loaderInfo._sourceToObservationRow.resize(loaderInfo._observationRowOrder.size());
				bool identityOrder = true;
				for (std::size_t destination = 0; destination < loaderInfo._observationRowOrder.size(); ++destination)
				{
					const auto source = loaderInfo._observationRowOrder[destination];
					loaderInfo._sourceToObservationRow[static_cast<std::size_t>(source)] = destination;
					identityOrder = identityOrder && source == destination;
				}
				if (identityOrder)
				{
					loaderInfo._observationRowOrder.clear();
					loaderInfo._sourceToObservationRow.clear();
				}
				else if (progress)
					progress(0.01f, QStringLiteral("Grouped observations by obs/%1").arg(loaderInfo._observationOrderBy));
			}

			auto nrOfObjects = h5fILE->getNumObjs();

			std::size_t rows = 0;
			std::size_t columns = 0;
			// first read the main data
			for (auto fo = 0; fo < nrOfObjects; ++fo)
			{
				std::string objectName1 = h5fILE->getObjnameByIdx(fo);
				H5G_obj_t objectType1 = h5fILE->getObjTypeByIdx(fo);
				if (objectType1 == H5G_DATASET)
				{
					if (objectName1 == "X")
					{
						H5::DataSet dataset = h5fILE->openDataSet(objectName1);
						if (loaderInfo._storageBackendType == pointdata::storage::StorageBackendType::Sparse)
							throw std::runtime_error("Sparse storage requires a sparse H5AD X matrix");
						if (loaderInfo._storageBackendType != pointdata::storage::StorageBackendType::Tiled || !loadDenseDataAsTiled(dataset, loaderInfo, storageType, progress))
							H5AD::LoadData(dataset, loaderInfo, storageType, progress);
						break;

					}
				}
				else if (objectType1 == H5G_GROUP)
				{
					if (objectName1 == "X")
					{
						H5::Group group = h5fILE->openGroup(objectName1);
						if (loaderInfo._storageBackendType == pointdata::storage::StorageBackendType::Sparse)
						{
							if (!loadSparseDataAsSparse(group, loaderInfo, progress))
								throw std::runtime_error("Unsupported sparse H5AD X matrix format");
						}
						else if (loaderInfo._storageBackendType != pointdata::storage::StorageBackendType::Tiled || !loadSparseDataAsTiled(group, loaderInfo, storageType, progress))
							H5AD::LoadData(group, loaderInfo, storageType, progress);
						break;
					}
				}
			}
			if (!loaderInfo._pointsDataset.isValid())
			{
				return false;
			}

		}
		catch (const std::exception& e)
		{
			throw std::runtime_error(std::string("H5AD point-data staging failed: ") + e.what());
		}

		// set sample names
		if (!loaderInfo._observationRowOrder.empty() && loaderInfo._sampleNames.size() == loaderInfo._observationRowOrder.size())
		{
			QVariantList reorderedNames;
			reorderedNames.reserve(static_cast<qsizetype>(loaderInfo._sampleNames.size()));
			for (const auto sourceRow : loaderInfo._observationRowOrder)
				reorderedNames.push_back(loaderInfo._sampleNames.at(static_cast<qsizetype>(sourceRow)));
			loaderInfo._sampleNames = std::move(reorderedNames);
		}
		if(loaderInfo._pointsDataset->getNumPoints() == loaderInfo._sampleNames.size())
			loaderInfo._pointsDataset->setProperty("Sample Names", loaderInfo._sampleNames);
		// set dimension names if not already set
		if(loaderInfo._pointsDataset->getDimensionNames().empty() && loaderInfo._pointsDataset->getNumDimensions() == loaderInfo._originalDimensionNames.size())
		{
			loaderInfo._pointsDataset->setDimensionNames(loaderInfo._originalDimensionNames);
		}
		return true;
	}


	template<typename numericMetaDataType>
	void LoadSampleNamesAndMetaData(H5::DataSet& dataset, LoaderInfo &loaderInfo, const MetadataProgressCallback& progress)
	{
		static_assert(std::is_same<numericMetaDataType, float>::value, "");
		std::string h5datasetName = dataset.getObjName();
		if (h5datasetName[0] == '/')
			h5datasetName.erase(h5datasetName.begin());
		std::map<std::string, std::vector<QVariant> > compoundMap;

		if (H5Utils::read_compound(dataset, compoundMap))
		{
			std::size_t nrOfComponents = compoundMap.size();
			std::vector<numericMetaDataType> numericalMetaData;
			std::vector<QString> numericalMetaDataDimensionNames;

			std::size_t componentIndex = 0;
			for (auto component = compoundMap.cbegin(); component != compoundMap.cend(); ++component)
			{
				const std::size_t nrOfSamples = component->second.size();
				if (nrOfSamples == loaderInfo._pointsDataset->getNumPoints())
				{
					if (component->first != "index")
					{
						std::map<QString, std::vector<unsigned>> indices;


						bool currentMetaDataIsNumerical = true; // we start assuming it's a numerical value
						std::vector<numericMetaDataType> values;
						values.reserve(loaderInfo._pointsDataset->getNumPoints());
						for (std::size_t destinationRow = 0; destinationRow < nrOfSamples; ++destinationRow)
						{
							const auto sourceRow = loaderInfo._observationRowOrder.empty() ? destinationRow : static_cast<std::size_t>(loaderInfo._observationRowOrder.at(destinationRow));
							QString item = component->second[sourceRow].toString();
							if (currentMetaDataIsNumerical)
							{
								if (H5Utils::is_number(item))
								{
									values.push_back(component->second[sourceRow].toFloat());
								}
								else
								{
									values.clear();
									currentMetaDataIsNumerical = false;
									// add former labels as caterogical as well.
									for (std::size_t i = 0; i <= destinationRow; ++i)
									{
										const auto categorySourceRow = loaderInfo._observationRowOrder.empty() ? i : static_cast<std::size_t>(loaderInfo._observationRowOrder.at(i));
										QString value = component->second[categorySourceRow].toString();
										indices[value].push_back(static_cast<unsigned>(i));
									}
								}
							}
							else
							{
								indices[item].push_back(static_cast<unsigned>(destinationRow));
							}
						}
						if (currentMetaDataIsNumerical)
						{
							numericalMetaData.insert(numericalMetaData.end(), values.cbegin(), values.cend());
							numericalMetaDataDimensionNames.push_back(component->first.c_str());
						}
						else
						{
							QString prefix = h5datasetName.c_str() + QString("\\");
							if (shouldLoadClusterSet(loaderInfo, h5datasetName + "/" + component->first))
								H5Utils::addClusterMetaData(indices, component->first.c_str(), loaderInfo._pointsDataset, std::map<QString, QColor>(), prefix);
						}

					}
				}

				if (progress)
					progress(static_cast<float>(++componentIndex) / static_cast<float>(std::max<std::size_t>(1, nrOfComponents)), QString::fromStdString(component->first));

			}

			Dataset<Points> numericalMetaDataset = H5Utils::addNumericalMetaData(numericalMetaData, numericalMetaDataDimensionNames, true, loaderInfo._pointsDataset, h5datasetName.c_str());
			numericalMetaDataset->setProperty("Sample Names", loaderInfo._sampleNames);
		}
		else
		{
			const auto datasetClass = dataset.getDataType().getClass();
			if (datasetClass != H5T_INTEGER && datasetClass != H5T_FLOAT && datasetClass != H5T_ENUM)
				return;

			const auto dataspace = dataset.getSpace();
			if (dataspace.getSimpleExtentNdims() != 2)
				return;
			hsize_t matrixShape[2] = {};
			dataspace.getSimpleExtentDims(matrixShape, nullptr);
			if (matrixShape[0] != loaderInfo._pointsDataset->getNumPoints() || matrixShape[1] == 0)
				return;

			std::vector<QString> dimensionNames(matrixShape[1]);
			for (std::size_t column = 0; column < matrixShape[1]; ++column)
				dimensionNames[column] = QString::number(column + 1);

			const auto matrixRows = static_cast<std::uint64_t>(matrixShape[0]);
			const auto matrixColumns = static_cast<std::uint64_t>(matrixShape[1]);
			const auto baseName = QString::fromLocal8Bit(h5datasetName.c_str());
			const auto isObservationPairMatrix = isObservationPairMatrixName(baseName) && matrixRows == loaderInfo._observationRowOrder.size() && matrixColumns == loaderInfo._observationRowOrder.size();
			const auto columnOrder = isObservationPairMatrix ? loaderInfo._observationRowOrder : std::vector<std::uint64_t>{};

			if (loaderInfo._metadataStorageBackendType == pointdata::storage::StorageBackendType::Tiled)
			{
				const auto elementType = getTiledElementType(dataset.getDataType(), loaderInfo._metadataStorageType);
				auto staging = stageDenseData(dataset, elementType, matrixRows, matrixColumns, loaderInfo._metadataStagingDirectory, loaderInfo._metadataTiledStorageConfiguration, {}, nullptr, loaderInfo._zstdCompressionLevel, {}, loaderInfo._observationRowOrder, columnOrder);
				auto tiledBackend = createStagedTiledBackend(matrixRows, matrixColumns, elementType, loaderInfo._metadataTiledStorageConfiguration, staging);
				mv::Dataset<Points> numericalMetaDataset = mv::data().createDerivedDataset<Points>(baseName, loaderInfo._pointsDataset, {}, false);
				numericalMetaDataset->initializeStorageBackend(std::move(tiledBackend));
				numericalMetaDataset->setDimensionNames(dimensionNames);
				numericalMetaDataset->setProperty("Sample Names", loaderInfo._sampleNames);
				mv::events().notifyDatasetAdded(numericalMetaDataset);
				mv::events().notifyDatasetDataChanged(numericalMetaDataset);
			}
			else
			{
				H5Utils::MultiDimensionalData<numericMetaDataType> matrixData;
				if (!H5Utils::read_multi_dimensional_data(dataset, matrixData))
					return;
				reorderObservationRows(matrixData.data, matrixRows, matrixColumns, loaderInfo._observationRowOrder);
				reorderObservationColumns(matrixData.data, matrixRows, matrixColumns, columnOrder);
				auto numericalMetaDataset = H5Utils::addNumericalMetaData(matrixData.data, dimensionNames, false, loaderInfo._pointsDataset, baseName, loaderInfo._metadataStorageType);
				numericalMetaDataset->setProperty("Sample Names", loaderInfo._sampleNames);
			}

			if (progress)
				progress(1.0f, baseName);
		}
	}


	template<typename numericalMetaDataType>
	void LoadSampleNamesAndMetaData(H5::Group& group, LoaderInfo& loaderInfo, const MetadataProgressCallback& progress)
	{
		static_assert(std::is_same<numericalMetaDataType, float>::value, "");
		auto nrOfObjects = group.getNumObjs();

		std::filesystem::path path(group.getObjName());
		std::string h5GroupName = path.filename().string();

		if (ContainsSparseMatrix(group))
		{
			bool loadSparseSuccess = LoadSparseMatrix(group, loaderInfo);
			if (progress)
				progress(1.0f, QString::fromStdString(h5GroupName));
			return;
		}
			
		std::vector<numericalMetaDataType> numericalMetaData;
		std::size_t nrOfNumericalMetaData = 0;
		std::vector<QString> numericalMetaDataDimensionNames;
		std::size_t nrOfRows = loaderInfo._pointsDataset->getNumPoints();
		std::map<std::string, std::vector<QString>> categories;

		bool categoriesLoaded = LoadCategories(group, categories);

		std::map<QString, std::vector<unsigned>> codedCategories;
		if (LoadCodedCategories(group, codedCategories))
		{
			reorderClusterIndices(codedCategories, loaderInfo._sourceToObservationRow);
			std::size_t count = 0;
			for (auto it = codedCategories.cbegin(); it != codedCategories.cend(); ++it)
				count += it->second.size();
			if (count != nrOfRows)
				std::cout << "WARNING: " << "not all datapoints are accounted for" << std::endl;

			std::size_t posFound = h5GroupName.find("_color");
			if (posFound == std::string::npos)
			{
				if (count == nrOfRows)
				{
					if (shouldLoadClusterSet(loaderInfo, group.getObjName()))
						H5Utils::addClusterMetaData(codedCategories, h5GroupName.c_str(), loaderInfo._pointsDataset);
				}
			}
			else
			{
				bool itemsAreColors = true;
				for (auto codedCat = codedCategories.cbegin(); codedCat != codedCategories.cend(); ++codedCat)
				{
					if (codedCat->first != "NA")
					{
						if (!QColor::isValidColor(codedCat->first))
						{

							itemsAreColors = false;
							break;
						}
					}
				}
				if (itemsAreColors)
				{
					int options = 2;
					for(int option =0; option < options; ++option)
					{
						QString datasetNameToFind = h5GroupName.c_str();
						datasetNameToFind.resize(posFound);
						if(option ==0)
							datasetNameToFind += "_label";
						if (datasetNameToFind[0] == '/')
							datasetNameToFind.remove(0, 1);
						DataHierarchyItem* foundDataset = GetDerivedDataset(datasetNameToFind, loaderInfo._pointsDataset);
						if (foundDataset)
						{
							foundDataset->setLocked(true);
							if (foundDataset->getDataType() == DataType("Clusters"))
							{
								//std::cout << " --- " << datasetNameToFind.toStdString() << " --- " << std::endl;
								auto& clusters = foundDataset->getDataset<Clusters>()->getClusters();
								int unchangedClusterColors = 0;
								//#pragma  omp parallel for schedule(dynamic,1)
								for (long long i = 0; i < clusters.size(); ++i)
								{
									const auto& clusterIndices = clusters[i].getIndices();
									std::set<uint32_t> clusterIndicesSet(clusterIndices.cbegin(), clusterIndices.cend());
									bool clusterColorChanged = false;
									for (auto codedCat = codedCategories.cbegin(); codedCat != codedCategories.cend(); ++codedCat)
									{
										const auto& indices = codedCat->second;
										if (indices.size() == clusterIndices.size())
										{

											std::set<uint32_t> indicesSet(indices.cbegin(), indices.cend());
											if (indicesSet == clusterIndicesSet)
											{
												bool subset = (indices.size() > clusterIndices.size());
												QString newColor = QColor::isValidColor(codedCat->first) ? codedCat->first : "#000000";

												clusters[i].setColor(newColor);
												clusterColorChanged = true;
												break;
											}
										}
									}
									if (!clusterColorChanged)
									{
										for (auto codedCat = codedCategories.cbegin(); codedCat != codedCategories.cend(); ++codedCat)
										{
											const auto& indices = codedCat->second;
											if (indices.size() > clusterIndices.size())
											{
												std::set<uint32_t> indicesSet(indices.cbegin(), indices.cend());
												if (std::includes(indicesSet.cbegin(), indicesSet.cend(), clusterIndicesSet.cbegin(), clusterIndicesSet.cend()))
												{
													bool subset = (indices.size() > clusterIndices.size());
													QString newColor = QColor::isValidColor(codedCat->first) ? codedCat->first : "#000000";
													clusters[i].setColor(newColor);
													clusterColorChanged = true;
													break;
												}
											}
										}
									}
									if (!clusterColorChanged)
									{
										++unchangedClusterColors;
										clusters[i].setColor("#000000");
										//	std::cout << "cluster " << clusters[i].getName().toStdString() << " color " << clusters[i].getColor().name().toStdString() << " was not changed" << std::endl;
									}
								}
								if (unchangedClusterColors < clusters.size())
								{
									events().notifyDatasetDataChanged(foundDataset->getDataset());
								}

								if (unchangedClusterColors)
								{
									// if not all cluster colors where changed, we will add the color as well so at least it's visible.
									std::map<QString, QColor> colors;
									for (auto it = codedCategories.cbegin(); it != codedCategories.cend(); ++it)
										colors[it->first] = QColor(it->first);


									if (shouldLoadClusterSet(loaderInfo, group.getObjName()))
										H5Utils::addClusterMetaData(codedCategories, h5GroupName.c_str(), loaderInfo._pointsDataset, colors);
									option = options;
								}
							}
							foundDataset->setLocked(false);
						}
					}

					
				}
				else
				{
					if (shouldLoadClusterSet(loaderInfo, group.getObjName()))
						H5Utils::addClusterMetaData(codedCategories, h5GroupName.c_str(), loaderInfo._pointsDataset);
				}
			}
		}
		else
		{
			// first do the basics
			for (int load_colors = 0; load_colors < 2; ++load_colors)
			{

				for (auto go = 0; go < nrOfObjects; ++go)
				{
					std::string objectName1 = group.getObjnameByIdx(go);
					std::size_t posFound = objectName1.find("_color");
					if (load_colors == 0)
					{
						if (posFound != std::string::npos)
							continue;
					}
					else
					{
						if (posFound == std::string::npos)
							continue;
					}
					if (objectName1[0] == '\\')
						objectName1.erase(objectName1.begin());
					H5G_obj_t objectType1 = group.getObjTypeByIdx(go);

					if (objectType1 == H5G_DATASET)
					{
						H5::DataSet dataSet = group.openDataSet(objectName1);
						if (!((objectName1 == "index") || (objectName1 == "_index")))
						{

							if (categories.find(objectName1) != categories.end())
							{
								if (dataSet.attrExists("categories"))
								{
									std::vector<uint64_t> index;
									const std::vector<QString>& labels = categories[objectName1];
									if (H5Utils::read_vector(group, objectName1, &index))
									{
										std::map<QString, std::vector<unsigned>> indices;
										if (index.size() == loaderInfo._pointsDataset->getNumPoints())
										{
											for (unsigned destinationRow = 0; destinationRow < index.size(); ++destinationRow)
											{
												const auto sourceRow = loaderInfo._observationRowOrder.empty() ? destinationRow : static_cast<unsigned>(loaderInfo._observationRowOrder.at(destinationRow));
												if (index[sourceRow] >= labels.size())
													continue;
												indices[labels[index[sourceRow]]].push_back(destinationRow);
											}
											for (auto indices_iterator = indices.begin(); indices_iterator != indices.end(); ++indices_iterator)
											{
												std::sort(indices_iterator->second.begin(), indices_iterator->second.end());
												auto ignore = std::unique(indices_iterator->second.begin(), indices_iterator->second.end());
												assert(indices_iterator->second.size() > 0);
											}
											if (load_colors == 0)
											{
												if (shouldLoadClusterSet(loaderInfo, dataSet.getObjName()))
													H5Utils::addClusterMetaData(indices, dataSet.getObjName().c_str(), loaderInfo._pointsDataset);
											}
											else
											{
												const std::vector<QString>& items = categories[objectName1];
												bool itemsAreColors = true;
												for (std::size_t i = 0; i < items.size(); ++i)
												{
													if (items[i] != "NA")
													{
														if (!QColor::isValidColor(items[i]))
														{

															itemsAreColors = false;
															break;
														}
													}
												}
												if (itemsAreColors)
												{
													QString datasetNameToFind = h5GroupName.c_str();
													datasetNameToFind += "/";
													

													const int options = 2;
													for(int option=0; option < options; ++option)
													{
														QString temp = objectName1.c_str();

														temp.resize(posFound);
														if(option==0)
															temp += "_label";
														datasetNameToFind += temp;
														if (datasetNameToFind[0] == '/')
															datasetNameToFind.remove(0, 1);
														std::cout << "matching colors for " << datasetNameToFind.toStdString() << "  " << std::endl;
														DataHierarchyItem* foundDataset = GetDerivedDataset(datasetNameToFind, loaderInfo._pointsDataset);
														if (foundDataset)
														{
															foundDataset->setLocked(true);
															if (foundDataset->getDataType() == DataType("Clusters"))
															{

																auto& clusters = foundDataset->getDataset<Clusters>()->getClusters();
																int unchangedClusterColors = 0;
																//#pragma omp parallel for schedule(dynamic,1)
																for (long long i = 0; i < clusters.size(); ++i)
																{
																	const auto& clusterIndices = clusters[i].getIndices();
																	assert(std::is_sorted(clusterIndices.cbegin(), clusterIndices.cend()));
																	bool clusterColorChanged = false;
																	for (auto indices_iterator = indices.cbegin(); indices_iterator != indices.cend(); ++indices_iterator)
																	{
																		const auto& colorIndices = indices_iterator->second;
																		assert(std::is_sorted(colorIndices.cbegin(), colorIndices.cend()));
																		if (clusterIndices == colorIndices)
																		{
																			QString newColor = QColor::isValidColor(indices_iterator->first) ? indices_iterator->first : "#000000";
																			clusters[i].setColor(newColor);

																			clusterColorChanged = true;
																			break;
																		}
																	}
																	if (!clusterColorChanged)
																	{
																		std::cout << "no exact match found for " << clusters[i].getName().toStdString() << std::endl;
																		for (auto indices_iterator = indices.cbegin(); indices_iterator != indices.cend(); ++indices_iterator)
																		{
																			const auto& colorIndices = indices_iterator->second;
																			assert(std::is_sorted(colorIndices.cbegin(), colorIndices.cend()));
																			if (colorIndices.size() > clusterIndices.size())
																			{

																				if (std::includes(colorIndices.cbegin(), colorIndices.cend(), clusterIndices.cbegin(), clusterIndices.cend()))
																				{
																					QString newColor = QColor::isValidColor(indices_iterator->first) ? indices_iterator->first : "#000000";
																					std::cout << "match found for " << clusters[i].getName().toStdString() << " color = " << newColor.toStdString() << " (" << colorIndices.size() << " vs " << clusterIndices.size() << ")" << std::endl;
																					clusters[i].setColor(newColor);

																					clusterColorChanged = true;
																					break;
																				}
																			}
																		}
																	}

																	if (!clusterColorChanged)
																	{
																		++unchangedClusterColors;
																		std::cout << "no  match found for " << clusters[i].getName().toStdString() << std::endl;
																		clusters[i].setColor("#000000");
																	}

																}
																if (unchangedClusterColors < clusters.size())
																{
																	events().notifyDatasetDataChanged(foundDataset->getDataset());
																}
																	

																if (unchangedClusterColors)
																{
																	// if not all cluster colors where changed, we will add the color as well so at least it's visible.
																	std::map<QString, QColor> colors;
																	for (auto it = indices.cbegin(); it != indices.cend(); ++it)
																		colors[it->first] = QColor(it->first);

																	if (shouldLoadClusterSet(loaderInfo, dataSet.getObjName()))
																		H5Utils::addClusterMetaData(indices, dataSet.getObjName().c_str(), loaderInfo._pointsDataset, colors);

																}
															}
															foundDataset->setLocked(false);
														}
													}
													

												}
											}
										}
									}
								}

							}
							else
							{
								auto datasetClass = dataSet.getDataType().getClass();

								if ((datasetClass == H5T_INTEGER) || (datasetClass == H5T_FLOAT) || (datasetClass == H5T_ENUM))
								{
									std::vector<float> values;
									if (H5Utils::read_vector(group, objectName1, &values))
									{
										// 1 dimensional
										if (values.size() == loaderInfo._pointsDataset->getNumPoints())
										{
											reorderObservationRows(values, values.size(), 1, loaderInfo._observationRowOrder);
											numericalMetaData.insert(numericalMetaData.end(), values.cbegin(), values.cend());
											numericalMetaDataDimensionNames.push_back(dataSet.getObjName().c_str());
										}
									}
									else
									{
										// multi-dimensional,  only 2 supported for now
										H5Utils::MultiDimensionalData<float> mdd;

										if (H5Utils::read_multi_dimensional_data(dataSet, mdd))
										{
											if (mdd.size.size() == 2)
											{
												if (mdd.size[0] == loaderInfo._pointsDataset->getNumPoints() && mdd.size[1] > 0)
												{
													reorderObservationRows(mdd.data, mdd.size[0], mdd.size[1], loaderInfo._observationRowOrder);
													const auto pairwiseMatrix = isObservationPairMatrixName(QString::fromStdString(h5GroupName)) && mdd.size[1] == loaderInfo._observationRowOrder.size();
													if (pairwiseMatrix)
														reorderObservationColumns(mdd.data, mdd.size[0], mdd.size[1], loaderInfo._observationRowOrder);

													QString baseString = dataSet.getObjName().c_str();
													std::vector<QString> dimensionNames(mdd.size[1]);
													for (std::size_t l = 0; l < mdd.size[1]; ++l)
													{
														dimensionNames[l] = QString::number(l + 1);
													}
													mv::Dataset<Points> numericalMetaDataset = H5Utils::addNumericalMetaData(mdd.data, dimensionNames, false, loaderInfo._pointsDataset, baseString, loaderInfo._metadataStorageType);
													numericalMetaDataset->setProperty("Sample Names", loaderInfo._sampleNames);
													if (loaderInfo._metadataStorageBackendType == pointdata::storage::StorageBackendType::Tiled)
													{
														const auto rows = static_cast<std::uint64_t>(mdd.size[0]);
														const auto columns = static_cast<std::uint64_t>(mdd.size[1]);
														const auto elementType = getTiledElementType(dataSet.getDataType(), loaderInfo._metadataStorageType);
														const auto columnOrder = pairwiseMatrix ? loaderInfo._observationRowOrder : std::vector<std::uint64_t>{};
														auto staging = stageDenseData(dataSet, elementType, rows, columns, loaderInfo._metadataStagingDirectory, loaderInfo._metadataTiledStorageConfiguration, {}, nullptr, loaderInfo._zstdCompressionLevel, {}, loaderInfo._observationRowOrder, columnOrder);
														numericalMetaDataset->initializeStorageBackend(createStagedTiledBackend(rows, columns, elementType, loaderInfo._metadataTiledStorageConfiguration, staging));
													}
												}
											}
										}
									}

								}
								else if (datasetClass == H5T_COMPOUND)
								{
									std::map<std::string, std::vector<QVariant> >result;
									if (H5Utils::read_compound(dataSet, result))
									{
										int i = 0;
										++i;
									}

								}
								else // try to read as strings for now
								{

									std::map<QString, std::vector<unsigned>> indices;
									std::vector<QString> items;
									H5Utils::read_vector_string(dataSet, items);
									if (items.size() == loaderInfo._pointsDataset->getNumPoints())
									{
										for (unsigned destinationRow = 0; destinationRow < items.size(); ++destinationRow)
										{
											const auto sourceRow = loaderInfo._observationRowOrder.empty() ? destinationRow : static_cast<unsigned>(loaderInfo._observationRowOrder.at(destinationRow));
											indices[items[sourceRow]].push_back(destinationRow);
										}
										if (shouldLoadClusterSet(loaderInfo, dataSet.getObjName()))
											H5Utils::addClusterMetaData(indices, dataSet.getObjName().c_str(), loaderInfo._pointsDataset);
									}
									else
									{
										bool itemsAreColors = true;
										for (std::size_t i = 0; i < items.size(); ++i)
										{
											if (items[i] != "NA")
											{
												if (!QColor::isValidColor(items[i]))
												{

													itemsAreColors = false;
													break;
												}
											}
										}
										if (itemsAreColors)
										{
											std::size_t posFound = posFound = objectName1.find("_color");
											if (posFound != std::string::npos)
											{
												QString datasetNameToFind;
												QString temp = objectName1.c_str();
												temp.resize(posFound);
												datasetNameToFind = QString("obs/") + temp;

												DataHierarchyItem* foundDataset = GetDerivedDataset(datasetNameToFind, loaderInfo._pointsDataset);
												if (foundDataset)
												{
													if (foundDataset->getDataType() == DataType("Clusters"))
													{
														auto& clusters = foundDataset->getDataset<Clusters>()->getClusters();
														if (clusters.size() == items.size())
														{
										for (qsizetype clusterIndex = 0; clusterIndex < clusters.size(); ++clusterIndex)
											clusters[clusterIndex].setColor(items.at(static_cast<std::size_t>(clusterIndex)));

															events().notifyDatasetDataChanged(foundDataset->getDataset());
														}
													}
												}
											}

										}

									}
								}
							}

						}
					}
					else if (objectType1 == H5G_GROUP)
					{
						H5::Group group2 = group.openGroup(objectName1);
						LoadSampleNamesAndMetaData<numericalMetaDataType>(group2, loaderInfo, progress);
					}

					if (progress)
						progress(static_cast<float>(load_colors * nrOfObjects + go + 1) / static_cast<float>(std::max<hsize_t>(1, nrOfObjects * 2)), QString::fromStdString(objectName1));
				}


			}
		}

		if (numericalMetaDataDimensionNames.size())
		{
			QString numericalMetaDataString;
			if (numericalMetaDataDimensionNames.size() == 1)
				numericalMetaDataString = numericalMetaDataDimensionNames[0];
			else 
				numericalMetaDataString = QString("Numerical Data (") + QString(h5GroupName.c_str()) + QString(")");
			Dataset<Points> numericalMetaDataset = H5Utils::addNumericalMetaData(numericalMetaData, numericalMetaDataDimensionNames, true, loaderInfo._pointsDataset, numericalMetaDataString);
			numericalMetaDataset->setProperty("Sample Names", loaderInfo._sampleNames);
		}
	}

	void LoadSampleNamesAndMetaDataFloat(H5::DataSet& dataset, LoaderInfo &loaderInfo, MetadataProgressCallback progress)
	{
		 H5AD::LoadSampleNamesAndMetaData<float>(dataset, loaderInfo, progress);
	}

	void LoadSampleNamesAndMetaDataFloat(H5::Group& group, LoaderInfo& loaderInfo, MetadataProgressCallback progress)
	{
		 H5AD::LoadSampleNamesAndMetaData<float>(group, loaderInfo, progress);
	}
	

}// namespace
