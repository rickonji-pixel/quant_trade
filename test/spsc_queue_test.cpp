#include "spsc_queue.h"
#include "test_support.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

int main() {
  TestChecks checks;
  {
    SpscQueue<int, 4> queue;
    int output = -1;
    checks.check(!queue.pop(output) && output == -1,
                 "空队列不改变输出参数");
    for (int value = 0; value < 4; ++value) {
      checks.check(queue.push(value), "递增计数器版本可使用全部槽位");
    }
    checks.check(!queue.push(99), "队列满时拒绝覆盖未消费消息");
    checks.check(queue.pop(output) && output == 0, "先入先出");
    checks.check(queue.push(4), "消费后可跨数组边界复用槽位");
    for (int expected = 1; expected <= 4; ++expected) {
      checks.check(queue.pop(output) && output == expected,
                   "数组下标绕回后仍保持顺序");
    }
    checks.check(!queue.pop(output), "排空后恢复空状态");
  }

  // 反复绕过数组边界；这不是 size_t 计数器溢出测试。
  {
    SpscQueue<int, 2> queue;
    bool ordered = true;
    for (int base = 0; base < 20'000; base += 2) {
      int first = -1;
      int second = -1;
      if (!queue.push(base) || !queue.push(base + 1) || queue.push(-1) ||
          !queue.pop(first) || !queue.pop(second) ||
          first != base || second != base + 1) {
        ordered = false;
        break;
      }
    }
    checks.check(ordered, "反复满空切换和槽位复用保持顺序");
  }

  // 一个线程写，一个线程读。验证完整消息、顺序和总数，不测性能。
  {
    struct Message {
      std::uint64_t sequence;
      std::uint64_t inverse;
      std::uint64_t repeated;
    };
    SpscQueue<Message, 16> queue;
    constexpr std::uint64_t count = 200'000;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(20);
    std::atomic<bool> failed{false};
    std::uint64_t produced = 0;
    std::uint64_t consumed = 0;

    const auto should_stop = [&](std::stop_token stop) {
      if (stop.stop_requested() || failed.load(std::memory_order_relaxed)) {
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        failed.store(true, std::memory_order_relaxed);
        return true;
      }
      return false;
    };

    std::jthread producer([&](std::stop_token stop) {
      for (std::uint64_t sequence = 0; sequence < count; ++sequence) {
        const Message message{sequence, ~sequence, sequence};
        while (!queue.push(message)) {
          if (should_stop(stop)) {
            return;
          }
          std::this_thread::yield();
        }
        ++produced;
      }
    });
    std::jthread consumer([&](std::stop_token stop) {
      for (std::uint64_t expected = 0; expected < count; ++expected) {
        Message message{};
        while (!queue.pop(message)) {
          if (should_stop(stop)) {
            return;
          }
          std::this_thread::yield();
        }
        if (message.sequence != expected || message.inverse != ~expected ||
            message.repeated != expected) {
          failed.store(true, std::memory_order_relaxed);
          return;
        }
        ++consumed;
      }
    });
    producer.join();
    consumer.join();
    checks.check(!failed.load() && produced == count && consumed == count,
                 "双线程传递二十万条消息，无丢失、重复、乱序或字段撕裂");
    Message remaining{};
    checks.check(!queue.pop(remaining), "双线程传递后队列完全排空");
  }
  return checks.finish();
}
