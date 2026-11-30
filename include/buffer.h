#pragma once

#include <cstddef>
#include <cstring>
#include <utility>

class Buffer {
   public:
    Buffer(std::size_t size) : size_(size), buf_(new char[size]) {}

    Buffer(const Buffer& other) {
        size_ = other.size_;
        if (size_ == 0) {
            buf_ = nullptr;
        } else {
            buf_ = new char[size_];
            std::memcpy(buf_, other.buf_, size_);
        }
    }

    ~Buffer() { delete[] buf_; }

    Buffer& operator=(const Buffer& other) {
        if (&other == this) {
            return *this;
        }

        size_ = other.size_;
        delete[] buf_;
        if (size_ == 0) {
            buf_ = nullptr;
        } else {
            buf_ = new char[size_];
            std::memcpy(buf_, other.buf_, size_);
        }

        return *this;
    }

    Buffer(Buffer&& other) {
        size_ = other.size_;
        buf_ = other.buf_;

        other.buf_ = nullptr;
        other.size_ = 0;
    }

    Buffer& operator=(Buffer&& other) {
        if (&other == this) {
            return *this;
        }

        size_ = other.size_;
        delete[] buf_;
        buf_ = other.buf_;

        other.buf_ = nullptr;
        other.size_ = 0;

        return *this;
    }

   private:
    std::size_t size_{};
    char* buf_{};
};

template <typename T>
class DynamicBuffer {
    T* data_ = nullptr;
    size_t size_ = 0;
    size_t cap_ = 0;

    static T* raw_alloc(size_t n) { return static_cast<T*>(::operator new(n * sizeof(T))); }

    static void raw_free(T* p) noexcept { ::operator delete(p); }

   public:
    DynamicBuffer() noexcept = default;

    explicit DynamicBuffer(size_t n) : data_(n ? raw_alloc(n) : nullptr), size_(n), cap_(n) {
        size_t i = 0;
        try {
            for (; i < n; i++) new (data_ + i) T();
        } catch (...) {
            for (auto j = 0; j < i; j++) {
                data_[j].~T();
            }
            raw_free(data_);
            throw;
        }
    }

    ~DynamicBuffer() {
        for (auto i = 0; i < size_; i++) data_[i].~T();
        raw_free(data_);
    }

    DynamicBuffer(const DynamicBuffer& other)
        : data_(other.cap_ ? raw_alloc(other.cap_) : nullptr),
          size_(other.size_),
          cap_(other.cap_) {
        size_t i = 0;
        try {
            for (; i < other.size_; i++) {
                new (data_ + i) T(other.data_[i]);
            }
        } catch (...) {
            for (auto j = 0; j < i; j++) {
                data_[j].~T();
            }
            ::operator delete(data_);
            throw;
        }
    }

    DynamicBuffer(DynamicBuffer&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) {
        o.data_ = nullptr;
        o.size_ = 0;
        o.cap_ = 0;
    }

    DynamicBuffer& operator=(const DynamicBuffer& o) {
        if (this == &o) {
            return *this;
        }

        DynamicBuffer tmp(o);
        swap(*this, tmp);

        // for (auto i = 0; i < size_; i++) data_[i].~T();
        // raw_free(data_);

        // data_ = o.cap_ ? static_cast<T*>(::operator new(o.cap_ * sizeof(T))) : nullptr;
        // size_ = o.size_;
        // cap_ = o.cap_;

        // size_t i = 0;
        // try {
        //     for (i = 0; i < size_; i++) {
        //         new (data_ + i) T(o.data_[i]);
        //     }
        // } catch (...) {
        //     for (auto j = 0; j < i; j++) {
        //         data_[j].~T();
        //     }
        //     ::operator delete(data_);
        //     throw;
        // }

        return *this;
    }

    DynamicBuffer& operator=(DynamicBuffer&& o) {
        if (this == &o) {
            return *this;
        }

        for (auto i = 0; i < size_; i++) data_[i].~T();
        raw_free(data_);

        size_ = o.size_;
        cap_ = o.cap_;
        data_ = o.data_;

        o.size_ = o.cap_ = 0;
        o.data_ = nullptr;

        return *this;
    }

    friend void swap(DynamicBuffer& a, DynamicBuffer& b) {
        using std::swap;
        swap(a.data_, b.data_);
        swap(a.size_, b.size_);
        swap(a.cap_, b.cap_);
    }

    void reverse(size_t n) {
        if (n <= cap_) {
            return;
        }

        T* np = raw_alloc(n);
        size_t i = 0;
        try {
            for (; i < size_; i++) {
                new (np + i) T(std::move_if_noexcept(data_[i]));
            }
        } catch (...) {
            for (auto j = 0; j < i; j++) {
                np[j].~T();
            }
            raw_free(np);
            throw;
        }

        for (auto j = 0; j < size_; j++) {
            data_[j].~T();
        }
        raw_free(data_);
        data_ = np;
        cap_ = n;
    }

    void push_back(const T& v) {
        if (size_ == cap_) {
            reverse(cap_ ? cap_ * 2 : 1);
        }

        new (data_ + size_) T(v);
        size_++;
    }

    void push_back(T&& v) {
        if (size_ == cap_) {
            reverse(cap_ ? cap_ * 2 : 1);
        }

        new (data_ + size_) T(std::move_if_noexcept(v));
        ++size_;
    }

    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return cap_; }
    bool empty() const noexcept { return size_ == 0; }

    T& operator[](size_t i) { return data_[i]; }
    const T& operator[](size_t i) const { return data_[i]; }

    T* data() noexcept { return data_; }
    const T* data() const noexcept { return data_; }
};
