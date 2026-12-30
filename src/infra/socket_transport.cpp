/**
 * @file socket_transport.cpp
 * @brief SocketTransport 的 PIMPL 实现（POSIX 非阻塞套接字 + poll 截止时间 + 取消管道）
 *
 * 设计要点：
 *  - 套接字设为非阻塞；connect/send 以 poll 等待可写，并严格受 Deadline 约束；
 *  - send 对短写循环续写，直到整包写出、超时、取消或对端关闭；
 *  - cancel() 通过自唤醒管道立即打断 poll，不关闭 fd（避免跨线程 close 竞态）；
 *  - 任何发送失败（非取消）将状态置为 Disconnected，供上层触发 reconnect()。
 */
#include "camera_toolkit/infra/socket_transport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstring>
#include <string>

#include "camera_toolkit/core/logger.h"

namespace camera_toolkit {

namespace {

constexpr Duration kCreateConnectTimeout{3000};

int remainingMillis(Deadline end) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= end) return 0;
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - now).count();
  if (ms > INT_MAX) return INT_MAX;
  return static_cast<int>(ms < 1 ? 1 : ms);
}

}  // namespace

class SocketTransport::Impl {
 public:
  explicit Impl(const TransportParams& params) : params_(params) {
    if (pipe(cancelPipe_) == 0) {
      for (int i = 0; i < 2; ++i) {
        const int flags = fcntl(cancelPipe_[i], F_GETFL, 0);
        if (flags >= 0) {
          (void)fcntl(cancelPipe_[i], F_SETFL, flags | O_NONBLOCK);
        }
        const int fdFlags = fcntl(cancelPipe_[i], F_GETFD, 0);
        if (fdFlags >= 0) {
          (void)fcntl(cancelPipe_[i], F_SETFD, fdFlags | FD_CLOEXEC);
        }
      }
    } else {
      cancelPipe_[0] = cancelPipe_[1] = -1;
    }
  }

  ~Impl() {
    closeSocket();
    for (int i = 0; i < 2; ++i) {
      if (cancelPipe_[i] >= 0) {
        ::close(cancelPipe_[i]);
        cancelPipe_[i] = -1;
      }
    }
    log::info("SocketTransport closed");
  }

  void cancel() noexcept {
    cancelRequested_.store(true, std::memory_order_release);
    if (cancelPipe_[1] >= 0) {
      const char token = 1;
      const ssize_t ignored = ::write(cancelPipe_[1], &token, 1);
      (void)ignored;
    }
  }

  bool cancelled() const noexcept { return cancelRequested_.load(std::memory_order_acquire); }

  /**
   * @brief 等待 fd 就绪或取消/超时
   * @param timeoutCode 截止时间已到时返回的错误码
   * @param pollCode poll 报告错误时的错误码
   */
  Result<void> waitReady(int fd, short events, Deadline end, ErrorCode timeoutCode, ErrorCode pollCode) {
    while (true) {
      if (cancelled()) return makeError(ErrorCode::Cancelled, "transport cancelled");
      const auto now = std::chrono::steady_clock::now();
      if (now >= end) return makeError(timeoutCode, "transport operation timed out");
      pollfd fds[2];
      fds[0].fd = fd;
      fds[0].events = events;
      fds[0].revents = 0;
      nfds_t count = 1;
      if (cancelPipe_[0] >= 0) {
        fds[1].fd = cancelPipe_[0];
        fds[1].events = POLLIN;
        fds[1].revents = 0;
        count = 2;
      }
      const int rc = ::poll(fds, count, remainingMillis(end));
      if (rc < 0) {
        if (errno == EINTR) continue;
        return makeError(pollCode, std::string("poll failed: ") + std::strerror(errno));
      }
      if (rc == 0) {
        if (cancelled()) return makeError(ErrorCode::Cancelled, "transport cancelled");
        return makeError(timeoutCode, "transport operation timed out");
      }
      if (count == 2 && (fds[1].revents & POLLIN) != 0) {
        return makeError(ErrorCode::Cancelled, "transport cancelled");
      }
      if ((fds[0].revents & (POLLERR | POLLNVAL | POLLHUP)) != 0) {
        return makeError(pollCode, "socket reported error/hangup");
      }
      if ((fds[0].revents & events) != 0) return ok();
      // 其他事件组合：继续下一轮（重新检查截止时间/取消）
    }
  }

  Result<void> connectToServer(Deadline end) {
    if (cancelled()) {
      return makeError(ErrorCode::Cancelled, "transport cancelled");
    }
    closeSocket();
    state_.store(ConnectionState::Connecting, std::memory_order_release);

    socketFd_ = ::socket(AF_INET, params_.type == TransportType::TCP ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (socketFd_ < 0) {
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::ConnectionFailed, "failed to create socket");
    }
    const int flags = fcntl(socketFd_, F_GETFL, 0);
    if (flags < 0 || fcntl(socketFd_, F_SETFL, flags | O_NONBLOCK) < 0) {
      closeSocket();
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::ConnectionFailed, "failed to set non-blocking socket");
    }

