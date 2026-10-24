#include "spsc_queue.h"
#include <iostream>
#include <thread>

int main() {
  SpscQueue<int, 16> queue;

  std::jthread producer([&queue] {
    while (!queue.push(42)) {
      std::this_thread::yield();
    }
  });

  int msg = 0;
  while (!queue.pop(msg)) {
    std::this_thread::yield();
  }

  producer.join();
  if (msg != 42) {
    std::cerr << "msg != 42" << std::endl;
    return 1;
  }

  std::cout << "收到消息" << msg << std::endl;
  return 0;
}
