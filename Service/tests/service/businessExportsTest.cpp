#include "exports/businessExports.hpp"
#include "exports/exportContract.hpp"
#include "manifest/manifestExporter.hpp"
#include "service/visionService.hpp"
#include "camera/fileSource.hpp"
#include "pipeline/openCvPipelineBuilder.hpp"
#include "runtime/runtimeFactory.hpp"
#include "memory/cpuAllocator.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <limits>

namespace {

using namespace visionRuntime;
using namespace visionService::exports;
namespace endpoints = visionService::endpoints;

struct Measurement {
	double width = 12.5;
	bool accepted = true;
	std::string part = "part-001";
};

StateSchema<Measurement> measurementSchema() {
	StateSchema<Measurement> schema;
	schema.field("width", &Measurement::width, "measured width", "mm")
		.field("accepted", &Measurement::accepted)
		.field("part", &Measurement::part);
	return schema;
}

struct CameraOption {
	std::string label;
	std::string value;
};

struct CameraOptions {
	std::vector<CameraOption> options;
	std::string error;
};

StateSchema<CameraOptions> cameraOptionsSchema() {
	StateSchema<CameraOption> option;
	option.field("label", &CameraOption::label).field("value", &CameraOption::value);
	StateSchema<CameraOptions> schema;
	schema.array("options", &CameraOptions::options, std::move(option))
		.field("error", &CameraOptions::error);
	return schema;
}

struct ViewResult {
	int cameraIndex = 0;
	int frameIndex = 0;
	std::string state = "NotEvaluated";
	std::string decision = "Undetermined";
	std::string reason;
	int regionCount = 0;
	std::optional<double> confidence;
};

struct DetectionResult {
	std::string item = "Stain";
	std::string execution = "NotEvaluated";
	std::string decision = "Undetermined";
	std::string reason;
	std::vector<ViewResult> views;
	std::vector<double> scores;
};

struct PartResult {
	std::string part = "Head";
	std::string execution = "NotEvaluated";
	std::string decision = "Undetermined";
	std::string reason;
	std::vector<DetectionResult> detections;
};

struct WorkpieceResult {
	std::string workpieceId = "batch-id";
	std::string execution = "NotEvaluated";
	std::string decision = "Undetermined";
	std::string reason = "No complete inspection is available";
	std::vector<PartResult> parts;
	std::optional<PartResult> incompletePart;
};

StateSchema<ViewResult> viewSchema() {
	StateSchema<ViewResult> schema;
	schema.field("cameraIndex", &ViewResult::cameraIndex)
		.field("frameIndex", &ViewResult::frameIndex)
		.field("state", &ViewResult::state)
		.field("decision", &ViewResult::decision)
		.field("reason", &ViewResult::reason)
		.field("regionCount", &ViewResult::regionCount)
		.field("confidence", &ViewResult::confidence);
	return schema;
}

StateSchema<PartResult> partSchema() {
	StateSchema<DetectionResult> detection;
	detection.field("item", &DetectionResult::item)
		.field("execution", &DetectionResult::execution)
		.field("decision", &DetectionResult::decision)
		.field("reason", &DetectionResult::reason)
		.array("views", &DetectionResult::views, viewSchema())
		.array("scores", &DetectionResult::scores);
	StateSchema<PartResult> part;
	part.field("part", &PartResult::part)
		.field("execution", &PartResult::execution)
		.field("decision", &PartResult::decision)
		.field("reason", &PartResult::reason)
		.array("detections", &PartResult::detections, std::move(detection));
	return part;
}

StateSchema<WorkpieceResult> workpieceSchema() {
	StateSchema<WorkpieceResult> schema;
	schema.field("workpieceId", &WorkpieceResult::workpieceId)
		.field("execution", &WorkpieceResult::execution)
		.field("decision", &WorkpieceResult::decision)
		.field("reason", &WorkpieceResult::reason)
		.array("parts", &WorkpieceResult::parts, partSchema())
		.object("incompletePart", &WorkpieceResult::incompletePart, partSchema());
	return schema;
}

TEST(BusinessExportsTest, NestedWorkpiecesAndNullsPublishImmutableValidatedSnapshots) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	BusinessExports exports;
	auto state = exports.state({.name = "workpiece.result"}, workpieceSchema(), WorkpieceResult{});
	ASSERT_TRUE(state);
	ASSERT_TRUE(exports.registerWith(registry));
	auto initial = registry.stateSnapshot("workpiece.result");
	ASSERT_TRUE(initial);
	EXPECT_TRUE(nlohmann::json::parse(initial->payload).at("incompletePart").is_null());
	std::vector<endpoints::StateSnapshot> notifications;
	ASSERT_TRUE(registry.subscribeState("workpiece.result",
		[&](const auto& snapshot) { notifications.push_back(snapshot); }));
	WorkpieceResult result;
	DetectionResult detection;
	detection.views.push_back({});
	detection.scores = {0.25, 0.5};
	PartResult part;
	part.detections.push_back(detection);
	result.parts.push_back(part);
	ASSERT_TRUE(state.value()->set(result));
	result.parts.front().detections.front().views.front().confidence = 0.75;
	result.incompletePart = part;
	result.workpieceId = "next-batch";
	ASSERT_TRUE(state.value()->set(result));
	dispatcher.drain();
	ASSERT_EQ(notifications.size(), 2U);
	const auto first = nlohmann::json::parse(notifications.front().payload);
	EXPECT_EQ(first.at("workpieceId"), "batch-id");
	EXPECT_TRUE(first.at("parts")[0].at("detections")[0].at("views")[0].at("confidence").is_null());
	EXPECT_TRUE(first.at("incompletePart").is_null());
	const auto last = nlohmann::json::parse(notifications.back().payload);
	EXPECT_EQ(last.at("parts")[0].at("detections")[0].at("scores"), (nlohmann::json{0.25, 0.5}));
	EXPECT_EQ(last.at("parts")[0].at("detections")[0].at("views")[0].at("confidence"), 0.75);
	EXPECT_TRUE(last.at("incompletePart").is_object());
	const auto before = registry.stateSnapshot("workpiece.result").value();
	result.parts[0].detections[0].views[0].confidence = std::numeric_limits<double>::infinity();
	auto invalid = state.value()->set(result);
	ASSERT_FALSE(invalid);
	EXPECT_NE(invalid.status().toString().find(
		"workpiece.result.parts[0].detections[0].views[0].confidence"), std::string::npos);
	result.parts[0].detections[0].views[0].confidence.reset();
	result.parts[0].detections[0].scores[1] = std::numeric_limits<double>::quiet_NaN();
	EXPECT_FALSE(state.value()->set(result));
	auto wrong = last;
	wrong["parts"][0]["detections"][0]["views"][0]["cameraIndex"] = "0";
	EXPECT_FALSE(registry.publishState("workpiece.result", {0, wrong.dump()}));
	wrong = last;
	wrong["parts"][0]["detections"][0]["views"][0].erase("confidence");
	EXPECT_FALSE(registry.publishState("workpiece.result", {0, wrong.dump()}));
	dispatcher.drain();
	EXPECT_EQ(notifications.size(), 2U);
	EXPECT_EQ(state.value()->snapshot().payload, before.payload);
	EXPECT_EQ(registry.stateSnapshot("workpiece.result")->payload, before.payload);
	EXPECT_EQ(registry.stateSnapshot("workpiece.result")->version, before.version);
	EXPECT_EQ(nlohmann::json::parse(notifications.front().payload), first);
}

