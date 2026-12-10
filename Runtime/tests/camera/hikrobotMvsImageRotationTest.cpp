#include "camera/device/hikrobotMvsCameraDevice.hpp"
#include "camera/device/hikrobotMvsImageRotation.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <vector>

namespace {

using namespace visionRuntime;

class HikrobotMvsImageRotationTest : public testing::Test {
protected:
	void SetUp() override {
		MV_CC_DEVICE_INFO info{};
		info.nTLayerType = MV_GIGE_DEVICE;
		// Image processing needs a handle, but not an open or physical camera.
		ASSERT_EQ(MV_CC_CreateHandleWithoutLog(&handle_, &info), MV_OK);
	}

	void TearDown() override {
		if (handle_ != nullptr) {
			EXPECT_EQ(MV_CC_DestroyHandle(handle_), MV_OK);
		}
	}

	void* handle_ = nullptr;
};

TEST_F(HikrobotMvsImageRotationTest, RotatesPixelsClockwiseAndOwnsOutput) {
	for (const auto pixelType : {
		PixelType_Gvsp_Mono8, PixelType_Gvsp_RGB8_Packed, PixelType_Gvsp_BGR8_Packed}) {
		for (const auto rotation : {
			camera::ImageRotation::Rotate90, camera::ImageRotation::Rotate180,
			camera::ImageRotation::Rotate270}) {
			SCOPED_TRACE(static_cast<int>(pixelType));
			SCOPED_TRACE(static_cast<int>(rotation));
			const std::size_t channels = pixelType == PixelType_Gvsp_Mono8 ? 1 : 3;
			std::vector<unsigned char> pixels(6 * channels);
			for (std::size_t index = 0; index < 6; ++index) {
				for (std::size_t channel = 0; channel < channels; ++channel) {
					pixels[index * channels + channel] =
						static_cast<unsigned char>((index + 1) * 10 + channel);
				}
			}
			MV_FRAME_OUT source{};
			source.pBufAddr = pixels.data();
			source.stFrameInfo.enPixelType = pixelType;
			source.stFrameInfo.nWidth = 3;
			source.stFrameInfo.nHeight = 2;
			source.stFrameInfo.nFrameLen = static_cast<unsigned int>(pixels.size());
			vision::FrameMetadata metadata;
			metadata.sequenceNumber = 123;
			metadata.capturedAt = std::chrono::steady_clock::now();

			auto result = camera::detail::rotateMvsFrame(
				handle_, source, rotation, metadata);
			ASSERT_TRUE(result) << result.status().toString();
			const auto& frame = result.value();
			const bool halfTurn = rotation == camera::ImageRotation::Rotate180;
			EXPECT_EQ(frame.width(), halfTurn ? 3U : 2U);
			EXPECT_EQ(frame.height(), halfTurn ? 2U : 3U);
			EXPECT_EQ(frame.rowStride(), frame.width() * channels);
			EXPECT_EQ(frame.pixelFormat(), pixelType == PixelType_Gvsp_Mono8
				? vision::PixelFormat::Gray8 : pixelType == PixelType_Gvsp_RGB8_Packed
				? vision::PixelFormat::Rgb8 : vision::PixelFormat::Bgr8);
			EXPECT_EQ(frame.metadata().sequenceNumber, metadata.sequenceNumber);
			EXPECT_EQ(frame.metadata().capturedAt, metadata.capturedAt);
			EXPECT_FALSE(frame.buffer().isWritable());
			EXPECT_NE(frame.data(), pixels.data());
			std::fill(pixels.begin(), pixels.end(), 0);

			const auto expected = rotation == camera::ImageRotation::Rotate90
				? std::array{4, 1, 5, 2, 6, 3}
				: halfTurn ? std::array{6, 5, 4, 3, 2, 1}
					: std::array{3, 6, 2, 5, 1, 4};
			const auto* output = static_cast<const unsigned char*>(frame.data());
			ASSERT_EQ(frame.byteSize(), 6 * channels);
			for (std::size_t index = 0; index < 6; ++index) {
				for (std::size_t channel = 0; channel < channels; ++channel) {
					EXPECT_EQ(output[index * channels + channel],
						static_cast<unsigned char>(expected[index] * 10 + channel));
				}
			}
		}
	}
}

TEST_F(HikrobotMvsImageRotationTest, RejectsInvalidInputAndPropagatesSdkFailure) {
	std::array<unsigned char, 6> pixels{};
	MV_FRAME_OUT source{};
	source.pBufAddr = pixels.data();
	source.stFrameInfo.enPixelType = PixelType_Gvsp_Mono8;
	source.stFrameInfo.nWidth = 3;
	source.stFrameInfo.nHeight = 2;
	source.stFrameInfo.nFrameLen = 6;
	const auto rotate = [&](const MV_FRAME_OUT& input) {
		return camera::detail::rotateMvsFrame(
			handle_, input, camera::ImageRotation::Rotate90, {});
	};
	auto truncated = source;
	truncated.stFrameInfo.nFrameLen = 5;
	auto result = rotate(truncated);
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::DataLoss);

	auto oversized = source;
	oversized.stFrameInfo.nWidth = std::numeric_limits<unsigned short>::max();
	oversized.stFrameInfo.nHeight = std::numeric_limits<unsigned short>::max();
	oversized.stFrameInfo.enPixelType = PixelType_Gvsp_RGB8_Packed;
	result = rotate(oversized);
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::DataLoss);

	auto unsupported = source;
	unsupported.stFrameInfo.enPixelType = PixelType_Gvsp_Mono16;
	result = rotate(unsupported);
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::Unsupported);

	result = camera::detail::rotateMvsFrame(
		nullptr, source, camera::ImageRotation::Rotate90, {});
	ASSERT_FALSE(result);
	EXPECT_NE(result.status().message().find("MV_CC_RotateImage"), std::string::npos);
}

TEST(HikrobotMvsRotationConfigTest, RejectsInvalidOptionsBeforeDeviceDiscovery) {
	camera::CameraDeviceOptions options;
	options.rotation = static_cast<camera::ImageRotation>(45);
	auto result = camera::HikrobotMvsCameraDevice::create(options);
	ASSERT_FALSE(result);
	EXPECT_EQ(result.status().code(), core::StatusCode::InvalidArgument);

	options.rotation = camera::ImageRotation::Rotate90;
	for (const auto format : {
		vision::PixelFormat::Gray16, vision::PixelFormat::Bgra8,
		vision::PixelFormat::Rgba8, vision::PixelFormat::Float32Gray}) {
		options.pixelFormat = format;
		result = camera::HikrobotMvsCameraDevice::create(options);
		ASSERT_FALSE(result);
		EXPECT_EQ(result.status().code(), core::StatusCode::Unsupported);
	}
}

} // namespace
