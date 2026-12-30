/**
 * @file test_factory_validation.cpp
 * @brief A1：标准流水线配置前置校验（非法组合无外部副作用）
 */
#include <gtest/gtest.h>

#include <string>

#include "camera_toolkit/application/pipeline_factory.h"
#include "application/plan_resolution.h"
#include "application/spec_validation.h"

#if defined(__linux__)
#include <cstdio>
#include <filesystem>
#include <fstream>
#endif

using namespace camera_toolkit;

namespace {

/** @brief 合法的最小编码模式（-s 3，输出到内存） */
PipelineSpec validEncodeSpec() {
  PipelineSpec spec;
  spec.source.deviceName = "/dev/does-not-exist-a1";
  spec.source.width = 640;
  spec.source.height = 480;
  spec.converter.outWidth = 640;
  spec.converter.outHeight = 480;
  spec.encoder.srcWidth = 640;
  spec.encoder.srcHeight = 480;
  spec.encoder.encWidth = 640;
  spec.encoder.encHeight = 480;
  spec.encoder.fps = 15;
  spec.enableConvert = true;
  spec.enableEncode = true;
  return spec;
}

void expectInvalid(const PipelineSpec& spec, const std::string& field) {
  auto r = detail::validateStandardSpec(spec);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::InvalidArgument);
  EXPECT_NE(r.error().detail.find(field), std::string::npos) << "detail=" << r.error().detail;
}

}  // namespace

TEST(FactoryValidationTest, ValidLegacyModesPassStaticValidation) {
  // -s 0 采集
  {
    PipelineSpec spec;
    spec.source.deviceName = "/dev/video0";
    EXPECT_TRUE(detail::validateStandardSpec(spec).has_value());
  }
  // -s 1 采集 + 转换
  {
    PipelineSpec spec;
    spec.source.deviceName = "/dev/video0";
    spec.enableConvert = true;
    EXPECT_TRUE(detail::validateStandardSpec(spec).has_value());
  }
  // -s 3 默认
  EXPECT_TRUE(detail::validateStandardSpec(validEncodeSpec()).has_value());
  // -s 7 打包（不联网）
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    EXPECT_TRUE(detail::validateStandardSpec(spec).has_value());
  }
  // -s 15 推流
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.enableNetwork = true;
    spec.transport.serverIP = "192.168.1.100";
    spec.transport.serverPort = 8888;
    EXPECT_TRUE(detail::validateStandardSpec(spec).has_value());
  }
  // YUV420 源 + 同格式缩放但无转换开关：静态校验允许
  {
    PipelineSpec spec;
    spec.source.deviceName = "/dev/video0";
    spec.source.pixelFormat = PixelFormat::YUV420;
    EXPECT_TRUE(detail::validateStandardSpec(spec).has_value());
  }
}

TEST(FactoryValidationTest, RejectsPacketizeWithoutEncode) {
  auto spec = validEncodeSpec();
  spec.enableEncode = false;
  spec.enablePacketize = true;
  expectInvalid(spec, "enablePacketize");
}

TEST(FactoryValidationTest, RejectsNetworkAndFileTogether) {
  auto spec = validEncodeSpec();
  spec.enablePacketize = true;
  spec.enableNetwork = true;
  spec.transport.serverIP = "127.0.0.1";
  spec.transport.serverPort = 5004;
  spec.outputFile = "sentinel.bin";
  expectInvalid(spec, "outputFile");
}

TEST(FactoryValidationTest, RejectsZeroQueueDepth) {
  {
    auto spec = validEncodeSpec();
    spec.pipeline.rawQueueDepth = 0;
    expectInvalid(spec, "rawQueueDepth");
  }
  {
    auto spec = validEncodeSpec();
    spec.pipeline.encodedQueueDepth = 0;
    expectInvalid(spec, "encodedQueueDepth");
  }
  {
    auto spec = validEncodeSpec();
    spec.pipeline.maxAccessUnitBytes = 0;
    expectInvalid(spec, "maxAccessUnitBytes");
  }
  {
    auto spec = validEncodeSpec();
    spec.pipeline.sourceStallTimeout = std::chrono::milliseconds(-1);
    expectInvalid(spec, "sourceStallTimeout");
  }
}

TEST(FactoryValidationTest, RejectsInvalidDimensionsAndFormat) {
  {
    auto spec = validEncodeSpec();
    spec.source.width = 0;
    expectInvalid(spec, "source");
  }
  {
    auto spec = validEncodeSpec();
    spec.source.width = 641;  // YUYV 需要偶数宽
    expectInvalid(spec, "source.width");
  }
  {
    auto spec = validEncodeSpec();
    spec.source.pixelFormat = PixelFormat::YUV420;
    spec.source.height = 481;
    expectInvalid(spec, "source");
  }
  {
    auto spec = validEncodeSpec();
    spec.source.pixelFormat = PixelFormat::Unknown;
    expectInvalid(spec, "source.pixelFormat");
  }
  {
    auto spec = validEncodeSpec();
    spec.source.width = 20000;
    expectInvalid(spec, "source");
  }
  {
    auto spec = validEncodeSpec();
    spec.source.frameRate = 0;
    expectInvalid(spec, "source.frameRate");
  }
}