TEST(BusinessExportsTest, EmptyArraysAndNullObjectsDoNotHideInvalidChildDeclarations) {
	visionService::profile::ProductProfile profile;
	profile.runtimeProduct = "structured-test";
	StateSchema<PartResult> duplicate;
	duplicate.field("part", &PartResult::part).field("part", &PartResult::part);
	StateSchema<PartResult> emptyName;
	emptyName.field("", &PartResult::part);
	for (const auto& child : {duplicate, emptyName, StateSchema<PartResult>{}}) {
		StateSchema<WorkpieceResult> array;
		array.array("parts", &WorkpieceResult::parts, child);
		StateSchema<WorkpieceResult> optional;
		optional.object("incompletePart", &WorkpieceResult::incompletePart, child);
		for (const auto& schema : {array, optional}) {
			BusinessExports bindings;
			EXPECT_FALSE(bindings.state({.name = "workpiece"}, schema, WorkpieceResult{}));
			ExportContract contract;
			static_cast<void>(contract.state({.name = "workpiece"}, schema));
			EXPECT_FALSE(contract.describe(profile));
		}
	}
}

TEST(BusinessExportsTest, FailedNotificationAdmissionPreservesBothStateSnapshots) {
	endpoints::EndpointDispatcher dispatcher(0);
	endpoints::EndpointRegistry registry(dispatcher);
	BusinessExports exports;
	auto state = exports.state({.name = "workpiece"}, workpieceSchema(), WorkpieceResult{});
	ASSERT_TRUE(state);
	ASSERT_TRUE(exports.registerWith(registry));
	std::atomic_size_t notifications{0};
	ASSERT_TRUE(registry.subscribeState("workpiece", [&](const auto&) { ++notifications; }));
	const auto before = registry.stateSnapshot("workpiece").value();
	WorkpieceResult next;
	next.workpieceId = "rejected";
	auto set = state.value()->set(next);
	ASSERT_FALSE(set);
	EXPECT_EQ(set.status().code(), core::StatusCode::QueueFull);
	EXPECT_EQ(state.value()->snapshot().payload, before.payload);
	EXPECT_EQ(registry.stateSnapshot("workpiece")->payload, before.payload);
	EXPECT_EQ(registry.stateSnapshot("workpiece")->version, before.version);
	dispatcher.drain();
	EXPECT_EQ(notifications, 0U);
}

