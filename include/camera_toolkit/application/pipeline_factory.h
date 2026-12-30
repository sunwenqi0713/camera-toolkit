/**
 * @file pipeline_factory.h
 * @brief 组合根（Composition Root）：由参数装配具体基础设施 → Pipeline
 *
 * 这是唯一"知道"具体实现类型（V4l2Source/SwscaleConverter/...）的地方，
 * 把依赖注入集中于此。Pipeline 本身只依赖领域接口，便于测试注入替身。
 */
#pragma once

#include <memory>
#include <optional>
#include <string>

#include "camera_toolkit/application/pipeline.h"
#include "camera_toolkit/domain/types.h"

namespace camera_toolkit {

/**
 * @brief 标准流水线装配蓝图：各阶段参数 + 阶段开关（对应旧 -s 位掩码语义）
 *
 * 供组合根 buildStandardPipeline 消费；与运行期配置 PipelineConfig（成员 pipeline，
 * 承载队列深度/重试策略）区分——本结构描述"装配什么"，后者描述"如何运行"。
 */
struct PipelineSpec {
  SourceParams source;
  ConverterParams converter;
  EncoderParams encoder;
  PacketizerParams packetizer;
  TransportParams transport;
  OverlayParams overlay;
  PipelineConfig pipeline;

  bool enableConvert = false;   /**< 色彩转换（bit0） */
  bool enableEncode = false;    /**< H264 编码（bit1） */
  bool enablePacketize = false; /**< RTP 打包（bit2） */
  bool enableNetwork = false;   /**< 网络发送（bit3） */
  bool enableOverlay = true;    /**< 叠加时间戳（有 YUV 帧时） */

  std::string outputFile;       /**< 落盘文件（为空则不落盘） */
  bool overwriteOutputFile = false; /**< 显式覆盖已有输出文件；false 时拒绝已存在文件 */

  /** @brief 缩放目标尺寸；未指定时沿用采集协商后的实际尺寸（需要转换/编码才有效） */
  std::optional<OutputSize> targetSize;
};

/**
 * @brief 由 PipelineSpec 装配标准流水线
 * @return 成功返回 Pipeline；任一组件构造失败返回错误
 */
Result<std::unique_ptr<Pipeline>> buildStandardPipeline(const PipelineSpec& config);

}  // namespace camera_toolkit
