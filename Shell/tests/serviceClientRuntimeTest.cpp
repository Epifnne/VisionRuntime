#include "serviceClient.hpp"
#include "camera/fileSource.hpp"
#include "runtime/runtimeFactory.hpp"
#include "exports/exportContract.hpp"
#include "profile/profileLoader.hpp"
#ifdef VISION_BUSINESS_TEST_PROFILE
#include "exports/productEntry.hpp"
#endif
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <QCoreApplication>
#include <QImage>
#include <QJSEngine>
#include <QTemporaryDir>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <vector>

namespace {
using namespace visionRuntime;

class BusinessPipeline final : public pipeline::IVisionPipeline<vision::AnomalyResult> {
public:
	core::Result<vision::AnomalyResult> run(pipeline::PipelinePacket) override {
		return core::Result<vision::AnomalyResult>::success(
			{7.0F, 2.0F, vision::AnomalyDecision::Ng});
	}
};

TEST(ServiceClientRuntimeTest, StructuredMetadataAndOfflineDescriptionsUseTheSameTypedContract) {
	using namespace visionService::exports;
	struct DeviceCalls {
		int factories = 0;
		int enumerate = 0;
		int open = 0;
		int acquire = 0;
		int model = 0;
		int result = 0;
	} calls;
	struct Option { std::string label; std::string value; };
	struct Options { std::vector<Option> options; std::string error; };
	struct Selection {
		explicit Selection(DeviceCalls& device) { ++device.result; }
		Options devices;
		std::optional<Option> selected;
		std::optional<double> exposure;
	};
	StateSchema<Option> optionSchema;
	optionSchema.field("label", &Option::label).field("value", &Option::value);
	StateSchema<Options> optionsSchema;
	optionsSchema.array("options", &Options::options, optionSchema).field("error", &Options::error);
	StateSchema<Selection> selectionSchema;
	selectionSchema.object("devices", &Selection::devices, optionsSchema)
		.object("selected", &Selection::selected, optionSchema)
		.field("exposure", &Selection::exposure);
	ExportContract contract;
	const auto devices = contract.state({.name = "camera.devices"}, optionsSchema);
	const auto selection = contract.state({.name = "camera.selection"}, selectionSchema);
	const auto serial = contract.parameter<std::string>({.name = "camera.serial", .writable = true});
	const auto open = contract.command({.name = "camera.open"});
	const auto acquire = contract.command({.name = "camera.capture"});
	const auto model = contract.command({.name = "model.load"});
	QTemporaryDir fixture;
	ASSERT_TRUE(fixture.isValid());
	const auto root = std::filesystem::path(fixture.path().toStdString());
	std::ofstream(root / "image.ppm", std::ios::binary) << "P6\n1 1\n255\nabc";
	const auto path = root / "profile.json";
	std::ofstream(path) << nlohmann::json{
		{"schemaVersion", {{"major", 1}}}, {"id", "structured-test"},
		{"runtimeProduct", "structured-test"},
		{"sources", {{{"id", "files"}, {"type", "directory"}, {"directory", "."},
			{"extensions", {".ppm"}}}}}}.dump();
	const auto profile = visionService::profile::ProfileLoader::load(path);
	ASSERT_TRUE(profile);
	const auto describeApplication = [&](const auto& input) { return contract.describe(input); };
	auto described = describeApplication(profile.value());
	ASSERT_TRUE(described);
	EXPECT_EQ(calls.factories, 0);
	EXPECT_EQ(calls.enumerate, 0);
	EXPECT_EQ(calls.open, 0);
	EXPECT_EQ(calls.acquire, 0);
	EXPECT_EQ(calls.model, 0);
	EXPECT_EQ(calls.result, 0);
	std::string selectedSerial = "serial-A";
	std::shared_ptr<ExportedState<Options>> cameraState;
	visionShell::ServiceClient client(visionService::ProductApplicationFactory(
		[&](const auto& input) -> core::Result<visionService::ProductApplication> {
			++calls.factories;
			visionService::ProductApplication application;
			auto expected = describeApplication(input);
			if (!expected) return core::Result<visionService::ProductApplication>::failure(expected.status());
			application.expectedManifest = expected.value();
			const auto enumerate = [&] {
				++calls.enumerate;
				return Options{{{"Model (serial-A)", "serial-A"}}, ""};
			};
			auto state = devices.bind(application.exports, enumerate());
			if (!state) return core::Result<visionService::ProductApplication>::failure(state.status());
			cameraState = state.value();
			auto selected = selection.bind(application.exports, Selection{calls});
			if (!selected) return core::Result<visionService::ProductApplication>::failure(selected.status());
			auto bound = serial.bind(application.exports,
				[&] { return core::Result<std::string>::success(selectedSerial); },
				[&](const std::string& value) {
					selectedSerial = value;
					return core::Result<void>::success();
				});
			if (!bound) return core::Result<visionService::ProductApplication>::failure(bound.status());
			bound = open.bind(application.exports, [&] { ++calls.open; return core::Result<void>::success(); });
			if (!bound) return core::Result<visionService::ProductApplication>::failure(bound.status());
			bound = acquire.bind(application.exports, [&] { ++calls.acquire; return core::Result<void>::success(); });
			if (!bound) return core::Result<visionService::ProductApplication>::failure(bound.status());
			bound = model.bind(application.exports, [&] { ++calls.model; return core::Result<void>::success(); });
			if (!bound) return core::Result<visionService::ProductApplication>::failure(bound.status());
			auto source = camera::FileSource::create({
				.directory = input.sources.front().directory.directory, .extensions = {".ppm"}});
			if (!source) return core::Result<visionService::ProductApplication>::failure(source.status());
			auto runtime = runtime::RuntimeFactory::createRuntime<vision::AnomalyResult>(
				std::move(source).value(), std::make_unique<BusinessPipeline>(),
				config::DeploymentConfig{.executor = {
					.performancePolicy = config::PerformancePolicy::Serial}});
			if (!runtime) return core::Result<visionService::ProductApplication>::failure(runtime.status());
			application.session = visionService::session::adoptRuntime(std::move(runtime).value());
			return core::Result<visionService::ProductApplication>::success(std::move(application));
		}));
	ASSERT_TRUE(client.loadProfile(QString::fromStdString(path.string())));
	EXPECT_EQ(calls.factories, 1);
	EXPECT_EQ(calls.enumerate, 1);
	EXPECT_EQ(calls.result, 1);
	EXPECT_EQ(calls.open, 0);
	EXPECT_EQ(calls.acquire, 0);
	EXPECT_EQ(calls.model, 0);
	bool foundDevices = false, foundSelection = false;
	for (const auto& entry : client.states()) {
		const auto endpoint = entry.toMap();
		const auto fields = endpoint.value("fields").toMap();
		if (endpoint.value("name").toString() == "camera.devices") {
			foundDevices = true;
			const auto options = fields.value("options").toMap();
			EXPECT_EQ(options.value("valueType").toString(), "array");
			const auto item = options.value("items").toMap();
			EXPECT_EQ(item.value("valueType").toString(), "object");
			EXPECT_EQ(item.value("properties").toMap().value("value").toMap()
				.value("valueType").toString(), "text");
		}
		if (endpoint.value("name").toString() == "camera.selection") {
			foundSelection = true;
			EXPECT_EQ(fields.value("devices").toMap().value("valueType").toString(), "object");
			EXPECT_TRUE(fields.value("selected").toMap().value("nullable").toBool());
			EXPECT_TRUE(fields.value("exposure").toMap().value("nullable").toBool());
		}
	}
	EXPECT_TRUE(foundDevices);
	EXPECT_TRUE(foundSelection);
	const auto unavailable = nlohmann::json::parse(client.stateSnapshot("camera.selection").toStdString());
	EXPECT_TRUE(unavailable.at("selected").is_null());
	EXPECT_TRUE(unavailable.at("exposure").is_null());
	EXPECT_TRUE(client.writeParameter("camera.serial", QString("serial-B")));
	EXPECT_EQ(selectedSerial, "serial-B");
	EXPECT_FALSE(client.writeParameter("camera.serial", 1));
	ASSERT_TRUE(cameraState->set({{}, "enumeration failed"}));
	const auto failed = nlohmann::json::parse(client.stateSnapshot("camera.devices").toStdString());
	EXPECT_EQ(failed.at("options"), nlohmann::json::array());
	EXPECT_EQ(failed.at("error"), "enumeration failed");
	auto old = cameraState;
	ASSERT_TRUE(client.loadProfile(QString::fromStdString(path.string())));
	EXPECT_FALSE(old->set({{}, "old"}));
	EXPECT_EQ(nlohmann::json::parse(client.stateSnapshot("camera.devices").toStdString())
		.at("options")[0].at("value"), "serial-A");
}

TEST(ServiceClientRuntimeTest, ParameterTypesReadFailuresAndReloadNotificationsAreExplicit) {
	QTemporaryDir fixture;
	ASSERT_TRUE(fixture.isValid());
	const auto root = std::filesystem::path(fixture.path().toStdString());
	std::ofstream(root / "image.ppm", std::ios::binary) << "P6\n1 1\n255\nabc";
	const auto path = root / "profile.json";
	std::ofstream(path) << nlohmann::json{
		{"schemaVersion", {{"major", 1}, {"minor", 0}}}, {"id", "parameter-controls"},
		{"sources", {{{"id", "files"}, {"type", "directory"}, {"directory", "."},
			{"extensions", {".ppm"}}}}},
		{"model", {{"packagePath", "not-loaded"}, {"backendId", "custom"},
			{"device", "CPU"}, {"pluginDirectory", "not-loaded"}}}}.dump();
	visionService::endpoints::ParameterValue rotation = std::int64_t{90};
	bool failRead = false;
	std::size_t writes = 0;
	visionService::endpoints::EndpointRegistry* registry = nullptr;
	std::string payload = R"({"serial":"old"})";
	visionShell::ServiceClient client([&](const auto& profile, auto& endpoints) ->
		core::Result<std::unique_ptr<visionService::session::IInspectionSession>> {
		using namespace visionService::endpoints;
		using Session = std::unique_ptr<visionService::session::IInspectionSession>;
		registry = &endpoints;
		auto registered = endpoints.registerParameter({
			.descriptor = {.name = "rotation", .type = ParameterType::Integer, .writable = true},
			.read = [&] {
				return failRead ? core::Result<ParameterValue>::failure(
					core::Status::error(core::StatusCode::Internal, "camera offline")) :
					core::Result<ParameterValue>::success(rotation);
			},
			.write = [&](const ParameterValue& value) {
				++writes;
				rotation = value;
				return core::Result<void>::success();
			}});
		if (!registered) return core::Result<Session>::failure(registered.status());
		registered = endpoints.registerState({
			.name = "selection", .current = [&] { return StateSnapshot{0, payload}; }});
		if (!registered) return core::Result<Session>::failure(registered.status());
		auto source = camera::FileSource::create({
			.directory = profile.sources.front().directory.directory, .extensions = {".ppm"}});
		if (!source) return core::Result<Session>::failure(source.status());
		auto runtime = runtime::RuntimeFactory::createRuntime<vision::AnomalyResult>(
			std::move(source).value(), std::make_unique<BusinessPipeline>(),
			config::DeploymentConfig{.executor = {
				.performancePolicy = config::PerformancePolicy::Serial}});
		if (!runtime) return core::Result<Session>::failure(runtime.status());
		return core::Result<Session>::success(visionService::session::adoptRuntime(std::move(runtime).value()));
	});
	const auto profile = QString::fromStdString(path.string());
	ASSERT_TRUE(client.loadProfile(profile));
	ASSERT_TRUE(client.writeParameter("rotation", QVariant(180.0)));
	EXPECT_TRUE(std::holds_alternative<std::int64_t>(rotation));
	EXPECT_EQ(std::get<std::int64_t>(rotation), 180);
	QJSEngine script;
	QJSEngine::setObjectOwnership(&client, QJSEngine::CppOwnership);
	script.globalObject().setProperty("serviceClient", script.newQObject(&client));
	const auto scriptedWrite = script.evaluate("serviceClient.writeParameter('rotation', 270)");
	ASSERT_FALSE(scriptedWrite.isError());
	ASSERT_TRUE(scriptedWrite.toBool());
	ASSERT_TRUE(std::holds_alternative<std::int64_t>(rotation));
	EXPECT_EQ(std::get<std::int64_t>(rotation), 270);
	for (const auto& value : {QVariant("90"), QVariant(true), QVariant(90.5),
		QVariant(std::numeric_limits<double>::quiet_NaN()), QVariant(9007199254740992.0)}) {
		EXPECT_FALSE(client.writeParameter("rotation", value));
		EXPECT_FALSE(client.lastError().isEmpty());
	}
	EXPECT_EQ(writes, 2U);
	failRead = true;
	EXPECT_FALSE(client.readParameter("rotation").isValid());
	EXPECT_TRUE(client.lastError().contains("camera offline"));
	failRead = false;
	rotation = 90.0;
	EXPECT_FALSE(client.readParameter("rotation").isValid());
	EXPECT_TRUE(client.lastError().contains("Invalid parameter"));
	rotation = std::int64_t{90};
	EXPECT_FALSE(client.readParameter("missing").isValid());
	EXPECT_TRUE(client.lastError().contains("missing"));
	EXPECT_TRUE(client.stateSnapshot("missing").isEmpty());
	EXPECT_TRUE(client.lastError().contains("missing"));

	std::atomic_bool dispatched = false;
	auto observed = registry->subscribeState("selection", [&](const auto&) { dispatched = true; });
	ASSERT_TRUE(observed);
	ASSERT_TRUE(registry->publishState("selection"));
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (!dispatched && std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	ASSERT_TRUE(dispatched);
	std::vector<QString> notifications;
	QObject::connect(&client, &visionShell::ServiceClient::stateChanged, &client,
		[&](const auto& name, const auto& state) {
			if (name == "selection") notifications.push_back(state);
		});
	payload = R"({"serial":"new"})";
	ASSERT_TRUE(client.loadProfile(profile));
	QCoreApplication::processEvents();
	EXPECT_TRUE(notifications.empty());
	EXPECT_TRUE(client.stateSnapshot("selection").contains("new"));
	int changes = 0;
	QObject::connect(&client, &visionShell::ServiceClient::registryChanged, &client, [&] { ++changes; });
	EXPECT_FALSE(client.loadProfile(QString::fromStdString((root / "missing.json").string())));
	EXPECT_EQ(changes, 1);
	EXPECT_TRUE(client.parameters().isEmpty());
}

TEST(ServiceClientRuntimeTest, RecoveryRetainsBusinessCallbacksAndReconnectsGuiObservers) {
	QTemporaryDir fixture;
	ASSERT_TRUE(fixture.isValid());
	const auto root = std::filesystem::path(fixture.path().toStdString());
	for (int index = 0; index < 6; ++index) {
		std::ofstream image(root / (std::to_string(index) + ".ppm"), std::ios::binary);
		image << "P6\n1 1\n255\n";
		const char pixels[3] = {static_cast<char>(index), 0, 0};
		image.write(pixels, 3);
	}
	const auto profilePath = root / "profile.json";
	std::ofstream(profilePath) << nlohmann::json{
		{"schemaVersion", {{"major", 1}, {"minor", 0}}},
		{"id", "qt-business"},
		{"sources", {{{"id", "files"}, {"type", "directory"}, {"directory", "."},
			{"extensions", {".ppm"}}, {"frameIntervalMilliseconds", 10}}}},
		{"model", {{"packagePath", "not-loaded"}, {"backendId", "custom"},
			{"device", "CPU"}, {"pluginDirectory", "not-loaded"}}}}.dump();
	std::atomic_size_t factories{0}, business{0};
	std::atomic_uintptr_t sourcePixels{0};
	std::size_t frames = 0;
	QImage latestImage;
	visionShell::ServiceClient client([&](const auto& profile, auto&) ->
		core::Result<std::unique_ptr<visionService::session::IInspectionSession>> {
		using Session = std::unique_ptr<visionService::session::IInspectionSession>;
		++factories;
		auto source = camera::FileSource::create({
			.directory = profile.sources.front().directory.directory,
			.extensions = {".ppm"}, .frameInterval = std::chrono::milliseconds(10)});
		if (!source) {
			return core::Result<Session>::failure(source.status());
		}
		executor::FrameExecutionOptions<vision::AnomalyResult> execution;
		execution.completionCallback = [&](auto, const auto&) { ++business; };
		auto runtime = runtime::RuntimeFactory::createRuntime<vision::AnomalyResult>(
			std::move(source).value(), std::make_unique<BusinessPipeline>(),
			config::DeploymentConfig{.executor = {
				.performancePolicy = config::PerformancePolicy::Serial}}, std::move(execution));
		if (!runtime) {
			return core::Result<Session>::failure(runtime.status());
		}
		auto observed = runtime.value()->addObservers({
			.frame = [&](auto, const auto& frame) {
				sourcePixels = reinterpret_cast<std::uintptr_t>(frame.data());
			}});
		if (!observed) {
			return core::Result<Session>::failure(observed.status());
		}
		return core::Result<Session>::success(
			visionService::session::adoptRuntime(std::move(runtime).value()));
	});
	QObject::connect(&client, &visionShell::ServiceClient::frameReceived,
		&client, [&](auto id, const QImage& image) {
			EXPECT_EQ(id, 0U);
			EXPECT_FALSE(image.isNull());
			latestImage = image;
			++frames;
		});
	ASSERT_TRUE(client.loadProfile(QString::fromStdString(profilePath.string())));
	auto waitForRun = [&] {
		const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < limit) {
			QCoreApplication::processEvents();
			if (client.stateSnapshot("session.state").contains("\"idle\"") &&
				!latestImage.isNull() && latestImage.pixelColor(0, 0).red() == 5) {
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return false;
	};
	ASSERT_TRUE(client.invokeCommand("session.start"));
	ASSERT_TRUE(waitForRun());
	EXPECT_EQ(business, 6U);
	EXPECT_GT(frames, 0U);
	EXPECT_NE(reinterpret_cast<std::uintptr_t>(latestImage.constBits()), sourcePixels.load());
	const auto firstFrames = frames;
	ASSERT_TRUE(client.invokeCommand("session.recover"));
	EXPECT_EQ(factories, 2U);
	ASSERT_TRUE(client.invokeCommand("session.start"));
	ASSERT_TRUE(waitForRun());
	EXPECT_EQ(business, 12U);
	EXPECT_GT(frames, firstFrames);
}

#ifdef VISION_BUSINESS_TEST_PROFILE
TEST(ServiceClientRuntimeTest, DeclaredOpenCvFieldsParametersAndCommandsBindWithoutAnomalyResults) {
	visionShell::ServiceClient client(visionProduct::createApplication);
	ASSERT_TRUE(client.loadProfile(QString::fromUtf8(VISION_BUSINESS_TEST_PROFILE)));
	bool hasFields = false;
	for (const auto& endpoint : client.states()) {
		const auto descriptor = endpoint.toMap();
		if (descriptor.value("name").toString() == "measure.result") {
			const auto fields = descriptor.value("fields").toMap();
			hasFields = fields.contains("brightness") && fields.contains("accepted");
			EXPECT_EQ(fields.value("brightness").toMap().value("unit").toString(), "gray");
		}
	}
	ASSERT_TRUE(hasFields);
	ASSERT_TRUE(client.writeParameter("measure.minimumBrightness", 10.0));
	EXPECT_EQ(client.readParameter("measure.minimumBrightness").toDouble(), 10.0);
	std::vector<double> brightness;
	QObject::connect(&client, &visionShell::ServiceClient::stateChanged, &client,
		[&](const QString& name, const QString& payload) {
			if (name == "measure.result") {
				const auto result = nlohmann::json::parse(payload.toStdString());
				if (result["valid"] == true) {
					brightness.push_back(result["brightness"].get<double>());
					EXPECT_EQ(result["accepted"], true);
				}
			}
		});
	auto awaitResults = [&](std::size_t count) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (std::chrono::steady_clock::now() < deadline) {
			QCoreApplication::processEvents();
			if (brightness.size() == count &&
				client.stateSnapshot("session.state").contains("\"idle\"")) {
				return true;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return false;
	};
	ASSERT_TRUE(client.invokeCommand("session.start"));
	ASSERT_TRUE(awaitResults(2));
	EXPECT_EQ(brightness, (std::vector<double>{20.0, 200.0}));
	ASSERT_TRUE(client.invokeCommand("measure.reset"));
	const auto reset = nlohmann::json::parse(client.stateSnapshot("measure.result").toStdString());
	EXPECT_EQ(reset["valid"], false);
	ASSERT_TRUE(client.invokeCommand("session.recover"));
	ASSERT_TRUE(client.writeParameter("measure.minimumBrightness", 10.0));
	ASSERT_TRUE(client.invokeCommand("session.start"));
	ASSERT_TRUE(awaitResults(4));
	EXPECT_EQ(brightness, (std::vector<double>{20.0, 200.0, 20.0, 200.0}));
}
#endif
} // namespace

int main(int argc, char** argv) {
	QCoreApplication application(argc, argv);
	testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}
