#pragma once

#include "camera/iFrameSource.hpp"
#include "config/deploymentConfig.hpp"
#include "core/result.hpp"
#include "executor/batchPipelineExecutor.hpp"
#include "executor/executorOptions.hpp"
#include "executor/executorRegistry.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/nodeGroupExecutor.hpp"
#include "executor/parallelPipelineExecutor.hpp"
#include "executor/serialPipelineExecutor.hpp"
#include "executor/taskParallelPipelineExecutor.hpp"
#include "graph/graphDefinition.hpp"
#include "graph/graphExecutor.hpp"
#include "pipeline/iStagedVisionPipeline.hpp"
#include "pipeline/iVisionPipeline.hpp"
#include "pipeline/partPipeline.hpp"
#include "runtime/aggregator.hpp"
#include "runtime/inspectionSession.hpp"
#include "runtime/streamSession.hpp"

#include <concepts>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace visionRuntime::runtime {

// Long-lived runtime host owning an ExecutorRegistry for cross-session shared
// executors and providing factory helpers for executors and sessions.
class VisionRuntime final {
public:
	VisionRuntime() = default;
	~VisionRuntime() {
		shutdown(executor::StopMode::Immediate);
	}

	VisionRuntime(const VisionRuntime&) = delete;
	VisionRuntime& operator=(const VisionRuntime&) = delete;
	VisionRuntime(VisionRuntime&&) = delete;
	VisionRuntime& operator=(VisionRuntime&&) = delete;

	[[nodiscard]] executor::ExecutorRegistry& executorRegistry() noexcept {
		return registry_;
	}

	[[nodiscard]] const executor::ExecutorRegistry& executorRegistry() const noexcept {
		return registry_;
	}

	template<typename Output, typename Input = pipeline::PipelinePacket>
	[[nodiscard]] core::Result<void> registerExecutor(
		std::string key,
		std::shared_ptr<executor::IPipelineExecutor<Output, Input>> executor) {
		return registry_.registerExecutor(std::move(key), std::move(executor));
	}

	template<typename Output, typename Input = pipeline::PipelinePacket>
	[[nodiscard]] core::Result<std::shared_ptr<executor::IPipelineExecutor<Output, Input>>>
	findExecutor(std::string_view key) const {
		return registry_.find<Output, Input>(key);
	}

	[[nodiscard]] core::Result<void> unloadExecutor(std::string_view key) {
		return registry_.unregister(key);
	}

	void shutdown(executor::StopMode mode = executor::StopMode::Immediate) noexcept {
		registry_.stopAll(mode);
		registry_.waitAll();
	}