    std::memset(&serverAddr_, 0, sizeof(serverAddr_));
    serverAddr_.sin_family = AF_INET;
    serverAddr_.sin_port = htons(static_cast<uint16_t>(params_.serverPort));
    if (inet_pton(AF_INET, params_.serverIP.c_str(), &serverAddr_.sin_addr) <= 0) {
      closeSocket();
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::InvalidArgument, "invalid server IP: " + params_.serverIP);
    }

    const int rc = ::connect(socketFd_, reinterpret_cast<struct sockaddr*>(&serverAddr_), sizeof(serverAddr_));
    if (rc < 0 && errno != EINPROGRESS) {
      const std::string reason = std::strerror(errno);
      closeSocket();
      state_.store(ConnectionState::Failed, std::memory_order_release);
      return makeError(ErrorCode::ConnectionFailed, "failed to connect to " + params_.serverIP + ":" +
                                                       std::to_string(params_.serverPort) + ": " + reason);
    }
    if (rc < 0) {
      auto wr = waitReady(socketFd_, POLLOUT, end, ErrorCode::ConnectionFailed, ErrorCode::ConnectionFailed);
      if (!wr) {
        closeSocket();
        state_.store(ConnectionState::Failed, std::memory_order_release);
        return wr.error();
      }
      int soError = 0;
      socklen_t len = sizeof(soError);
      if (getsockopt(socketFd_, SOL_SOCKET, SO_ERROR, &soError, &len) < 0 || soError != 0) {
        const std::string reason = std::strerror(soError != 0 ? soError : errno);
        closeSocket();
        state_.store(ConnectionState::Failed, std::memory_order_release);
        return makeError(ErrorCode::ConnectionFailed, "failed to connect to " + params_.serverIP + ":" +
                                                         std::to_string(params_.serverPort) + ": " + reason);
      }
    }

    state_.store(ConnectionState::Connected, std::memory_order_release);
    log::info("SocketTransport opened (" + std::string(params_.type == TransportType::TCP ? "TCP" : "UDP") +
              " -> " + params_.serverIP + ":" + std::to_string(params_.serverPort) + ")");
    return ok();
  }

  Result<void> send(const Packet& packet, Deadline end) {
    if (packet.data.empty()) return ok();
    if (!packetHasValidSocket()) return makeError(ErrorCode::SendFailed, "socket not connected");
    if (cancelled()) return makeError(ErrorCode::Cancelled, "transport cancelled");

    std::size_t written = 0;
    const std::uint8_t* data = packet.data.data();
    const std::size_t total = packet.data.size();
    while (written < total) {
      const ssize_t n = ::send(socketFd_, data + written, total - written, MSG_NOSIGNAL);
      if (n > 0) {
        written += static_cast<std::size_t>(n);
        continue;
      }
      if (n == 0) {
        state_.store(ConnectionState::Disconnected, std::memory_order_release);
        return makeError(ErrorCode::SendFailed, "connection closed by peer");
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        auto wr = waitReady(socketFd_, POLLOUT, end, ErrorCode::SendFailed, ErrorCode::SendFailed);
        if (!wr) {
          if (wr.error().code != ErrorCode::Cancelled) {
            state_.store(ConnectionState::Disconnected, std::memory_order_release);
          }
          return wr.error();
        }
        continue;
      }
      const std::string reason = std::strerror(errno);
      state_.store(ConnectionState::Disconnected, std::memory_order_release);
      return makeError(ErrorCode::SendFailed, reason);
    }
    return ok();
  }

  ConnectionState state() const { return state_.load(std::memory_order_acquire); }

 private:
  bool packetHasValidSocket() const { return socketFd_ >= 0; }

  void closeSocket() {
    if (socketFd_ >= 0) {
      ::close(socketFd_);
      socketFd_ = -1;
    }
  }

  TransportParams params_;
  int socketFd_ = -1;
  struct sockaddr_in serverAddr_ {};
  std::atomic<ConnectionState> state_{ConnectionState::Disconnected};
  std::atomic<bool> cancelRequested_{false};
  int cancelPipe_[2] = {-1, -1};
};

SocketTransport::SocketTransport(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

SocketTransport::~SocketTransport() = default;

Result<std::unique_ptr<SocketTransport>> SocketTransport::create(const TransportParams& params) {
  auto impl = std::make_unique<Impl>(params);
  const Deadline end = std::chrono::steady_clock::now() + kCreateConnectTimeout;
  auto r = impl->connectToServer(end);
  if (!r) return r.error();
  return std::unique_ptr<SocketTransport>(new SocketTransport(std::move(impl)));
}

Result<void> SocketTransport::send(const Packet& packet, Deadline end) { return impl_->send(packet, end); }

Result<void> SocketTransport::reconnect(Deadline end) { return impl_->connectToServer(end); }

void SocketTransport::cancel() noexcept { impl_->cancel(); }

ConnectionState SocketTransport::state() const { return impl_->state(); }

}  // namespace camera_toolkit
