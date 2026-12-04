#include <QtQuickTest/quicktest.h>
#include <QQmlContext>
#include <QQmlEngine>
#include <QVariant>
#include <QFile>
#include <QTemporaryDir>

#include "serviceClient.hpp"
#include "exports/businessExports.hpp"
#include "camera/fileSource.hpp"
#include "runtime/runtimeFactory.hpp"

namespace {
using namespace visionRuntime;

struct CameraOption {
	std::string label;
	std::string value;
};
struct CameraOptions {
	std::vector<CameraOption> options;
	std::string error;
};
visionService::exports::StateSchema<CameraOptions> cameraOptionsSchema() {
	visionService::exports::StateSchema<CameraOption> option;
	option.field("label", &CameraOption::label).field("value", &CameraOption::value);
	visionService::exports::StateSchema<CameraOptions> schema;
	schema.array("options", &CameraOptions::options, std::move(option))
		.field("error", &CameraOptions::error);
	return schema;
}
class CameraTestPipeline final : public pipeline::IVisionPipeline<vision::AnomalyResult> {
public:
	core::Result<vision::AnomalyResult> run(pipeline::PipelinePacket) override {
		return core::Result<vision::AnomalyResult>::success(vision::AnomalyResult{});
	}
};
} // namespace

class ControlClient final : public QObject {
	Q_OBJECT
	Q_PROPERTY(QVariantList parameters READ parameters NOTIFY registryChanged)
	Q_PROPERTY(QString lastError MEMBER lastError NOTIFY lastErrorChanged)
	Q_PROPERTY(bool failReads MEMBER failReads)
	Q_PROPERTY(bool failWrites MEMBER failWrites)
	Q_PROPERTY(QVariantList writes MEMBER writes)
	Q_PROPERTY(int commands MEMBER commands)
public:
	ControlClient() : cameraClient_(
		visionService::ProductApplicationFactory([this](const auto& profile) {
			visionService::ProductApplication application;
			auto state = application.exports.state(
				{.name = "camera.devices"}, cameraOptionsSchema(), inventory());
			if (!state) return core::Result<visionService::ProductApplication>::failure(state.status());
			cameraOptions_ = state.value();
			serial_ = "serial-A";
			application.exports.parameter<std::string>({.name = "camera.serial"},
				[this] { return core::Result<std::string>::success(serial_); },
				[this](const std::string& serial) {
					serial_ = serial;
					return core::Result<void>::success();
				});
			auto source = camera::FileSource::create({
				.directory = profile.sources.front().directory.directory, .extensions = {".ppm"}});
			if (!source) return core::Result<visionService::ProductApplication>::failure(source.status());
			auto runtime = runtime::RuntimeFactory::createRuntime<vision::AnomalyResult>(
				std::move(source).value(), std::make_unique<CameraTestPipeline>(),
				config::DeploymentConfig{.executor = {
					.performancePolicy = config::PerformancePolicy::Serial}});
			if (!runtime) return core::Result<visionService::ProductApplication>::failure(runtime.status());
			application.session = visionService::session::adoptRuntime(std::move(runtime).value());
			return core::Result<visionService::ProductApplication>::success(std::move(application));
		})) {
		connect(&cameraClient_, &visionShell::ServiceClient::stateChanged,
			this, &ControlClient::stateChanged);
		connect(&cameraClient_, &visionShell::ServiceClient::registryChanged,
			this, &ControlClient::registryChanged);
	}
	QString lastError;
	bool failReads = false;
	bool failWrites = false;
	QVariantList writes;
	int commands = 0;
	QVariantMap values;
	QVariantMap snapshots;

