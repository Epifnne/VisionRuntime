#include "camera/device/hikrobotMvsCameraDevice.hpp"
#include "camera/timedTriggerSource.hpp"
#include "core/result.hpp"
#include "core/status.hpp"
#include "vision/frame.hpp"

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

int runTimedWindows(std::unique_ptr<visionRuntime::camera::ICameraDevice> device) {
	using namespace visionRuntime;
	using namespace std::chrono_literals;
	auto made = camera::TimedTriggerSource::create(std::move(device),
		{.triggerInterval = 100ms, .responseTimeout = 2s, .startPaused = true});
	if (!made) {
		std::cerr << made.status().toString() << '\n';
		return EXIT_FAILURE;
	}
	auto source = std::move(made).value();
	std::mutex mutex;
	std::condition_variable ready;
	std::vector<std::chrono::steady_clock::time_point> times;
	std::vector<std::uint64_t> sequences;
	std::atomic_bool failed = false;
	auto started = source->start([&](core::Result<vision::Frame> frame) {
		std::scoped_lock lock(mutex);
		if (!frame) {
			std::cerr << frame.status().toString() << '\n';
			failed = true;
		} else {
			times.push_back(std::chrono::steady_clock::now());
			sequences.push_back(frame->metadata().sequenceNumber);
		}
		ready.notify_all();
	});
	if (!started) {
		std::cerr << started.status().toString() << '\n';
		return EXIT_FAILURE;
	}
	std::cout << "timing=" << (source->usesCameraTiming() ? "camera" : "software") << '\n';
	auto idle = [&] {
		std::unique_lock lock(mutex);
		const auto count = times.size();
		if (ready.wait_for(lock, 700ms, [&] { return times.size() != count || failed; })) {
			std::cerr << "unexpected frame/error while capture window was closed\n";
			failed = true;
		}
	};
	idle();
	for (int window = 0; window < 2 && !failed; ++window) {
		std::size_t offset;
		{
			std::scoped_lock lock(mutex);
			offset = times.size();
		}
		auto begun = source->beginCapture();
		if (!begun) {
			std::cerr << begun.status().toString() << '\n';
			failed = true;
			break;
		}
		{
			std::unique_lock lock(mutex);
			if (!ready.wait_for(lock, 5s, [&] { return times.size() >= offset + 8 || failed; })) {
				std::cerr << "timed window did not produce eight frames\n";
				failed = true;
			}
		}
		auto ended = source->endCapture();
		if (!ended) {
			std::cerr << ended.status().toString() << '\n';
			failed = true;
			break;
		}
		{
			std::scoped_lock lock(mutex);
			if (times.size() >= offset + 8) {
				const auto span = std::chrono::duration<double>(times[offset + 7] - times[offset]).count();
				const auto fps = 7.0 / span;
				std::cout << "window=" << window + 1 << ",frames=8,fps=" << fps
					<< ",first=" << sequences[offset] << ",last=" << sequences[offset + 7] << '\n';
				if (fps < 8.0 || fps > 12.0) {
					std::cerr << "measured frame rate is not within 20% of 10 fps\n";
					failed = true;
				}
				if (window == 1 && source->usesCameraTiming() &&
					sequences[offset] - sequences[offset - 1] > 3) {
					std::cerr << "camera frame counter advanced during the idle window\n";
					failed = true;
				}
			}
		}
		idle();
	}
	source->requestStop();
	source->wait();
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv) {
	using namespace std::chrono_literals;
	using namespace visionRuntime;

	const auto devices = camera::HikrobotMvsCameraDevice::enumerate();
	if (!devices) {
		std::cerr << devices.status().toString() << '\n';
		return EXIT_FAILURE;
	}
	for (const auto& device : *devices) {
		std::cout << device.serialNumber << ',' << device.modelName << ','
			<< device.userDefinedName;
		if (device.ipAddress) {
			std::cout << ',' << *device.ipAddress;
		}
		std::cout << '\n';
	}
	if (devices->empty()) {
		std::cerr << "no MVS camera found\n";
		return EXIT_FAILURE;
	}

	camera::CameraDeviceOptions options;
	if (argc > 1) {
		options.serialNumber = argv[1];
	}
	const bool softwareTrigger = argc > 2 && std::string(argv[2]) == "trigger";
	const bool hardwareTrigger = argc > 2 && std::string(argv[2]) == "hardware";
	const auto acquisitionMode = softwareTrigger
		? camera::AcquisitionMode::SoftwareTrigger
		: hardwareTrigger ? camera::AcquisitionMode::HardwareTrigger
			: camera::AcquisitionMode::Continuous;
	camera::CameraAcquisitionOptions acquisition{.mode = acquisitionMode};
	if (hardwareTrigger) {
		acquisition.hardwareTrigger = camera::HardwareTriggerOptions{
			.line = argc > 5 ? argv[5] : "Line0",
			.activation = argc > 6 ? argv[6] : "RisingEdge",
		};
	}
	auto sourceResult = camera::HikrobotMvsCameraDevice::create(std::move(options));
	if (!sourceResult) {
		std::cerr << sourceResult.status().toString() << '\n';
		return EXIT_FAILURE;
	}
	auto source = std::move(sourceResult).value();
	if (argc > 2 && std::string(argv[2]) == "timed") {
		return runTimedWindows(std::move(source));
	}

	const auto negativeExposure = source->setExposureMicroseconds(-1.0);
	if (negativeExposure ||
		negativeExposure.status().code() != core::StatusCode::InvalidArgument) {
		std::cerr << "negative exposure was not rejected with InvalidArgument\n";
		return EXIT_FAILURE;
	}
	const std::optional<double> runtimeExposure =
		argc > 3 ? std::optional<double>(std::stod(argv[3])) : std::nullopt;
	const std::optional<double> runtimeGain =
		argc > 4 ? std::optional<double>(std::stod(argv[4])) : std::nullopt;

	std::mutex mutex;
	std::condition_variable frameReady;
	std::size_t frameCount = 0;
	bool failed = false;
	auto started = source->startAcquisition(
		acquisition, [&](core::Result<vision::Frame> frame) {
		std::scoped_lock lock(mutex);
		if (!frame) {
			std::cerr << frame.status().toString() << '\n';
			failed = true;
		} else {
			std::cout << "frame=" << frame->metadata().sequenceNumber
				<< ",size=" << frame->width() << 'x' << frame->height()
				<< ",bytes=" << frame->byteSize() << '\n';
			++frameCount;
		}
		frameReady.notify_one();
	});
	if (!started) {
		std::cerr << started.status().toString() << '\n';
		return EXIT_FAILURE;
	}

	if (runtimeExposure) {
		const auto applied = source->setExposureMicroseconds(*runtimeExposure);
		if (!applied) {
			std::cerr << applied.status().toString() << '\n';
			source->requestStop();
			source->wait();
			return EXIT_FAILURE;
		}
	}
	if (runtimeGain) {
		const auto applied = source->setGain(*runtimeGain);
		if (!applied) {
			std::cerr << applied.status().toString() << '\n';
			source->requestStop();
			source->wait();
			return EXIT_FAILURE;
		}
	}

	for (std::size_t index = 0; index < 10; ++index) {
		{
			std::scoped_lock lock(mutex);
			if (failed) {
				break;
			}
		}
		if (softwareTrigger) {
			auto triggered = source->softwareTrigger();
			if (!triggered) {
				std::cerr << triggered.status().toString() << '\n';
				std::scoped_lock lock(mutex);
				failed = true;
				break;
			}
		}
		std::unique_lock lock(mutex);
		const auto expected = index + 1;
		if (!frameReady.wait_for(lock, 5s, [&] {
			return frameCount >= expected || failed;
		})) {
			std::cerr << "timed out waiting for frame\n";
			failed = true;
		}
	}

	source->requestStop();
	source->wait();
	return failed || frameCount == 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}