TEST(FactoryValidationTest, RejectsInvalidEncoderParameters) {
  {
    auto spec = validEncodeSpec();
    spec.encoder.fps = 0;
    expectInvalid(spec, "encoder.fps");
  }
  {
    auto spec = validEncodeSpec();
    spec.encoder.bitrate = -1;
    expectInvalid(spec, "encoder.bitrate");
  }
  {
    auto spec = validEncodeSpec();
    spec.encoder.srcWidth = 321;
    expectInvalid(spec, "encoder.srcWidth");
  }
  {
    auto spec = validEncodeSpec();
    spec.encoder.encWidth = 0;
    expectInvalid(spec, "encoder.encWidth");
  }
}

TEST(FactoryValidationTest, RejectsInvalidPacketizerLimit) {
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.packetizer.maxPacketLength = 0;
    expectInvalid(spec, "packetizer.maxPacketLength");
  }
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.packetizer.maxPacketLength = 10 * 1024;
    expectInvalid(spec, "packetizer.maxPacketLength");
  }
}

TEST(FactoryValidationTest, RejectsInvalidNetworkEndpoint) {
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.enableNetwork = true;
    spec.transport.serverIP = "999.1.2.3";
    spec.transport.serverPort = 5004;
    expectInvalid(spec, "transport.serverIP");
  }
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.enableNetwork = true;
    spec.transport.serverIP = "";
    spec.transport.serverPort = 5004;
    expectInvalid(spec, "transport.serverIP");
  }
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.enableNetwork = true;
    spec.transport.serverIP = "127.0.0.1";
    spec.transport.serverPort = 0;
    expectInvalid(spec, "transport.serverPort");
  }
  {
    auto spec = validEncodeSpec();
    spec.enablePacketize = true;
    spec.enableNetwork = true;
    spec.transport.serverIP = "127.0.0.1";
    spec.transport.serverPort = 65536;
    expectInvalid(spec, "transport.serverPort");
  }
}

TEST(FactoryValidationTest, RejectsInvalidTargetSizeAndPadding) {
  {
    auto spec = validEncodeSpec();
    spec.targetSize = OutputSize{1281, 720};
    expectInvalid(spec, "targetSize");
  }
  {
    PipelineSpec spec;  // 无转换/编码时 targetSize 无意义
    spec.source.deviceName = "/dev/video0";
    spec.targetSize = OutputSize{320, 240};
    expectInvalid(spec, "targetSize");
  }
  {
    auto spec = validEncodeSpec();
    spec.converter.pad = -1;
    expectInvalid(spec, "converter.pad");
  }
  {
    auto spec = validEncodeSpec();
    spec.converter.pad = 100000;
    expectInvalid(spec, "converter.pad");
  }
}

// ---------------------------------------------------------------------------
// A2：按实际格式推导转换/叠加/编码与池容量
// ---------------------------------------------------------------------------

TEST(PlanResolutionTest, SameFormat1080pTo720pRequiresScaling) {
  PipelineSpec spec;
  spec.source.pixelFormat = PixelFormat::YUV420;
  spec.source.width = 1920;
  spec.source.height = 1080;
  spec.enableConvert = true;
  spec.enableEncode = true;
  spec.enableOverlay = true;
  spec.targetSize = OutputSize{1280, 720};

  const FrameFormat actual{PixelFormat::YUV420, 1920, 1080};
  auto r = detail::resolvePipelinePlan(actual, spec);
  ASSERT_TRUE(r.has_value());
  const auto& plan = r.value();
  EXPECT_TRUE(plan.needYuv);
  EXPECT_TRUE(plan.convert);  // 格式相同但尺寸不同必须缩放
  EXPECT_EQ(plan.input.width, 1920);
  EXPECT_EQ(plan.output.pixelFormat, PixelFormat::YUV420);
  EXPECT_EQ(plan.output.width, 1280);
  EXPECT_EQ(plan.output.height, 720);
  EXPECT_TRUE(plan.overlay);
  EXPECT_TRUE(plan.encode);
  EXPECT_FALSE(plan.directFrameOutput);
}