	QVariantList parameters() const {
		QVariantList result{
			QVariantMap{{"name", "rotation"}, {"type", "integer"}, {"writable", true}},
			QVariantMap{{"name", "exposure"}, {"type", "decimal"}, {"writable", true}},
			QVariantMap{{"name", "gain"}, {"type", "decimal"}, {"writable", true}},
			QVariantMap{{"name", "camera"}, {"type", "text"}, {"writable", true}},
			QVariantMap{{"name", "overlay"}, {"type", "flag"}, {"writable", true}}
		};
		result.append(cameraClient_.parameters());
		return result;
	}
	Q_INVOKABLE bool loadCameraProduct() {
		if (!cameraFixture_.isValid()) return false;
		QFile image(cameraFixture_.filePath("frame.ppm"));
		const QByteArray pixels("P6\n1 1\n255\nabc");
		if (!image.open(QIODevice::WriteOnly | QIODevice::Truncate) ||
			image.write(pixels) != pixels.size()) return false;
		image.close();
		const auto profilePath = cameraFixture_.filePath("profile.json");
		QFile file(profilePath);
		if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
		const auto document = nlohmann::json{
			{"schemaVersion", {{"major", 1}}}, {"id", "structured-controls"},
			{"runtimeProduct", "structured-controls"},
			{"sources", {{{"id", "files"}, {"type", "directory"}, {"directory", "."},
				{"extensions", {".ppm"}}}}}}.dump();
		if (file.write(QByteArray::fromStdString(document)) != static_cast<qint64>(document.size()))
			return false;
		file.close();
		return cameraClient_.loadProfile(profilePath);
	}
	Q_INVOKABLE bool publishCameraOptions(bool unavailable) {
		return cameraOptions_ && static_cast<bool>(
			cameraOptions_->set(unavailable ? CameraOptions{{}, "enumeration failed"} : inventory()));
	}
	Q_INVOKABLE void reset() {
		failReads = failWrites = false;
		lastError.clear();
		writes.clear();
		commands = 0;
		values = {{"rotation", 90}, {"exposure", 100.0}, {"gain", 2.0},
			{"camera", "serial-A"}, {"overlay", true}};
		snapshots = {
			{"devices", R"json({"options":[{"label":"Model (serial-A)","value":"serial-A"},{"label":"Model (serial-B)","value":"serial-B"}]})json"},
			{"selection", R"({"serial":"serial-A","revision":0})"},
			{"availability", R"({"canConfigure":true,"phase":"idle"})"}};
		emit registryChanged();
	}
	Q_INVOKABLE void setValue(const QString& name, const QVariant& value) {
		values.insert(name, value);
	}
	Q_INVOKABLE QVariant readParameter(const QString& name) {
		if (name == "camera.serial") return cameraClient_.readParameter(name);
		if (failReads || !values.contains(name)) {
			lastError = "read rejected";
			emit lastErrorChanged();
			return {};
		}
		return values.value(name);
	}
	Q_INVOKABLE bool writeParameter(const QString& name, const QVariant& value) {
		if (name == "camera.serial") {
			if (!cameraClient_.writeParameter(name, value)) return false;
			writes.append(QVariantMap{{"name", name}, {"value", value}});
			return true;
		}
		if (failWrites) {
			lastError = "write rejected";
			emit lastErrorChanged();
			return false;
		}
		writes.append(QVariantMap{{"name", name}, {"value", value}});
		values.insert(name, value);
		return true;
	}
	Q_INVOKABLE bool invokeCommand(const QString&) {
		++commands;
		return true;
	}
	Q_INVOKABLE QString stateSnapshot(const QString& name) {
		if (name == "camera.devices") return cameraClient_.stateSnapshot(name);
		if (!snapshots.contains(name)) {
			lastError = "State not found";
			emit lastErrorChanged();
			return {};
		}
		return snapshots.value(name).toString();
	}
	Q_INVOKABLE void setSnapshot(const QString& name, const QString& payload, bool notify = true) {
		snapshots.insert(name, payload);
		if (notify) emit stateChanged(name, payload);
	}
signals:
	void registryChanged();
	void lastErrorChanged();
	void stateChanged(const QString& name, const QString& payload);
private:
	static CameraOptions inventory() {
		return {{{"Model (serial-A)", "serial-A"}, {"Model (serial-B)", "serial-B"}}, ""};
	}
	QTemporaryDir cameraFixture_;
	std::string serial_;
	std::shared_ptr<visionService::exports::ExportedState<CameraOptions>> cameraOptions_;
	visionShell::ServiceClient cameraClient_;
};

class ControlSetup final : public QObject {
	Q_OBJECT
public slots:
	void qmlEngineAvailable(QQmlEngine* engine) {
		engine->rootContext()->setContextProperty("serviceClient", &client_);
	}
private:
	ControlClient client_;
};

QUICK_TEST_MAIN_WITH_SETUP(parameterControls, ControlSetup)

#include "parameterControlsTest.moc"
