#pragma once

#include "ClusterData/Cluster.h"
#include "ClusterData/ClusterData.h"
#include "H5ADClusterSetInfo.h"
#include "H5Utils.h"
#include "PointData/PointData.h"
#include <PointData/storage/interface/PointsStorageBackendTypes.h>

#include <functional>
#include <cstddef>

#include <QMap>
#include <QDateTime>
#include <QString>
#include <QStringList>

#include <chrono>

namespace H5AD
{
	/** Dense X staging counters captured for an optional import benchmark report. */
	struct DenseStagingBenchmarkMetrics
	{
		QString sourceLayout;
		QString sourceElementType;
		QString codecName;
		int targetElementType = -1;
		std::uint64_t sourceElementSizeBytes = 0;
		std::uint64_t elementSizeBytes = 0;
		std::uint64_t sourceChunkRows = 0;
		std::uint64_t sourceChunkColumns = 0;
		std::uint64_t elapsedMilliseconds = 0;
		std::uint64_t hdf5ReadMilliseconds = 0;
		std::uint64_t encodeAndWriteWorkerMilliseconds = 0;
		std::uint64_t stagedBytes = 0;
		std::uint64_t codecInputBytes = 0;
		std::uint64_t packedFileBytes = 0;
		std::uint64_t tileCount = 0;
		std::uint64_t superTileCount = 0;
		std::uint64_t rowStripCount = 0;
		std::uint64_t columnStripCount = 0;
		std::uint64_t rowStripPreparationNanoseconds = 0;
		std::uint64_t rowStripEncodeNanoseconds = 0;
		std::uint64_t rowStripWriteNanoseconds = 0;
		std::uint64_t columnStripPreparationNanoseconds = 0;
		std::uint64_t columnStripEncodeNanoseconds = 0;
		std::uint64_t columnStripWriteNanoseconds = 0;
		std::uint64_t finalizeNanoseconds = 0;
		std::uint64_t maximumInFlightBytes = 0;
		std::size_t maximumActiveEncoders = 0;
		std::size_t maximumQueuedSuperTiles = 0;
	};

	/** Sparse-to-tiled staging and point-data backend metrics for an optional import report. */
	struct SparseStagingBenchmarkMetrics
	{
		QString sourceElementType;
		QString codecName;
		std::uint64_t storedEntryCount = 0;
		std::uint64_t inputValueBytes = 0;
		std::uint64_t inputIndexBytes = 0;
		std::uint64_t inputPointerBytes = 0;
		std::uint64_t denseEquivalentBytes = 0;
		std::uint64_t stagedBytes = 0;
		std::uint64_t codecInputBytes = 0;
		std::uint64_t packedFileBytes = 0;
		std::uint64_t tileCount = 0;
		std::uint64_t superTileCount = 0;
		std::uint64_t chunkCount = 0;
		std::uint64_t rowsPerChunk = 0;
		std::uint64_t hdf5ReadCalls = 0;
		std::uint64_t indptrReadCalls = 0;
		std::uint64_t indicesReadCalls = 0;
		std::uint64_t valuesReadCalls = 0;
		std::uint64_t hdf5ReadMilliseconds = 0;
		std::uint64_t indptrReadMilliseconds = 0;
		std::uint64_t indicesReadMilliseconds = 0;
		std::uint64_t valuesReadMilliseconds = 0;
		std::uint64_t bucketingMilliseconds = 0;
		std::uint64_t materializationWorkerMilliseconds = 0;
		std::uint64_t encodeAndWriteWorkerMilliseconds = 0;
		std::uint64_t rowStripPreparationNanoseconds = 0;
		std::uint64_t rowStripEncodeNanoseconds = 0;
		std::uint64_t rowStripWriteNanoseconds = 0;
		std::uint64_t rowStripWorkerCpuNanoseconds = 0;
		std::uint64_t rowWriterLockWaitNanoseconds = 0;
		std::uint64_t rowWriterLockHoldNanoseconds = 0;
		std::uint64_t columnStripPreparationNanoseconds = 0;
		std::uint64_t columnStripEncodeNanoseconds = 0;
		std::uint64_t columnStripWriteNanoseconds = 0;
		std::uint64_t columnStripWorkerCpuNanoseconds = 0;
		std::uint64_t columnWriterLockWaitNanoseconds = 0;
		std::uint64_t columnWriterLockHoldNanoseconds = 0;
		std::uint64_t pendingFutureWaitNanoseconds = 0;
		std::uint64_t finalizeNanoseconds = 0;
		std::uint64_t elapsedMilliseconds = 0;
		std::uint64_t backendConstructionNanoseconds = 0;
		std::uint64_t datasetBackendInitializationNanoseconds = 0;
		std::uint64_t maximumPendingBytes = 0;
		std::uint64_t pendingByteLimit = 0;
		std::size_t maximumActiveBucketers = 0;
		std::size_t maximumActiveEncoders = 0;
		std::size_t maximumPendingEncoders = 0;
		std::size_t maximumPendingSuperTiles = 0;
		std::size_t bucketingWorkers = 0;
		std::size_t stagingWorkers = 0;
		std::size_t stripWorkerPoolSize = 0;
		std::size_t maximumActiveStripWorkers = 0;
		bool completed = false;
	};

