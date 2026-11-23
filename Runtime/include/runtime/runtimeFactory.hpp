#pragma once

#include "config/deploymentConfig.hpp"
#include "core/result.hpp"
#include "executor/batchPipelineExecutor.hpp"
#include "executor/frameExecutor.hpp"
#include "executor/iPipelineExecutor.hpp"
#include "executor/parallelPipelineExecutor.hpp"
#include "executor/serialPipelineExecutor.hpp"
#include "executor/taskParallelPipelineExecutor.hpp"
#include "logs/logger.hpp"
#include "graph/graphExecutor.hpp"
#include "pipeline/iStagedVisionPipeline.hpp"
#include "pipeline/iVisionPipeline.hpp"
#include "runtime/runtimeSession.hpp"

#include <memory>
#include <concepts>
#include <utility>

namespace visionRuntime::runtime {

class RuntimeFactory {
public:
	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>
	createGraphExecutor(graph::GraphDefinition<ResultType> definition,
		graph::GraphExecutorOptions options = {}) {
		auto built = graph::GraphExecutor<ResultType>::create(
			std::move(definition), std::move(options));
		if (!built) {
			return core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>::failure(
				built.status());
		}
		return core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>::success(
			std::move(built).value());
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<RuntimeSession<ResultType>>>
	createGraphRuntime(std::unique_ptr<camera::IFrameSource> source,
		graph::GraphDefinition<ResultType> definition,
		graph::GraphExecutorOptions graphOptions = {},
		executor::FrameExecutionOptions<ResultType> frameOptions = {}) {
		if (!source) {
			return runtimeFailure<ResultType>(core::StatusCode::InvalidArgument,
				"graph runtime requires a frame source");
		}
		auto built = createGraphExecutor(std::move(definition), std::move(graphOptions));
		if (!built) {
			return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::failure(built.status());
		}
		return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::success(
			std::make_unique<RuntimeSession<ResultType>>(
				std::move(source), std::move(built).value(), std::move(frameOptions)));
	}

	template<typename Preset>
	[[nodiscard]] static auto createFromPreset(typename Preset::Options options) {
		return Preset::create(std::move(options));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<RuntimeSession<ResultType>>>
	createRuntime(
		std::unique_ptr<camera::IFrameSource> source,
		std::unique_ptr<pipeline::IVisionPipeline<ResultType>> pipeline,
		const config::DeploymentConfig& config,
		executor::FrameExecutionOptions<ResultType> options = {}) {
		if (!source) {
			return runtimeFailure<ResultType>(core::StatusCode::InvalidArgument,
				"runtime factory requires a frame source");
		}

		auto executor = createExecutor(std::move(pipeline), config);
		if (!executor) {
			return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::failure(
				executor.status());
		}

		return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::success(
			std::make_unique<RuntimeSession<ResultType>>(
				std::move(source), std::move(executor).value(),
				std::move(options)));
	}

	template<typename ResultType, typename Factory>
		requires std::invocable<Factory&> &&
			std::convertible_to<const Factory&, executor::PipelineFactory<ResultType>>
	[[nodiscard]] static core::Result<std::unique_ptr<RuntimeSession<ResultType>>>
	createRuntime(
		std::unique_ptr<camera::IFrameSource> source,
		const Factory& factory,
		const config::DeploymentConfig& config,
		executor::FrameExecutionOptions<ResultType> options = {}) {
		if (!source) {
			return runtimeFailure<ResultType>(core::StatusCode::InvalidArgument,
				"runtime factory requires a frame source");
		}
		auto built = createExecutor<ResultType>(factory, config);
		if (!built) {
			return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::failure(built.status());
		}
		return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::success(
			std::make_unique<RuntimeSession<ResultType>>(
				std::move(source), std::move(built).value(), std::move(options)));
	}

	template<typename ResultType, typename Factory>
		requires std::invocable<Factory&> &&
			std::convertible_to<const Factory&, executor::PipelineFactory<ResultType>>
	[[nodiscard]] static core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>
	createExecutor(
		const Factory& factory,
		const config::DeploymentConfig& config) {
		if (config.executor.performancePolicy != config::PerformancePolicy::TaskParallel) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"pipeline factory overload requires taskParallel policy");
		}
		executor::ExecutorOptions options;
		options.queueCapacity = config.executor.queueCapacity;
		options.queueFullPolicy = config.executor.queueFullPolicy == config::QueueFullPolicy::Block
			? executor::QueueFullPolicy::Block : executor::QueueFullPolicy::Drop;
		options.taskTimeout = config.executor.taskTimeout;
		auto built = executor::TaskParallelPipelineExecutor<ResultType>::create(
			factory, options, {config.executor.workerCount, config.executor.maxInFlight});
		if (!built) {
			return core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>::failure(
				built.status());
		}
		return core::Result<std::unique_ptr<executor::IPipelineExecutor<ResultType>>>::success(
			std::move(built).value());
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<
		executor::IPipelineExecutor<ResultType>>> createExecutor(
		std::unique_ptr<pipeline::IVisionPipeline<ResultType>> pipeline,
		const config::DeploymentConfig& config) {
		if (!pipeline) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"runtime factory requires a pipeline");
		}
		if (config.executor.performancePolicy == config::PerformancePolicy::TaskParallel) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"taskParallel requires a pipeline factory, not a single pipeline");
		}
		if (config.executor.queueCapacity == 0 ||
			config.executor.stageQueueCapacity == 0 ||
			(config.executor.taskTimeout &&
				(config.executor.taskTimeout->count() <= 0 ||
				 config.executor.taskTimeout->count() > 86400000))) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"executor queue capacities must be greater than zero");
		}

		executor::ExecutorOptions options;
		options.queueCapacity = config.executor.queueCapacity;
		options.stageQueueCapacity = config.executor.stageQueueCapacity;
		options.taskTimeout = config.executor.taskTimeout;
		options.queueFullPolicy = config.executor.queueFullPolicy ==
			config::QueueFullPolicy::Block
			? executor::QueueFullPolicy::Block
			: executor::QueueFullPolicy::Drop;

		using Executor = executor::IPipelineExecutor<ResultType>;
		if (config.executor.performancePolicy == config::PerformancePolicy::Serial) {
			return core::Result<std::unique_ptr<Executor>>::success(
				std::make_unique<executor::SerialPipelineExecutor<ResultType>>(
					std::move(pipeline), options));
		}

		auto* stagedPipeline = dynamic_cast<
			pipeline::IStagedVisionPipeline<ResultType>*>(pipeline.get());
		if (stagedPipeline == nullptr) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"pipeline parallel execution requires a staged pipeline");
		}
		static_cast<void>(pipeline.release());
		return core::Result<std::unique_ptr<Executor>>::success(
			std::make_unique<executor::ParallelPipelineExecutor<ResultType>>(
				std::unique_ptr<pipeline::IStagedVisionPipeline<ResultType>>(
					stagedPipeline), options));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<
		executor::IPipelineExecutor<ResultType>>> createBatchExecutor(
		std::unique_ptr<pipeline::IStagedVisionPipeline<ResultType>> pipeline,
		const config::DeploymentConfig& config,
		executor::BatchInferenceOptions batchOptions) {
			if (config.executor.performancePolicy == config::PerformancePolicy::TaskParallel) {
				return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
					"taskParallel cannot be combined with batch execution");
			}
			if (!pipeline) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"runtime factory requires a pipeline");
		}
		if (config.executor.queueCapacity == 0 ||
			config.executor.stageQueueCapacity == 0 ||
			(config.executor.taskTimeout &&
				(config.executor.taskTimeout->count() <= 0 ||
				 config.executor.taskTimeout->count() > 86400000))) {
			return executorFailure<ResultType>(core::StatusCode::InvalidArgument,
				"executor queue capacities must be greater than zero");
		}

		executor::ExecutorOptions options;
		options.queueCapacity = config.executor.queueCapacity;
		options.stageQueueCapacity = config.executor.stageQueueCapacity;
		options.taskTimeout = config.executor.taskTimeout;
		options.queueFullPolicy = config.executor.queueFullPolicy ==
			config::QueueFullPolicy::Block
			? executor::QueueFullPolicy::Block
			: executor::QueueFullPolicy::Drop;

		return core::Result<std::unique_ptr<
			executor::IPipelineExecutor<ResultType>>>::success(
			std::make_unique<executor::BatchPipelineExecutor<ResultType>>(
				std::move(pipeline), options, batchOptions));
	}

private:
	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<RuntimeSession<ResultType>>>
	runtimeFailure(core::StatusCode code, const char* message) {
		auto status = core::Status::error(code, message);
		logs::report(status);
		return core::Result<std::unique_ptr<RuntimeSession<ResultType>>>::failure(
			std::move(status));
	}

	template<typename ResultType>
	[[nodiscard]] static core::Result<std::unique_ptr<
		executor::IPipelineExecutor<ResultType>>> executorFailure(
		core::StatusCode code, const char* message) {
		auto status = core::Status::error(code, message);
		logs::report(status);
		return core::Result<std::unique_ptr<
			executor::IPipelineExecutor<ResultType>>>::failure(std::move(status));
	}
};

} // namespace visionRuntime::runtime