TEST(BusinessExportsTest, NullableScalarFieldsAreExplicitNullInsteadOfDefaultValues) {
	struct OptionalScalars {
		std::optional<std::int64_t> count;
		std::optional<bool> accepted;
		std::optional<std::string> reason;
	};
	StateSchema<OptionalScalars> schema;
	schema.field("count", &OptionalScalars::count)
		.field("accepted", &OptionalScalars::accepted)
		.field("reason", &OptionalScalars::reason);
	BusinessExports exports;
	auto state = exports.state({.name = "optional"}, schema, OptionalScalars{});
	ASSERT_TRUE(state);
	EXPECT_EQ(nlohmann::json::parse(state.value()->snapshot().payload),
		(nlohmann::json{{"count", nullptr}, {"accepted", nullptr}, {"reason", nullptr}}));
	ASSERT_TRUE(state.value()->set({0, false, ""}));
	EXPECT_EQ(nlohmann::json::parse(state.value()->snapshot().payload),
		(nlohmann::json{{"count", 0}, {"accepted", false}, {"reason", ""}}));
	ASSERT_TRUE(state.value()->set({}));
	EXPECT_TRUE(nlohmann::json::parse(state.value()->snapshot().payload).at("accepted").is_null());
}

TEST(BusinessExportsTest, RecursiveManifestDeclarationsAreValidatedBeforeContractComparison) {
	visionService::profile::ProductProfile profile;
	profile.runtimeProduct = "structured-test";
	ExportContract contract;
	static_cast<void>(contract.state({.name = "workpiece"}, workpieceSchema()));
	auto described = contract.describe(profile);
	ASSERT_TRUE(described);
	const auto document = nlohmann::json::parse(described.value());
	const auto endpoint = std::ranges::find_if(document.at("endpoints"),
		[](const auto& entry) { return entry.at("name") == "workpiece"; });
	ASSERT_NE(endpoint, document.at("endpoints").end());
	const auto& fields = endpoint->at("fields");
	EXPECT_EQ(fields.at("parts").at("valueType"), "array");
	EXPECT_EQ(fields.at("parts").at("items").at("valueType"), "object");
	EXPECT_EQ(fields.at("incompletePart").at("nullable"), true);
	EXPECT_EQ(fields.at("parts").at("items").at("properties").at("detections")
		.at("items").at("properties").at("views").at("items").at("properties")
		.at("confidence").at("nullable"), true);
	EXPECT_TRUE(validateExportContract(described.value(), described.value()));
	auto mismatch = document;
	for (auto& entry : mismatch["endpoints"]) {
		if (entry.at("name") == "workpiece") {
			entry["fields"]["parts"]["items"]["properties"]["part"]["valueType"] = "integer";
		}
	}
	auto checked = validateExportContract(described.value(), mismatch.dump());
	ASSERT_FALSE(checked);
	EXPECT_EQ(checked.status().code(), core::StatusCode::InvalidState);
	for (auto& entry : mismatch["endpoints"]) {
		if (entry.at("name") == "workpiece") entry["fields"]["parts"].erase("items");
	}
	checked = validateExportContract(mismatch.dump(), mismatch.dump());
	ASSERT_FALSE(checked);
	EXPECT_EQ(checked.status().code(), core::StatusCode::InvalidArgument);
}