	template<typename Output, typename Input = pipeline::PipelinePacket>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output, Input>>>
	createSerialExecutor(
		std::type_identity_t<std::unique_ptr<pipeline::IVisionPipeline<Output, Input>>> pipeline,
		executor::ExecutorOptions options = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output, Input>>>;
		if (!pipeline) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument, "serial executor requires a pipeline"));
		}
		if (auto valid = validateOptions(options); !valid) {
			return Result::failure(valid.status());
		}
		return Result::success(
			std::make_shared<executor::SerialPipelineExecutor<Output, Input>>(
				std::move(pipeline), options));
	}

	template<typename Output>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createStageParallelExecutor(
		std::unique_ptr<pipeline::IStagedVisionPipeline<Output>> pipeline,
		executor::ExecutorOptions options = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		if (!pipeline) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stage parallel executor requires a staged pipeline"));
		}
		if (auto valid = validateOptions(options); !valid) {
			return Result::failure(valid.status());
		}
		return Result::success(
			std::make_shared<executor::ParallelPipelineExecutor<Output>>(
				std::move(pipeline), options));
	}

	template<typename Output, typename Input = pipeline::PipelinePacket, typename Factory>
		requires std::invocable<Factory&> &&
			std::convertible_to<const Factory&, executor::PipelineFactory<Output, Input>>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output, Input>>>
	createTaskParallelExecutor(
		const Factory& factory,
		executor::ExecutorOptions options = {},
		executor::TaskParallelOptions parallel = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output, Input>>>;
		auto built = executor::TaskParallelPipelineExecutor<Output, Input>::create(
			factory, options, parallel);
		if (!built) {
			return Result::failure(built.status());
		}
		return Result::success(std::shared_ptr<executor::IPipelineExecutor<Output, Input>>(
			std::move(built).value()));
	}

	template<typename Output>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createBatchExecutor(
		std::unique_ptr<pipeline::IStagedVisionPipeline<Output>> pipeline,
		const config::DeploymentConfig& config,
		executor::BatchInferenceOptions batchOptions = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		if (config.executor.performancePolicy == config::PerformancePolicy::TaskParallel) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"taskParallel cannot be combined with batch execution"));
		}
		if (!pipeline) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument, "batch executor requires a staged pipeline"));
		}
		auto options = toExecutorOptions(config.executor);
		if (!options) {
			return Result::failure(options.status());
		}
		return Result::success(
			std::make_shared<executor::BatchPipelineExecutor<Output>>(
				std::move(pipeline), options.value(), batchOptions));
	}

	template<typename Output>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createBatchExecutor(
		std::unique_ptr<pipeline::IStagedVisionPipeline<Output>> pipeline,
		executor::ExecutorOptions options,
		executor::BatchInferenceOptions batchOptions = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		if (!pipeline) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument, "batch executor requires a staged pipeline"));
		}
		if (auto valid = validateOptions(options); !valid) {
			return Result::failure(valid.status());
		}
		return Result::success(
			std::make_shared<executor::BatchPipelineExecutor<Output>>(
				std::move(pipeline), options, batchOptions));
	}

	template<typename Output>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createGraphExecutor(
		graph::GraphDefinition<Output> definition,
		graph::GraphExecutorOptions options = {}) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		auto built = graph::GraphExecutor<Output>::create(
			std::move(definition), std::move(options));
		if (!built) {
			return Result::failure(built.status());
		}
		return Result::success(std::shared_ptr<executor::IPipelineExecutor<Output>>(
			std::move(built).value()));
	}

	template<typename ItemId, typename Observation>
	[[nodiscard]] core::Result<
		std::shared_ptr<executor::IPipelineExecutor<pipeline::PartFrameResult<ItemId, Observation>>>>
	createNodeGroupExecutor(
		pipeline::PartPipelineSpec<ItemId, Observation> spec,
		executor::NodeGroupExecutorOptions options = {}) const {
		return createNodeGroupExecutor(std::move(spec), &registry_, std::move(options));
	}

	template<typename ItemId, typename Observation>
	[[nodiscard]] static core::Result<
		std::shared_ptr<executor::IPipelineExecutor<pipeline::PartFrameResult<ItemId, Observation>>>>
	createNodeGroupExecutor(
		pipeline::PartPipelineSpec<ItemId, Observation> spec,
		const executor::ExecutorRegistry* registry,
		executor::NodeGroupExecutorOptions options = {}) {
		using FrameResult = pipeline::PartFrameResult<ItemId, Observation>;
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<FrameResult>>>;
		auto built = executor::NodeGroupExecutor<ItemId, Observation>::create(
			std::move(spec), registry, std::move(options));
		if (!built) {
			return Result::failure(built.status());
		}
		return Result::success(std::shared_ptr<executor::IPipelineExecutor<FrameResult>>(
			std::move(built).value()));
	}

	template<typename Output, typename Factory>
		requires std::invocable<Factory&> &&
			std::convertible_to<const Factory&, executor::PipelineFactory<Output>>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createExecutor(
		const Factory& factory,
		const config::DeploymentConfig& config) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		if (config.executor.performancePolicy != config::PerformancePolicy::TaskParallel) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"pipeline factory overload requires taskParallel policy"));
		}
		executor::ExecutorOptions options;
		options.queueCapacity = config.executor.queueCapacity;
		options.queueFullPolicy = config.executor.queueFullPolicy == config::QueueFullPolicy::Block
			? executor::QueueFullPolicy::Block
			: executor::QueueFullPolicy::Drop;
		options.taskTimeout = config.executor.taskTimeout;
		return createTaskParallelExecutor<Output>(
			factory, options, {config.executor.workerCount, config.executor.maxInFlight});
	}

	template<typename Output>
	[[nodiscard]] static core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>
	createExecutor(
		std::unique_ptr<pipeline::IVisionPipeline<Output>> pipeline,
		const config::DeploymentConfig& config) {
		using Result = core::Result<std::shared_ptr<executor::IPipelineExecutor<Output>>>;
		if (!pipeline) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument, "vision runtime requires a pipeline"));
		}
		if (config.executor.performancePolicy == config::PerformancePolicy::TaskParallel) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"taskParallel requires a pipeline factory, not a single pipeline"));
		}
		auto options = toExecutorOptions(config.executor);
		if (!options) {
			return Result::failure(options.status());
		}
		if (config.executor.performancePolicy == config::PerformancePolicy::Serial) {
			return Result::success(
				std::make_shared<executor::SerialPipelineExecutor<Output>>(
					std::move(pipeline), options.value()));
		}

		auto* stagedPipeline = dynamic_cast<pipeline::IStagedVisionPipeline<Output>*>(
			pipeline.get());
		if (stagedPipeline == nullptr) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"pipeline parallel execution requires a staged pipeline"));
		}
		static_cast<void>(pipeline.release());
		return Result::success(
			std::make_shared<executor::ParallelPipelineExecutor<Output>>(
				std::unique_ptr<pipeline::IStagedVisionPipeline<Output>>(stagedPipeline),
				options.value()));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createStreamSession(
		std::unique_ptr<camera::IFrameSource> source,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		StreamSessionOptions<ResultType> options = {},
		bool ownedExecutor = true) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (!source || !executor) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires a non-null source and executor"));
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(source), std::move(executor), std::move(options), ownedExecutor));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createStreamSession(
		std::vector<std::unique_ptr<camera::IFrameSource>> sources,
		std::shared_ptr<executor::IPipelineExecutor<ResultType>> executor,
		StreamSessionOptions<ResultType> options = {},
		bool ownedExecutor = true) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (sources.empty() || !executor) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires at least one source and a non-null executor"));
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(sources), std::move(executor), std::move(options), ownedExecutor));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createStreamSession(
		std::vector<StreamRoute<ResultType>> routes,
		StreamSessionOptions<ResultType> options = {}) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (routes.empty()) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires at least one route"));
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(routes), std::move(options)));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createStreamSession(
		std::unique_ptr<camera::IFrameSource> source,
		std::unique_ptr<pipeline::IVisionPipeline<ResultType>> pipeline,
		const config::DeploymentConfig& config,
		StreamSessionOptions<ResultType> options = {}) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (!source) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires a frame source"));
		}
		auto executor = createExecutor(std::move(pipeline), config);
		if (!executor) {
			return Result::failure(executor.status());
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(source), std::move(executor).value(), std::move(options), true));
	}

	template<typename ResultType, typename Factory>
		requires std::invocable<Factory&> &&
			std::convertible_to<const Factory&, executor::PipelineFactory<ResultType>>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createStreamSession(
		std::unique_ptr<camera::IFrameSource> source,
		const Factory& factory,
		const config::DeploymentConfig& config,
		StreamSessionOptions<ResultType> options = {}) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (!source) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"stream session requires a frame source"));
		}
		auto executor = createExecutor<ResultType>(factory, config);
		if (!executor) {
			return Result::failure(executor.status());
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(source), std::move(executor).value(), std::move(options), true));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<StreamSession<ResultType>>>
	createGraphStreamSession(
		std::unique_ptr<camera::IFrameSource> source,
		graph::GraphDefinition<ResultType> definition,
		graph::GraphExecutorOptions graphOptions = {},
		StreamSessionOptions<ResultType> sessionOptions = {}) {
		using Result = core::Result<std::unique_ptr<StreamSession<ResultType>>>;
		if (!source) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"graph stream session requires a frame source"));
		}
		auto executor = createGraphExecutor(std::move(definition), std::move(graphOptions));
		if (!executor) {
			return Result::failure(executor.status());
		}
		return Result::success(std::make_unique<StreamSession<ResultType>>(
			std::move(source), std::move(executor).value(), std::move(sessionOptions), true));
	}

	[[nodiscard]] static core::Result<std::unique_ptr<InspectionSession>>
	createInspectionSession(
		std::shared_ptr<IAggregator> aggregator,
		InspectionSessionOptions options = {}) {
		using Result = core::Result<std::unique_ptr<InspectionSession>>;
		if (!aggregator) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"inspection session requires an aggregator"));
		}
		if (options.maxInspectionsInFlight == 0) {
			return Result::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"inspection session requires positive maxInspectionsInFlight"));
		}
		return Result::success(std::make_unique<InspectionSession>(
			std::move(aggregator), options));
	}

	template<typename Preset>
	[[nodiscard]] static auto createFromPreset(typename Preset::Options options) {
		return Preset::create(std::move(options));
	}