	/** Shared timing state for one optional H5AD import benchmark report. */
	struct ImportBenchmarkData
	{
		QString outputFilePath;
		QDateTime startedUtc;
		std::chrono::steady_clock::time_point startedAt;
		std::uint64_t pointDataStageMilliseconds = 0;
		std::uint64_t metadataStageMilliseconds = 0;
		std::uint64_t publishStageMilliseconds = 0;
		QMap<QString, std::uint64_t> metadataJobMilliseconds;
		DenseStagingBenchmarkMetrics denseStaging;
		SparseStagingBenchmarkMetrics sparseStaging;
	};

	/** Reports normalized point-data loading or staging progress in the range [0, 1]. */
	using ProgressCallback = std::function<void(float, const QString&)>;

	/** Reports normalized metadata progress and the child HDF5 object being processed. */
	using MetadataProgressCallback = std::function<void(float, const QString&)>;

	/**
	 * @brief Shared state passed through H5AD staging and metadata operations.
	 *
	 * The point dataset is owned by the ManiVault data model. The source file
	 * name, staging directory, and discovered names are copied into this state.
	 * Each staged point-data state owns one per-import staging directory and
	 * remains available while the point-data storage uses its packed files. The
	 * directory is removed when the source-backed storage releases its lifetime
	 * owner.
	 */
	struct LoaderInfo
	{
		mv::Dataset<Points>          _pointsDataset;             /**< Point dataset being populated. */
		QString                      _sourceFileName;            /**< Source H5AD file path. */
		QString                      _observationOrderBy; /**< obs categorical field requested for stable row grouping. */
		std::vector<std::uint64_t>   _observationRowOrder; /**< Output row to source row mapping; empty preserves source order. */
		std::vector<std::uint64_t>   _sourceToObservationRow; /**< Source row to output row mapping; empty preserves source order. */
		std::shared_ptr<ImportBenchmarkData> _importBenchmark; /**< Optional instrumentation collected for the import benchmark JSON. */
		QString                      _stagingDirectory;         /**< Application-managed staging root used for this import. */
		mv::pointdata::storage::StorageBackendType _storageBackendType = mv::pointdata::storage::StorageBackendType::Tiled; /**< Selected backend for X; sparse input is retained in memory, while tiled input uses packed staging. */
		int                          _storageType = -3; /**< Selected X element type index or optimized/source-type sentinel. */
		mv::pointdata::storage::StorageBackendConfiguration _tiledStorageConfiguration; /**< Selected tiled geometry and cache settings for X. */
		mv::pointdata::storage::SparseStorageBackendConfiguration _sparseStorageConfiguration; /**< Selected CSR/CSC indexes for sparse X. */
		std::size_t                  _bucketingThreadCount = 4; /**< Worker limit for sparse CSR bucketing. */
		std::size_t                  _stagingThreadCount = 4; /**< Worker limit for packed tile materialization and encoding. */
		std::size_t                  _rowChunkTileFactor = 3; /**< Tile-height multiple grouped into each CSR staging batch. */
		int                          _zstdCompressionLevel = 3; /**< Zstandard compression level selected for the imported X dataset. */
		mv::pointdata::storage::StorageBackendType _metadataStorageBackendType = mv::pointdata::storage::StorageBackendType::Dense; /**< Storage backend for numeric obsm matrices. */
		mv::pointdata::storage::StorageBackendConfiguration _metadataTiledStorageConfiguration; /**< Tile settings for numeric obsm matrices. */
		QString                      _metadataStagingDirectory; /**< Staging directory used for tiled numeric metadata matrices. */
		int                          _metadataStorageType = -3; /**< Target numeric type for obsm matrices. */
		QMap<QString, H5ADClusterSetInfo> _availableClusterSets; /**< Discovered categorical sets in obs, with source details for filtering. */
		QStringList                  _selectedClusterSets; /**< Selected categorical sets to create while importing obs. */
		bool                         _filterClusterSets = false; /**< Whether the current obs import should restrict cluster creation. */
		std::vector<QString>         _originalDimensionNames;    /**< Dimension names discovered from var. */
		std::vector<std::int32_t>    _selectedDimensionIndices;  /**< Selected source X columns, in output order. */
		QVariantList                 _sampleNames;               /**< Sample names discovered from obs. */
		std::vector<bool>            _enabledDimensions;         /**< Optional dimension-selection mask. */
		std::vector<std::ptrdiff_t>  _selectedDimensionsLUT;     /**< Optional lookup from selected to source dimensions. */
	};

