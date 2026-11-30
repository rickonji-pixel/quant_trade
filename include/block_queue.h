#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <ratio>
#include <stdexcept>
#include <utility>
#include <vector>

template <class T>
class BoundedQueue {
   private:
    std::vector<T> buf_;
    const size_t cap_;
    size_t head_ = 0, tail_ = 0, size_ = 0;
    bool closed_ = false;
    mutable std::mutex mut_;
    std::condition_variable not_full_, not_empty_;

   public:
    explicit BoundedQueue(size_t cap) : buf_(cap), cap_(cap) {
        if (cap == 0) {
            throw std::invalid_argument("invalid");
        }
    }

    BoundedQueue(const BoundedQueue& o) = delete;
    BoundedQueue& operator=(const BoundedQueue& o) = delete;

    bool push(T v) {
        std::unique_lock<std::mutex> lk(mut_);

        not_full_.wait(lk, [&] { return size_ < cap_ || closed_; });
        if (closed_) return false;

        buf_[tail_] = std::move(v);
        tail_ = (tail_ + 1) % cap_;
        ++size_;

        lk.unlock();
        not_empty_.notify_one();
        return true;
    }

    bool pop(T& out) {
        std::unique_lock<std::mutex> lk(mut_);
        not_empty_.wait(lk, [&] { return size_ > 0 || closed_; });

        if (size_ <= 0) {
            return false;
        }

        out = buf_[head_];
        head_ = (head_ + 1) % cap_;
        --size_;
        lk.unlock();

        not_full_.notify_one();
        return true;
    }

    bool pop_for(T& out, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(mut_);
        auto deadline = std::chrono::steady_clock::now() + timeout;
        if (!not_empty_.wait_until(lk, deadline, [&] { return size_ > 0 || closed_; })) {
            return false;
        }

        if (size_ == 0) {
            return false;
        }

        out = buf_[head_];
        head_ = (head_ + 1) % cap_;
        --size_;

        lk.unlock();
        not_full_.notify_one();
        return true;
    }

    void close() {
        {
            std::lock_guard<std::mutex> lk(mut_);
            closed_ = true;
        }

        not_empty_.notify_all();
        not_full_.notify_all();
    }
};
