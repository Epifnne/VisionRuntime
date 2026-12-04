#include "serviceClient.hpp"

#include "service/visionService.hpp"
#include "endpoints/endpointRegistry.hpp"
#include "endpoints/endpointTypes.hpp"
#include "vision/frame.hpp"
#include "vision/frameSpec.hpp"

#include <QImage>
#include <QDebug>
#include <QMutex>
#include <QFileInfo>
#include <QUrl>
#include <QMetaObject>
#include <variant>
#include <algorithm>
#include <cmath>
#include <limits>

namespace visionShell {

namespace {

QVariantMap stateFieldMetadata(const visionService::endpoints::StateField& field) {
	using namespace visionService::endpoints;
	QVariantMap metadata{
		{"valueType", QString::fromStdString(std::string(stateValueTypeName(field)))},
		{"description", QString::fromStdString(field.description)},
		{"unit", QString::fromStdString(field.unit)}};
	if (field.nullable) metadata["nullable"] = true;
	if (field.kind == StateValueKind::Object) {
		QVariantMap properties;
		for (const auto& child : field.properties) {
			properties.insert(QString::fromStdString(child.name), stateFieldMetadata(child));
		}
		metadata["properties"] = std::move(properties);
	} else if (field.kind == StateValueKind::Array) {
		metadata["items"] = stateFieldMetadata(field.items.at(0));
	}
	return metadata;
}

// GUI snapshots must not retain camera SDK buffer leases across recovery.
[[nodiscard]] QImage copyPixels(
	const visionRuntime::vision::Frame& frame, QImage::Format format) {
	return QImage(static_cast<const uchar*>(frame.data()),
		static_cast<int>(frame.width()), static_cast<int>(frame.height()),
		static_cast<int>(frame.rowStride()), format).copy();
}

QImage convertFrame(const visionRuntime::vision::Frame& frame) {
	using namespace visionRuntime::vision;
	const auto width = static_cast<int>(frame.width());
	const auto height = static_cast<int>(frame.height());
	const auto* data = static_cast<const uchar*>(frame.data());
	if (!data || width <= 0 || height <= 0) return {};

	switch (frame.pixelFormat()) {
	case PixelFormat::Gray8:
		return copyPixels(frame, QImage::Format_Grayscale8);
	case PixelFormat::Gray16:
		return copyPixels(frame, QImage::Format_Grayscale16);
	case PixelFormat::Bgr8:
		return copyPixels(frame, QImage::Format_BGR888);
	case PixelFormat::Rgb8:
		return copyPixels(frame, QImage::Format_RGB888);
	case PixelFormat::Bgra8:
		return copyPixels(frame, QImage::Format_ARGB32);
	case PixelFormat::Rgba8:
		return copyPixels(frame, QImage::Format_RGBA8888);
	case PixelFormat::Float32Gray: {
		// Convert float [0,1] or arbitrary to grayscale8
		const auto* src = static_cast<const float*>(frame.data());
		QImage out(width, height, QImage::Format_Grayscale8);
		for (int y = 0; y < height; ++y) {
			const float* row = reinterpret_cast<const float*>(
				static_cast<const uchar*>(frame.data()) + y * frame.rowStride());
			uchar* dst = out.scanLine(y);
			for (int x = 0; x < width; ++x) {
				float v = row[x];
				dst[x] = static_cast<uchar>(std::clamp(v * 255.0f, 0.0f, 255.0f));
			}
		}
		return out;
	}
	}
	return {};
}

} // namespace

class ServiceClient::Impl {
public:
	explicit Impl(visionService::ProductRuntimeFactory factory = {})
		: service(std::move(factory)) {}
	explicit Impl(visionService::ProductApplicationFactory factory)
		: service(std::move(factory)) {}
	visionService::VisionService service;
	QString lastError;
	QHash<quint32, QImage> latestFrames;
	QMutex framesMutex;
	bool frameDispatchScheduled = false;
	std::uint64_t frameGeneration = 0;
	std::vector<std::uint64_t> subscriptions;