	void CreateColorVector(std::size_t nrOfColors, std::vector<QColor>& colors);

	/**
	 * @brief Loads a dense HDF5 dataset into in-memory point data.
	 *
	 * Rank-two datasets are read in row chunks so callers can observe progress and cancel between reads.
	 * The callback is optional and runs synchronously on the calling thread; callback exceptions propagate.
	 *
	 * @param dataset HDF5 dataset to read.
	 * @param loaderInfo Import state and destination dataset.
	 * @param storageType Requested point-data element type or native-format sentinel.
	 * @param progress Optional callback receiving normalized read progress and a phase description.
	 */
	void LoadData(const H5::DataSet& dataset, LoaderInfo& loaderInfo, int storageType, const ProgressCallback& progress = {});

	/**
	 * @brief Loads a sparse HDF5 group into in-memory point data.
	 *
	 * The data, indices, and row-offset arrays are read in chunks. Dense matrix allocation and population report through the optional callback.
	 *
	 * @param group HDF5 group containing the sparse matrix arrays.
	 * @param datasetInfo Import state and destination dataset.
	 * @param storageType Requested point-data element type or native-format sentinel.
	 * @param progress Optional callback receiving normalized load progress and a phase description.
	 */
	void LoadData(H5::Group& group, LoaderInfo& datasetInfo, int storageType, const ProgressCallback& progress = {});

	std::string LoadIndexStrings(H5::DataSet& dataset, std::vector<QString>& result);

	std::string LoadIndexStrings(H5::Group& group, std::vector<QString>& result);

	bool ContainsSparseMatrix(H5::Group& group);

	bool LoadSparseMatrix(H5::Group& group, LoaderInfo& loaderInfo);

	bool LoadCategories(H5::Group& group, std::map<std::string, std::vector<QString>>& categories);

	mv::DataHierarchyItem* GetDerivedDataset(const QString& name, mv::Dataset<Points>& pointsDataset);

	bool LoadCodedCategories(H5::Group& group, std::map<QString, std::vector<unsigned>>& result);

	/**
	 * @brief Loads the H5AD X matrix using the selected point-data storage backend.
	 *
	 * Dense rank-two datasets are read in bounded row chunks. Tiled and sparse storage paths report their own staging phases.
	 * @param h5fILE Open HDF5 file; must remain valid for the duration of the call.
	 * @param loaderInfo Import state and destination dataset.
	 * @param storage_type Requested point-data element/storage type.
	 * @param progress Optional callback receiving normalized point-data loading progress and a phase description.
	 * @return True when X was loaded successfully; false when no supported X object was found.
	 * @throws std::exception When HDF5 access, data conversion, or staging fails.
	 */
	bool load_X(std::unique_ptr<H5::H5File>& h5fILE, LoaderInfo &loaderInfo, int storage_type, ProgressCallback progress = {});

	/**
	 * Loads floating-point sample metadata from one HDF5 dataset.
	 * @param dataset HDF5 dataset containing compound metadata fields.
	 * @param loaderInfo Import state and destination dataset.
	 * @param progress Optional callback receiving field-level progress.
	 */
	void LoadSampleNamesAndMetaDataFloat(H5::DataSet& dataset, LoaderInfo &loaderInfo, MetadataProgressCallback progress = {});
	
	/**
	 * Loads floating-point sample metadata from an HDF5 group, including nested
	 * datasets and sparse metadata representations.
	 * @param group HDF5 group to inspect.
	 * @param loaderInfo Import state and destination dataset.
	 * @param progress Optional callback receiving child-object progress.
	 */
	void LoadSampleNamesAndMetaDataFloat(H5::Group& group, LoaderInfo& loaderInfo, MetadataProgressCallback progress = {});
	

} // namespace H5AD