TEST(PlanResolutionTest, NoTargetSizeKeepsActualDimensions) {
  PipelineSpec spec;
  spec.enableConvert = true;
  const FrameFormat actual{PixelFormat::YUYV, 640, 480};
  auto r = detail::resolvePipelinePlan(actual, spec);
  ASSERT_TRUE(r.has_value());
  const auto& plan = r.value();
  EXPECT_TRUE(plan.convert);  // YUYV -> YUV420
  EXPECT_EQ(plan.input.pixelFormat, PixelFormat::YUYV);
  EXPECT_EQ(plan.output.pixelFormat, PixelFormat::YUV420);
  EXPECT_EQ(plan.output.width, 640);
  EXPECT_EQ(plan.output.height, 480);
  EXPECT_TRUE(plan.overlay);
  EXPECT_FALSE(plan.encode);
  EXPECT_TRUE(plan.directFrameOutput);  // 不编码时输出原始/转换帧所有权
}

TEST(PlanResolutionTest, SameFormatSameSizeNeedsNoConverter) {
  PipelineSpec spec;
  spec.enableConvert = true;
  spec.enableOverlay = true;
  const FrameFormat actual{PixelFormat::YUV420, 640, 480};
  auto r = detail::resolvePipelinePlan(actual, spec);
  ASSERT_TRUE(r.has_value());
  EXPECT_FALSE(r.value().convert);
  EXPECT_EQ(r.value().output.pixelFormat, PixelFormat::YUV420);
  EXPECT_EQ(r.value().output.width, 640);
  EXPECT_TRUE(r.value().overlay);
  EXPECT_TRUE(r.value().directFrameOutput);
}

TEST(PlanResolutionTest, RawCaptureModeIgnoresOverlayAndConversion) {
  PipelineSpec spec;
  spec.enableConvert = false;
  spec.enableEncode = false;
  spec.enableOverlay = true;
  const FrameFormat actual{PixelFormat::YUYV, 320, 240};
  auto r = detail::resolvePipelinePlan(actual, spec);
  ASSERT_TRUE(r.has_value());
  const auto& plan = r.value();
  EXPECT_FALSE(plan.needYuv);
  EXPECT_FALSE(plan.convert);
  EXPECT_FALSE(plan.overlay);
  EXPECT_EQ(plan.output, actual);
  EXPECT_TRUE(plan.directFrameOutput);
}

TEST(PlanResolutionTest, PaddedPoolCapacityMatchesOutputLayout) {
  PipelineSpec spec;
  spec.enableConvert = true;
  spec.enableEncode = true;
  spec.converter.pad = 16;
  spec.targetSize = OutputSize{160, 120};
  auto r = detail::resolvePipelinePlan(FrameFormat{PixelFormat::YUYV, 320, 240}, spec);
  ASSERT_TRUE(r.has_value());
  const FrameFormat out = r.value().output;
  const size_t padded = bytesForFrameWithPad(out, 16);
  const size_t compact = bytesForFrame(out);
  EXPECT_GT(padded, compact);
  // Y: (120-1)*(160+16)+160；U/V: (60-1)*(80+16)+80
  EXPECT_EQ(padded, (119u * (160u + 16u) + 160u) + 2u * (59u * (80u + 16u) + 80u));
}

#if defined(__linux__)
TEST(FactoryValidationTest, InvalidConfigHasNoFileOrDeviceSideEffects) {
  const auto dir = std::filesystem::temp_directory_path() / "camera_toolkit_a1";
  std::filesystem::create_directories(dir);
  const auto existing = dir / "existing.h264";
  const auto absent = dir / "absent.h264";
  std::remove(absent.c_str());
  {
    std::ofstream ofs(existing, std::ios::binary | std::ios::trunc);
    ofs << "SENTINEL-CONTENT-123";
  }

  // 网络与文件同时启用：校验失败，既有文件不得被截断，新文件不得被创建
  auto spec = validEncodeSpec();
  spec.enablePacketize = true;
  spec.enableNetwork = true;
  spec.transport.serverIP = "127.0.0.1";
  spec.transport.serverPort = 5004;
  spec.outputFile = existing.string();
  auto r = buildStandardPipeline(spec);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().code, ErrorCode::InvalidArgument);
  EXPECT_NE(r.error().detail.find("outputFile"), std::string::npos);

  std::ifstream ifs(existing, std::ios::binary);
  const std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  EXPECT_EQ(content, "SENTINEL-CONTENT-123");

  // 无编码开启 RTP：不存在的设备不能先于配置错误返回，文件也不被创建
  auto spec2 = validEncodeSpec();
  spec2.enableEncode = false;
  spec2.enablePacketize = true;
  spec2.outputFile = absent.string();
  auto r2 = buildStandardPipeline(spec2);
  ASSERT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().code, ErrorCode::InvalidArgument);
  EXPECT_FALSE(std::filesystem::exists(absent));

  std::filesystem::remove_all(dir);
}
#endif
