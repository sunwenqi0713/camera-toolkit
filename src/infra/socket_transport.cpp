/**
 * @file socket_transport.cpp
 * @brief SocketTransport 的 PIMPL 实现（POSIX 套接字）
 *
 * 连接建立逻辑由 create() 与 reconnect() 共用：任一步骤失败均清理 fd 并返回
 * Error。send 失败会将状态置为 Disconnected，供上层据此触发重连。
 */
#include "camera_toolkit/infra/socket_transport.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

/**
 * @brief SocketTransport 的 PIMPL 实现
 *
 * 持有套接字描述符、连接参数与连接状态。参数保存下来供 reconnect() 重建连接。
 * fd 仅由输出线程读写；state_ 为原子量，可被任意线程读取。
 */
class SocketTransport::Impl {
 public:
  explicit Impl(const TransportParams& params) : params_(params) {}

  /**
   * @brief 析构：关闭套接字并记录生命周期日志
   */
  ~Impl() {
    closeSocket();
    log::info("SocketTransport closed");
  }

  /**
   * @brief 建立连接：创建套接字、解析地址、connect
   *
   * 状态机：Disconnected -> Connecting -> Connected/Failed。
   * 任一步骤失败均清理已分配的 fd 并返回 Error，不抛异常。
   */
  Result<void> connectToServer() {
    closeSocket();
    state_.store(ConnectionState::Connecting, std::memory_order_release);

    // 创建套接字（TCP -> SOCK_STREAM，UDP -> SOCK_DGRAM）
    socketFd_ = socket(AF_INET, params_.type == TransportType::TCP ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (socketFd_ < 0) {
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::ConnectionFailed, "failed to create socket");
    }

    // 填充服务器地址
    std::memset(&serverAddr_, 0, sizeof(serverAddr_));
    serverAddr_.sin_family = AF_INET;
    serverAddr_.sin_port = htons(static_cast<uint16_t>(params_.serverPort));
    if (inet_pton(AF_INET, params_.serverIP.c_str(), &serverAddr_.sin_addr) <= 0) {
      closeSocket();
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::InvalidArgument, "invalid server IP: " + params_.serverIP);
    }

    // 连接
    if (connect(socketFd_, reinterpret_cast<struct sockaddr*>(&serverAddr_), sizeof(serverAddr_)) < 0) {
      const std::string reason = std::strerror(errno);
      closeSocket();
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::ConnectionFailed,
                       "failed to connect to " + params_.serverIP + ":" +
                           std::to_string(params_.serverPort) + ": " + reason);
    }

    state_.store(ConnectionState::Connected, std::memory_order_release);
    log::info("SocketTransport opened (" +
              std::string(params_.type == TransportType::TCP ? "TCP" : "UDP") + " -> " +
              params_.serverIP + ":" + std::to_string(params_.serverPort) + ")");
    return ok();
  }

  /**
   * @brief 发送一个 RTP 包（原子语义）
   *
   * RTP 包应原子发送，因此短写（发送字节数不等于包大小）亦视为错误并上报。
   * 任何发送失败都会将状态置为 Disconnected，供上层触发 reconnect()。
   */
  Result<size_t> send(const Packet& packet) {
    if (socketFd_ < 0) {
      return makeError(ErrorCode::SendFailed, "socket not connected");
    }

    ssize_t n = ::send(socketFd_, packet.data.data(), packet.data.size(), 0);
    if (n < 0) {
      state_.store(ConnectionState::Disconnected, std::memory_order_release);
      return makeError(ErrorCode::SendFailed, std::strerror(errno));
    }
    if (static_cast<size_t>(n) != packet.data.size()) {
      state_.store(ConnectionState::Disconnected, std::memory_order_release);
      return makeError(ErrorCode::SendFailed,
                       "partial send: " + std::to_string(n) + "/" + std::to_string(packet.data.size()));
    }
    return static_cast<size_t>(n);
  }

  ConnectionState state() const { return state_.load(std::memory_order_acquire); }

 private:
  void closeSocket() {
    if (socketFd_ >= 0) {
      close(socketFd_);
      socketFd_ = -1;
    }
  }

  TransportParams params_;          /**< 连接参数（供 reconnect 重建） */
  int socketFd_ = -1;               /**< 套接字文件描述符 */
  struct sockaddr_in serverAddr_{}; /**< 服务器地址 */
  std::atomic<ConnectionState> state_{ConnectionState::Disconnected}; /**< 连接状态（跨线程可读） */
};

// ============================================================================
// 工厂与接口实现
// ============================================================================

SocketTransport::SocketTransport(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SocketTransport::~SocketTransport() = default;

Result<std::unique_ptr<SocketTransport>> SocketTransport::create(const TransportParams& params) {
  auto impl = std::make_unique<Impl>(params);
  auto r = impl->connectToServer();
  if (!r) return r.error();
  // 私有构造，此处显式 new 后交由 unique_ptr 接管
  return std::unique_ptr<SocketTransport>(new SocketTransport(std::move(impl)));
}

Result<size_t> SocketTransport::send(const Packet& packet) { return impl_->send(packet); }

ConnectionState SocketTransport::state() const { return impl_->state(); }

Result<void> SocketTransport::reconnect() { return impl_->connectToServer(); }

}  // namespace camera_toolkit