TEST(BusinessExportsTest, MetricsPreserveOptionalWorkpieceCaptureIdentity) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	ASSERT_TRUE(registry.registerState({.name = "inspection.result",
		.current = [] { return endpoints::StateSnapshot{}; }}));
	visionService::session::SessionController controller;
	visionService::metrics::MetricsAggregator metrics(registry, controller);
	pipeline::FrameIdentity identity{.executionId = 5, .sourceId = 2,
		.metadata = {.sequenceNumber = 9, .capture = vision::CaptureIdentity{10, 11, 12, 2}}};
	metrics.observeOutcome(executor::FrameOutcome::Completed, identity, 4, core::Status::ok());
	const auto payload = nlohmann::json::parse(metrics.resultPayload());
	EXPECT_EQ(payload.at("workpieceId"), 10);
	EXPECT_EQ(payload.at("inspectionId"), 11);
	EXPECT_EQ(payload.at("captureId"), 12);
	EXPECT_EQ(payload.at("viewId"), 2);
	EXPECT_EQ(payload.at("executionId"), 5);
	EXPECT_EQ(payload.at("sequenceNumber"), 9);
	identity.metadata.capture.reset();
	metrics.observeOutcome(executor::FrameOutcome::Completed, identity, 4, core::Status::ok());
	EXPECT_FALSE(nlohmann::json::parse(metrics.resultPayload()).contains("workpieceId"));
}

TEST(BusinessExportsTest, DeclarationRegistersBindingsAndTheSameFieldSchema) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	BusinessExports exports;
	auto state = exports.state({.name = "measure.result"}, measurementSchema(), Measurement{});
	ASSERT_TRUE(state);
	std::atomic<double> tolerance{0.5};
	exports.parameter({
		.descriptor = {.name = "measure.tolerance", .type = endpoints::ParameterType::Decimal,
			.writable = true, .minimum = 0.0, .maximum = 5.0},
		.read = [&] { return core::Result<endpoints::ParameterValue>::success(tolerance.load()); },
		.write = [&](const auto& value) {
			tolerance = std::get<double>(value);
			return core::Result<void>::success();
		}});
	exports.command({.name = "measure.reset",
		.invoke = [state = state.value()] { return state->set(Measurement{}); }});
	ASSERT_TRUE(exports.registerWith(registry));
	EXPECT_FALSE(exports.registerWith(registry));
	const auto manifest = nlohmann::json::parse(visionService::manifest::exportManifest(registry));
	EXPECT_EQ(manifest["schemaVersion"]["minor"], 2);
	for (const auto& endpoint : manifest["endpoints"]) {
		if (endpoint["name"] == "measure.result") {
			EXPECT_EQ(endpoint["fields"]["width"]["valueType"], "decimal");
			EXPECT_EQ(endpoint["fields"]["width"]["unit"], "mm");
			EXPECT_EQ(endpoint["fields"]["accepted"]["valueType"], "flag");
			EXPECT_EQ(endpoint["fields"]["part"]["valueType"], "text");
		}
	}
	std::vector<std::string> published;
	auto subscribed = registry.subscribeState("measure.result", [&](const auto& snapshot) {
		published.push_back(snapshot.payload);
	});
	ASSERT_TRUE(subscribed);
	ASSERT_TRUE(state.value()->set({20, false, "part-002"}));
	ASSERT_TRUE(registry.invokeCommand("measure.reset"));
	dispatcher.drain();
	ASSERT_EQ(published.size(), 2U);
	EXPECT_EQ(nlohmann::json::parse(published.front())["part"], "part-002");
	EXPECT_EQ(nlohmann::json::parse(published.back())["width"], 12.5);
	ASSERT_TRUE(registry.writeParameter("measure.tolerance", 2.0));
	EXPECT_EQ(tolerance, 2.0);
	EXPECT_FALSE(registry.writeParameter("measure.tolerance", 8.0));
	EXPECT_FALSE(registry.writeParameter("measure.tolerance", true));
	EXPECT_FALSE(registry.writeParameter("measure.tolerance",
		std::numeric_limits<double>::quiet_NaN()));
	EXPECT_EQ(tolerance, 2.0);
}

