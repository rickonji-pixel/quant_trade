#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

class ThreadPool {
   private:
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
    bool stop_ = false;

   public:
    explicit ThreadPool(size_t n) {
        if (n == 0) {
            throw std::invalid_argument("n <= 0");
        }
        try {
            for (auto i = 0; i < n; i++) {
                workers_.emplace_back([this] { worker_loop(); });
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> lk(m_);
                stop_ = true;
            }
            cv_.notify_all();
            for (auto& t : workers_) {
                if (t.joinable()) {
                    t.join();
                }
            }
            throw;
        }
    }

    ~ThreadPool() {}

    ThreadPool(const ThreadPool& o) = delete;
    ThreadPool& operator=(const ThreadPool& o) = delete;

    // 提交任务
    template <class F, class... Args>
    auto submit(F&& f, Args&&... args) -> std::future<std::invoke_result_t<F, Args...>> {
        using R = std::invoke_result_t<F, Args>;

        auto pkg = std::make_shared<std::packaged_task<R()>>(
            std::bind(std::forward<F>(f), std::forward<Args>(args)...)
        );

        // std::future<R> fut = pkg
    }

   private:
    void worker_loop() {}
};