/**
 * @file state_machine.h
 * @brief 轻量线程安全有限状态机
 *
 * 把散落的裸布尔（v4lBufPut_ / connected_ / naluComplete_ ...）收敛为显式、
 * 可校验、可日志的状态转移。非法转移被拒绝并可上报。
 */
#pragma once

#include <functional>
#include <mutex>

namespace camera_toolkit {

/**
 * @brief 通用状态机
 * @tparam State 状态枚举类型
 *
 * 通过一个 guard 谓词 (from,to)->bool 定义合法转移。
 */
template <class State>
class StateMachine {
 public:
  using Guard = std::function<bool(State from, State to)>;

  StateMachine(State initial, Guard guard) : state_(initial), guard_(std::move(guard)) {}

  /** @brief 当前状态 */
  State state() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_;
  }

  bool is(State s) const { return state() == s; }

  /**
   * @brief 尝试转移到目标状态
   * @return true 转移成功；false 表示 guard 拒绝（非法转移）
   */
  bool transition(State to) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!guard_(state_, to)) return false;
    state_ = to;
    return true;
  }

 private:
  mutable std::mutex mutex_;
  State state_;
  Guard guard_;
};

}  // namespace camera_toolkit