TEST(BusinessExportsTest, InvalidSchemasAndPayloadsFailWithoutReplacingTheLastValue) {
	BusinessExports exports;
	StateSchema<Measurement> duplicate;
	duplicate.field("width", &Measurement::width).field("width", &Measurement::width);
	EXPECT_FALSE(exports.state({.name = "bad"}, std::move(duplicate), Measurement{}));
	auto state = exports.state({.name = "good"}, measurementSchema(), Measurement{});
	ASSERT_TRUE(state);
	const auto before = state.value()->snapshot().payload;
	EXPECT_FALSE(state.value()->set({std::numeric_limits<double>::infinity(), true, "bad"}));
	EXPECT_FALSE(state.value()->set({1, true, std::string(1, static_cast<char>(0xff))}));
	EXPECT_EQ(state.value()->snapshot().payload, before);
}

TEST(BusinessExportsTest, RegistrationFailureRollsBackOnlyItsOwnEndpoints) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	ASSERT_TRUE(registry.registerCommand({.name = "existing",
		.invoke = [] { return core::Result<void>::success(); }}));
	BusinessExports exports;
	exports.command({.name = "new", .invoke = [] { return core::Result<void>::success(); }})
		.command({.name = "existing", .invoke = [] { return core::Result<void>::success(); }});
	EXPECT_FALSE(exports.registerWith(registry));
	EXPECT_TRUE(registry.contains("existing"));
	EXPECT_FALSE(registry.contains("new"));
}

TEST(BusinessExportsTest, TypedParametersDeriveMetadataAndPropagateBusinessErrors) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	BusinessExports exports;
	exports.parameter<std::int64_t>({.name = "count"},
		[] { return core::Result<std::int64_t>::success(42); });
	exports.parameter<bool>({.name = "enabled"},
		[] { return core::Result<bool>::success(false); },
		[](const bool&) { return core::Result<void>::failure(core::Status::error(
			core::StatusCode::InvalidState, "machine is running")); });
	ASSERT_TRUE(exports.registerWith(registry));
	EXPECT_FALSE(registry.writeParameter("count", std::int64_t{1}));
	auto written = registry.writeParameter("enabled", true);
	ASSERT_FALSE(written);
	EXPECT_EQ(written.status().code(), core::StatusCode::InvalidState);
	EXPECT_EQ(std::get<std::int64_t>(registry.readParameter("count").value()), 42);
	const auto descriptors = registry.parameters();
	for (const auto& parameter : descriptors) {
		if (parameter.name == "count") {
			EXPECT_EQ(parameter.type, endpoints::ParameterType::Integer);
			EXPECT_FALSE(parameter.writable);
		}
	}
}

TEST(BusinessExportsTest, ExportedStreamsPublishFramesAndDisconnectWithTheProduct) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	BusinessExports exports;
	auto stream = exports.stream({.name = "processed.side", .sourceId = 3});
	auto buffer = memory::CpuAllocator{}.allocate(4);
	ASSERT_TRUE(buffer);
	auto frame = visionRuntime::vision::Frame::create(
		std::move(buffer).value(), 2, 2, visionRuntime::vision::PixelFormat::Gray8);
	ASSERT_TRUE(frame);
	ASSERT_TRUE(exports.registerWith(registry));
	std::atomic_size_t delivered{0};
	auto subscribed = registry.subscribeStream("processed.side", [&](auto source, const auto& image) {
		EXPECT_EQ(source, 3U);
		EXPECT_EQ(image.width(), 2U);
		++delivered;
	});
	ASSERT_TRUE(subscribed);
	ASSERT_TRUE(stream->publish(std::move(frame).value()));
	dispatcher.drain();
	EXPECT_EQ(delivered, 1U);
	exports.disconnect();
	EXPECT_FALSE(stream->publish({}));
}

