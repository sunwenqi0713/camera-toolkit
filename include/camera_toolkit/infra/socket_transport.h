/**
 * @file socket_transport.h
 * @brief 基础设施层：基于 POSIX 套接字的 ITransport 实现
 *
 * 将旧 Network 的套接字逻辑迁移至分层架构：面向 domain 层的 ITransport 接口，
 * 采用工厂 + PIMPL，构造期失败通过 Result 返回而非抛异常。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief POSIX 套接字传输（TCP/UDP），实现 ITransport
 *
 * 生命周期由工厂 create() 管理：套接字创建/地址解析/连接任一失败均返回 Error，
 * 不抛异常。发送采用原子语义，短写视为失败。
 */
class SocketTransport : public ITransport {
 public:
  /**
   * @brief 工厂：创建并连接套接字传输
   * @param params 传输参数（协议类型、服务器 IP、端口）
   * @return 成功返回持有实例的 unique_ptr；失败返回对应 Error（不抛异常）
   */
  static Result<std::unique_ptr<SocketTransport>> create(const TransportParams& params);

  ~SocketTransport() override;

  /**
   * @brief 发送一个 RTP 包（原子语义，短写视为错误）
   * @param packet 待发送的包
   * @return 成功返回已发送字节数；失败返回 SendFailed
   */
  Result<size_t> send(const Packet& packet) override;

  /** @brief 当前连接状态（可跨线程读取） */
  ConnectionState state() const override;

  /**
   * @brief 断线重连：关闭旧套接字并以原参数重建连接
   * @return 成功回到 Connected；失败返回 ConnectionFailed（可按退避策略重试）
   * @note 与 send() 一样仅应从输出线程调用；state() 的读取是线程安全的
   */
  Result<void> reconnect() override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit SocketTransport(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
