/**
 * @file socket_transport.h
 * @brief 基础设施层：基于 POSIX 非阻塞套接字的 ITransport 实现
 *
 * 支持：
 *  - 带截止时间的连接/重连与发送（短写自动续写）；
 *  - cancel() 唤醒阻塞中的 connect/send（不关闭 fd，可从任意线程调用）；
 *  - state() 可跨线程读取。
 */
#pragma once

#include <memory>

#include "camera_toolkit/domain/interfaces.h"

namespace camera_toolkit {

/**
 * @brief POSIX 套接字传输（TCP/UDP），实现 ITransport
 *
 * 生命周期由工厂 create() 管理：套接字创建/地址解析/连接任一失败均返回 Error，
 * 不抛异常。发送带截止时间，超时/取消/对端关闭返回对应错误并更新连接状态。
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

  Result<void> send(const Packet& packet, Deadline end) override;

  Result<void> reconnect(Deadline end) override;

  /** @brief 唤醒阻塞中的 connect/send（幂等，不关闭 fd、不抛异常） */
  void cancel() noexcept override;

  /** @brief 当前连接状态（可跨线程读取） */
  ConnectionState state() const override;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
  explicit SocketTransport(std::unique_ptr<Impl> impl);
};

}  // namespace camera_toolkit