TEST(BusinessExportsTest, OldStateCannotPublishIntoARecoveredRegistry) {
	endpoints::EndpointDispatcher dispatcher;
	endpoints::EndpointRegistry registry(dispatcher);
	std::shared_ptr<ExportedState<Measurement>> oldState;
	{
		BusinessExports exports;
		auto state = exports.state({.name = "measure.result"}, measurementSchema(), Measurement{});
		ASSERT_TRUE(state);
		oldState = state.value();
		ASSERT_TRUE(exports.registerWith(registry));
	}
	registry.clear();
	BusinessExports replacement;
	auto current = replacement.state({.name = "measure.result"}, measurementSchema(), Measurement{});
	ASSERT_TRUE(current);
	ASSERT_TRUE(replacement.registerWith(registry));
	EXPECT_FALSE(oldState->set({99, false, "old"}));
	EXPECT_EQ(nlohmann::json::parse(current.value()->snapshot().payload)["width"], 12.5);
}

TEST(BusinessExportsTest, PureContractDescribesFieldsWithoutConstructingAResultOrCallingHandlers) {
	struct DeviceCalls {
		int initializeResult = 0;
	} calls;
	struct NonDefaultResult {
		explicit NonDefaultResult(double value, DeviceCalls& calls) : width(value) {
			++calls.initializeResult;
		}
		double width;
		std::optional<PartResult> part;
	};
	ExportContract contract;
	StateSchema<NonDefaultResult> schema;
	schema.field("width", &NonDefaultResult::width, "width", "mm")
		.object("part", &NonDefaultResult::part, partSchema());
	const auto state = contract.state({.name = "measurement"}, std::move(schema));
	static_cast<void>(contract.state({.name = "camera.devices"}, cameraOptionsSchema()));
	const auto parameter = contract.parameter<double>({.name = "threshold", .writable = true});
	visionService::profile::ProductProfile profile;
	profile.runtimeProduct = "offline-test";
	profile.sources.push_back({.id = "unavailable-camera", .type = "camera"});
	const auto describeApplication = [&](const auto& input) { return contract.describe(input); };
	auto description = describeApplication(profile);
	ASSERT_TRUE(description);
	const auto document = nlohmann::json::parse(description.value());
	EXPECT_EQ(document["runtimeProduct"], "offline-test");
	EXPECT_NE(description->find("\"width\""), std::string::npos);
	EXPECT_EQ(calls.initializeResult, 0);
	BusinessExports bindings;
	EXPECT_FALSE(parameter.bind(bindings, [] { return core::Result<double>::success(1.0); }));
	EXPECT_TRUE(state.bind(bindings, NonDefaultResult{42, calls}));
	EXPECT_EQ(calls.initializeResult, 1);
	EXPECT_FALSE(validateExportContract(description.value(), R"({"endpoints":[]})"));
}

TEST(BusinessExportsTest, OfflineContractRejectsDuplicateNamesAndInvalidSchemas) {
	visionService::profile::ProductProfile profile;
	profile.runtimeProduct = "offline-test";
	ExportContract duplicate;
	static_cast<void>(duplicate.command({.name = "session.start"}));
	EXPECT_FALSE(duplicate.describe(profile));
	ExportContract invalid;
	StateSchema<Measurement> fields;
	fields.field("width", &Measurement::width).field("width", &Measurement::width);
	static_cast<void>(invalid.state({.name = "measurement"}, std::move(fields)));
	EXPECT_FALSE(invalid.describe(profile));
}

class MeasureAlgorithm final : public pipeline::IOpenCvAlgorithm<Measurement> {
public:
	core::Result<Measurement> process(const pipeline::PipelinePacket&) override {
		return core::Result<Measurement>::success(Measurement{25, false, "opencv-part"});
	}
};