	void invalidateFrames() {
		QMutexLocker lock(&framesMutex);
		++frameGeneration;
		latestFrames.clear();
		frameDispatchScheduled = false;
	}
};

ServiceClient::ServiceClient(QObject* parent)
	: QObject(parent), impl_(std::make_unique<Impl>()) {}

ServiceClient::ServiceClient(visionService::ProductRuntimeFactory factory, QObject* parent)
	: QObject(parent), impl_(std::make_unique<Impl>(std::move(factory))) {}

ServiceClient::ServiceClient(visionService::ProductApplicationFactory factory, QObject* parent)
	: QObject(parent), impl_(std::make_unique<Impl>(std::move(factory))) {}

ServiceClient::~ServiceClient() {
	impl_->service.shutdown();
}

QString ServiceClient::exportManifest() const {
	return QString::fromStdString(impl_->service.exportManifest());
}

QVariantList ServiceClient::parameters() const {
	QVariantList result;
	for (const auto& descriptor : impl_->service.endpoints().parameters()) {
		QVariantMap map;
		map["name"] = QString::fromStdString(descriptor.name);
		map["description"] = QString::fromStdString(descriptor.description);
		map["type"] = QString::fromStdString(
			std::string(visionService::endpoints::parameterTypeName(descriptor.type)));
		map["writable"] = descriptor.writable;
		map["accessLevel"] = static_cast<int>(descriptor.accessLevel);
		if (descriptor.minimum) map["minimum"] = *descriptor.minimum;
		if (descriptor.maximum) map["maximum"] = *descriptor.maximum;
		result.append(map);
	}
	return result;
}

QVariantList ServiceClient::commands() const {
	QVariantList result;
	for (const auto& descriptor : impl_->service.endpoints().commands()) {
		QVariantMap map;
		map["name"] = QString::fromStdString(descriptor.name);
		map["description"] = QString::fromStdString(descriptor.description);
		map["accessLevel"] = static_cast<int>(descriptor.accessLevel);
		result.append(map);
	}
	return result;
}

QVariantList ServiceClient::states() const {
	QVariantList result;
	for (const auto& descriptor : impl_->service.endpoints().states()) {
		QVariantMap map;
		map["name"] = QString::fromStdString(descriptor.name);
		map["description"] = QString::fromStdString(descriptor.description);
		map["accessLevel"] = static_cast<int>(descriptor.accessLevel);
		QVariantMap fields;
		for (const auto& field : descriptor.fields) {
			fields.insert(QString::fromStdString(field.name), stateFieldMetadata(field));
		}
		map["fields"] = fields;
		result.append(map);
	}
	return result;
}

QVariantList ServiceClient::streams() const {
	QVariantList result;
	for (const auto& descriptor : impl_->service.endpoints().streams()) {
		QVariantMap map;
		map["name"] = QString::fromStdString(descriptor.name);
		map["description"] = QString::fromStdString(descriptor.description);
		map["accessLevel"] = static_cast<int>(descriptor.accessLevel);
		map["sourceId"] = static_cast<quint32>(descriptor.sourceId);
		result.append(map);
	}
	return result;
}

QString ServiceClient::lastError() const {
	return impl_->lastError;
}

void ServiceClient::setLastError(QString error) {
	impl_->lastError = std::move(error);
	if (!impl_->lastError.isEmpty())
		qWarning().noquote() << impl_->lastError;
	emit lastErrorChanged();
}

QString ServiceClient::uiJson() const {
	return QString::fromStdString(impl_->service.profile().uiJson);
}

bool ServiceClient::loadProfile(const QString& path) {
	impl_->invalidateFrames();
	impl_->service.shutdown();
	for (const auto id : impl_->subscriptions) {
		impl_->service.endpoints().unsubscribe(id);
	}
	impl_->subscriptions.clear();

	const QUrl url(path);
	const auto localPath = url.isLocalFile() ? url.toLocalFile() : path;
	const auto utf8 = QFileInfo(localPath).absoluteFilePath().toUtf8();
	auto result = impl_->service.loadProfile(std::filesystem::path(std::u8string(
		reinterpret_cast<const char8_t*>(utf8.constData()), static_cast<std::size_t>(utf8.size()))));
	if (!result) {
		setLastError(QString::fromStdString(result.status().toString()));
		emit registryChanged();
		return false;
	}
	setLastError({});

	return subscribeEndpoints();
}

bool ServiceClient::subscribeEndpoints() {
	impl_->subscriptions.clear();
	impl_->invalidateFrames();
	const auto generation = impl_->frameGeneration;
	auto& registry = impl_->service.endpoints();
	auto failed = [this, &registry](const visionRuntime::core::Status& status) {
		for (const auto token : impl_->subscriptions) {
			registry.unsubscribe(token);
		}
		impl_->subscriptions.clear();
		setLastError(QString::fromStdString(status.toString()));
		emit registryChanged();
		return false;
	};
	for (const auto& descriptor : registry.states()) {
		auto name = QString::fromStdString(descriptor.name);
		auto callback = [this, name, generation](
			const visionService::endpoints::StateSnapshot& snapshot) {
			const auto payload = QString::fromStdString(snapshot.payload);
			QMetaObject::invokeMethod(this, [this, name, payload, generation] {
				{
					QMutexLocker lock(&impl_->framesMutex);
					if (generation != impl_->frameGeneration) return;
				}
				emit stateChanged(name, payload);
			}, Qt::QueuedConnection);
		};
		auto subscribed = registry.subscribeState(descriptor.name, callback);
		if (!subscribed) {
			return failed(subscribed.status());
		}
		impl_->subscriptions.push_back(subscribed.value());
	}
	for (const auto& descriptor : registry.streams()) {
		auto callback = [this, generation](
			std::uint32_t sid, const visionRuntime::vision::Frame& frame) {
			QImage image = convertFrame(frame);
			if (image.isNull()) return;
			{
				QMutexLocker lock(&impl_->framesMutex);
				if (generation != impl_->frameGeneration) return;
				impl_->latestFrames.insert(sid, std::move(image));
				if (impl_->frameDispatchScheduled) return;
				impl_->frameDispatchScheduled = true;
			}
			// Keep only the latest image per stream while the GUI is busy.
			QMetaObject::invokeMethod(this, [this, generation] {
				QHash<quint32, QImage> frames;
				{
					QMutexLocker lock(&impl_->framesMutex);
					if (generation != impl_->frameGeneration) return;
					frames.swap(impl_->latestFrames);
					impl_->frameDispatchScheduled = false;
				}
				for (auto it = frames.constBegin(); it != frames.constEnd(); ++it)
					emit frameReceived(it.key(), it.value());
			}, Qt::QueuedConnection);
		};
		auto subscribed = registry.subscribeStream(descriptor.name, callback);
		if (!subscribed) {
			return failed(subscribed.status());
		}
		impl_->subscriptions.push_back(subscribed.value());
	}

	emit registryChanged();
	return true;
}

QVariant ServiceClient::readParameter(const QString& name) {
	auto result = impl_->service.endpoints().readParameter(name.toStdString());
	if (!result) {
		setLastError(QString::fromStdString(result.status().toString()));
		return {};
	}
	const auto descriptors = impl_->service.endpoints().parameters();
	const auto descriptor = std::find_if(descriptors.begin(), descriptors.end(),
		[&name](const auto& entry) { return entry.name == name.toStdString(); });
	if (descriptor == descriptors.end() ||
		visionService::endpoints::parameterTypeOf(result.value()) != descriptor->type ||
		(std::holds_alternative<double>(result.value()) &&
			!std::isfinite(std::get<double>(result.value())))) {
		setLastError(QStringLiteral("Invalid parameter type/value: %1").arg(name));
		return {};
	}
	return std::visit([](const auto& value) -> QVariant {
		using T = std::decay_t<decltype(value)>;
		if constexpr (std::is_same_v<T, bool>) return value;
		else if constexpr (std::is_same_v<T, double>) return value;
		else if constexpr (std::is_same_v<T, std::int64_t>) return QVariant::fromValue(value);
		else return QString::fromStdString(value);
	}, result.value());
}

bool ServiceClient::writeParameter(const QString& name, const QVariant& value) {
	using namespace visionService::endpoints;
	const auto descriptors = impl_->service.endpoints().parameters();
	const auto descriptor = std::find_if(descriptors.begin(), descriptors.end(),
		[&name](const auto& entry) { return entry.name == name.toStdString(); });
	if (descriptor == descriptors.end()) {
		setLastError(QStringLiteral("Unknown parameter: %1").arg(name));
		return false;
	}
	auto invalid = [this, &name] {
		setLastError(QStringLiteral("Invalid parameter type/value: %1").arg(name));
		return false;
	};
	const auto type = value.typeId();
	const bool numeric = type == QMetaType::Double || type == QMetaType::Float ||
		type == QMetaType::Int || type == QMetaType::UInt ||
		type == QMetaType::LongLong || type == QMetaType::ULongLong;
	ParameterValue parameterValue;
	switch (descriptor->type) {
	case ParameterType::Flag:
		if (type != QMetaType::Bool) return invalid();
		parameterValue = value.toBool();
		break;
	case ParameterType::Text:
		if (type != QMetaType::QString) return invalid();
		parameterValue = value.toString().toStdString();
		break;
	case ParameterType::Decimal:
		if (!numeric || !std::isfinite(value.toDouble())) return invalid();
		parameterValue = value.toDouble();
		break;
	case ParameterType::Integer:
		if (!numeric) return invalid();
		if (type == QMetaType::Double || type == QMetaType::Float) {
			const auto number = value.toDouble();
			// QML numbers are doubles; only exact, safe integers may cross this boundary.
			if (!std::isfinite(number) || std::trunc(number) != number ||
				std::abs(number) > 9007199254740991.0) return invalid();
		}
		if (type == QMetaType::ULongLong &&
			value.toULongLong() > static_cast<qulonglong>(
				std::numeric_limits<std::int64_t>::max())) return invalid();
		parameterValue = static_cast<std::int64_t>(value.toLongLong());
		break;
	}
	auto result = impl_->service.endpoints().writeParameter(
		name.toStdString(), parameterValue);
	if (!result) {
		setLastError(QString::fromStdString(result.status().toString()));
		return false;
	}
	setLastError({});
	return true;
}

bool ServiceClient::invokeCommand(const QString& name) {
	auto result = impl_->service.endpoints().invokeCommand(name.toStdString());
	if (!result) {
		setLastError(QString::fromStdString(result.status().toString()));
		return false;
	}
	setLastError({});
	if (name == QStringLiteral("session.recover")) {
		return subscribeEndpoints();
	}
	return true;
}

QString ServiceClient::stateSnapshot(const QString& name) {
	auto result = impl_->service.endpoints().stateSnapshot(name.toStdString());
	if (!result) {
		setLastError(QString::fromStdString(result.status().toString()));
		return {};
	}
	return QString::fromStdString(result.value().payload);
}

int ServiceClient::streamSourceId(const QString& name) const {
	const auto wanted = name.toStdString();
	for (const auto& descriptor : impl_->service.endpoints().streams()) {
		if (descriptor.name == wanted) {
			return static_cast<int>(descriptor.sourceId);
		}
	}
	return -1;
}

} // namespace visionShell