private:
	[[nodiscard]] static core::Result<void> validateOptions(
		const executor::ExecutorOptions& options) {
		if (options.queueCapacity == 0 || options.stageQueueCapacity == 0 ||
			(options.taskTimeout &&
				(options.taskTimeout->count() <= 0 ||
				 options.taskTimeout->count() > 86400000))) {
			return core::Result<void>::failure(core::Status::error(
				core::StatusCode::InvalidArgument,
				"executor requires positive queue capacities and a valid task timeout"));
		}
		return core::Result<void>::success();
	}

	[[nodiscard]] static core::Result<executor::ExecutorOptions> toExecutorOptions(
		const config::ExecutorConfig& config) {
		executor::ExecutorOptions options;
		options.queueCapacity = config.queueCapacity;
		options.stageQueueCapacity = config.stageQueueCapacity;
		options.taskTimeout = config.taskTimeout;
		options.queueFullPolicy = config.queueFullPolicy == config::QueueFullPolicy::Block
			? executor::QueueFullPolicy::Block
			: executor::QueueFullPolicy::Drop;
		if (auto valid = validateOptions(options); !valid) {
			return core::Result<executor::ExecutorOptions>::failure(valid.status());
		}
		return core::Result<executor::ExecutorOptions>::success(options);
	}

	executor::ExecutorRegistry registry_;
};

} // namespace visionRuntime::runtime