class BusinessProductFixture : public testing::Test {
protected:
	void SetUp() override {
		root = std::filesystem::temp_directory_path() /
			("business-exports-" + std::to_string(
				std::chrono::steady_clock::now().time_since_epoch().count()));
		std::filesystem::create_directories(root);
		std::ofstream(root / "frame.pgm") << "P2\n1 1\n255\n200\n";
		document = {{"schemaVersion", {{"major", 1}}}, {"id", "business-test"},
			{"runtimeProduct", "business-test"},
			{"sources", {{{"id", "side"}, {"type", "directory"},
				{"directory", "."}, {"extensions", {".pgm"}}, {"loop", false}}}},
			{"endpoints", {{{"name", "measure.result"}}, {{"name", "session.start"}}}}};
		std::ofstream(root / "profile.json") << document.dump();
	}
	void TearDown() override {
		std::error_code error;
		std::filesystem::remove_all(root, error);
	}
	core::Result<visionService::ProductApplication> create(
		const visionService::profile::ProductProfile& profile) {
		visionService::ProductApplication application;
		auto state = application.exports.state(
			{.name = "measure.result"}, measurementSchema(), Measurement{});
		if (!state) {
			return core::Result<visionService::ProductApplication>::failure(state.status());
		}
		lastState = state.value();
		auto cameraOptions = application.exports.state(
			{.name = "camera.devices"}, cameraOptionsSchema(),
			CameraOptions{{{"Model (serial-A)", "serial-A"}}, ""});
		if (!cameraOptions) {
			return core::Result<visionService::ProductApplication>::failure(cameraOptions.status());
		}
		lastCameraOptions = cameraOptions.value();
		auto source = camera::FileSource::create({
			.directory = profile.sources.front().directory.directory, .extensions = {".pgm"}});
		if (!source) {
			return core::Result<visionService::ProductApplication>::failure(source.status());
		}
		pipeline::OpenCvPipelineBuilder<Measurement> builder;
		auto pipeline = builder.setAlgorithm(std::make_unique<MeasureAlgorithm>()).build();
		if (!pipeline) {
			return core::Result<visionService::ProductApplication>::failure(pipeline.status());
		}
		executor::FrameExecutionOptions<Measurement> options;
		options.resultObserver = [state = state.value()](auto, const auto&, auto, const auto& result) {
			ASSERT_TRUE(result);
			EXPECT_TRUE(state->set(result.value()));
		};
		auto runtime = runtime::RuntimeFactory::createRuntime<Measurement>(
			std::move(source).value(),
			std::make_unique<pipeline::OpenCvPipeline<Measurement>>(std::move(pipeline).value()),
			config::DeploymentConfig{.executor = {
				.performancePolicy = config::PerformancePolicy::Serial}}, std::move(options));
		if (!runtime) {
			return core::Result<visionService::ProductApplication>::failure(runtime.status());
		}
		application.session = visionService::session::adoptProductRuntime<Measurement>(
			std::move(runtime).value());
		return core::Result<visionService::ProductApplication>::success(std::move(application));
	}
	std::filesystem::path root;
	nlohmann::json document;
	std::shared_ptr<ExportedState<Measurement>> lastState;
	std::shared_ptr<ExportedState<CameraOptions>> lastCameraOptions;
};

TEST_F(BusinessProductFixture, StructuredCameraOptionsBindThroughProductApplicationAndDisconnectOnReload) {
	visionService::VisionService service([this](const auto& profile) { return create(profile); });
	ASSERT_TRUE(service.loadProfile(root / "profile.json"));
	auto snapshot = service.endpoints().stateSnapshot("camera.devices");
	ASSERT_TRUE(snapshot);
	const auto initial = nlohmann::json::parse(snapshot->payload);
	EXPECT_EQ(initial.at("options")[0].at("value"), "serial-A");
	EXPECT_TRUE(initial.at("error").is_string());
	auto old = lastCameraOptions;
	ASSERT_TRUE(lastCameraOptions->set({{}, "enumeration failed"}));
	snapshot = service.endpoints().stateSnapshot("camera.devices");
	ASSERT_TRUE(snapshot);
	EXPECT_EQ(nlohmann::json::parse(snapshot->payload),
		(nlohmann::json{{"options", nlohmann::json::array()}, {"error", "enumeration failed"}}));
	ASSERT_TRUE(service.endpoints().invokeCommand("session.recover"));
	EXPECT_FALSE(old->set({{{"Old", "old-serial"}}, ""}));
	EXPECT_EQ(nlohmann::json::parse(service.endpoints().stateSnapshot("camera.devices")->payload),
		initial);
}

TEST_F(BusinessProductFixture, RuntimeRejectsIncompatibleOrInvalidNestedCameraDeclarations) {
	for (const bool invalidDeclaration : {false, true}) {
		visionService::VisionService service([&, this](const auto& profile) {
			auto application = create(profile);
			if (!application) return application;
			ExportContract contract;
			static_cast<void>(contract.state({.name = "measure.result"}, measurementSchema()));
			static_cast<void>(contract.state({.name = "camera.devices"}, cameraOptionsSchema()));
			auto described = contract.describe(profile);
			if (!described) {
				return core::Result<visionService::ProductApplication>::failure(described.status());
			}
			auto expected = nlohmann::json::parse(described.value());
			for (auto& endpoint : expected["endpoints"]) {
				if (endpoint["name"] == "camera.devices") {
					auto& options = endpoint["fields"]["options"];
					if (invalidDeclaration) options.erase("items");
					else options["items"]["properties"]["value"]["valueType"] = "integer";
				}
			}
			application->expectedManifest = expected.dump();
			return application;
		});
		auto loaded = service.loadProfile(root / "profile.json");
		ASSERT_FALSE(loaded);
		EXPECT_EQ(loaded.status().code(), invalidDeclaration ?
			core::StatusCode::InvalidArgument : core::StatusCode::InvalidState);
		EXPECT_TRUE(service.endpoints().endpointNames().empty());
		EXPECT_FALSE(lastCameraOptions->set({{}, "stale"}));
	}
}

TEST_F(BusinessProductFixture, CustomOpenCvResultsWorkWithoutAModelAndSurviveRecovery) {
	visionService::VisionService service([this](const auto& profile) { return create(profile); });
	ASSERT_TRUE(service.loadProfile(root / "profile.json"));
	ASSERT_TRUE(service.endpoints().contains("measure.result"));
	std::atomic_size_t deliveries{0};
	auto subscribed = service.endpoints().subscribeState("measure.result", [&](const auto& snapshot) {
		EXPECT_EQ(nlohmann::json::parse(snapshot.payload)["part"], "opencv-part");
		++deliveries;
	});
	ASSERT_TRUE(subscribed);
	ASSERT_TRUE(service.endpoints().invokeCommand("session.start"));
	service.sessionController().waitForIdle();
	auto oldState = lastState;
	ASSERT_TRUE(service.endpoints().invokeCommand("session.recover"));
	EXPECT_FALSE(oldState->set(Measurement{}));
	ASSERT_TRUE(service.endpoints().invokeCommand("session.start"));
	service.sessionController().waitForIdle();
	auto snapshot = service.endpoints().stateSnapshot("measure.result");
	ASSERT_TRUE(snapshot);
	EXPECT_EQ(nlohmann::json::parse(snapshot->payload)["width"], 25);
	EXPECT_EQ(service.sessionController().counters().completed, 1U);
	auto outcome = service.endpoints().stateSnapshot("inspection.result");
	ASSERT_TRUE(outcome);
	EXPECT_EQ(nlohmann::json::parse(outcome->payload)["valid"], true);
	service.shutdown();
	EXPECT_EQ(deliveries, 1U);
}

TEST_F(BusinessProductFixture, FailedApplicationBindingLeavesNoStaleExports) {
	visionService::VisionService service([](const auto&) {
		visionService::ProductApplication application;
		application.exports.command({.name = "business.command",
			.invoke = [] { return core::Result<void>::success(); }});
		return core::Result<visionService::ProductApplication>::success(std::move(application));
	});
	EXPECT_FALSE(service.loadProfile(root / "profile.json"));
	EXPECT_TRUE(service.endpoints().endpointNames().empty());
}

TEST(BusinessExportsTest, ContractRejectsAnotherRuntimeProduct) {
	const std::string contract = R"({"runtimeProduct":"inspection","endpoints":[]})";
	EXPECT_TRUE(visionService::exports::validateExportContract(contract, contract));
	EXPECT_FALSE(visionService::exports::validateExportContract(
		contract, R"({"runtimeProduct":"another-product","endpoints":[]})"));
	EXPECT_FALSE(visionService::exports::validateExportContract(
		contract, R"({"endpoints":[]})"));
}

TEST_F(BusinessProductFixture, RuntimeCannotStartWithBindingsDifferentFromTheDeclaration) {
	visionService::VisionService service([this](const auto& profile) {
		auto application = create(profile);
		if (application) {
			application->expectedManifest = R"({"endpoints":[]})";
		}
		return application;
	});
	auto loaded = service.loadProfile(root / "profile.json");
	ASSERT_FALSE(loaded);
	EXPECT_EQ(loaded.status().code(), core::StatusCode::InvalidState);
	EXPECT_TRUE(service.endpoints().endpointNames().empty());
}

} // namespace
