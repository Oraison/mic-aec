// Lock-free single-producer / single-consumer ring buffer for float samples.
#pragma once
#include <atomic>
#include <cstddef>
#include <vector>

class Ring {
public:
    explicit Ring(size_t capacity_pow2) : buf_(capacity_pow2), mask_(capacity_pow2 - 1) {}

    size_t size() const {
        return w_.load(std::memory_order_acquire) - r_.load(std::memory_order_acquire);
    }
    size_t capacity() const { return buf_.size(); }

    // Producer side. Writes as much as fits; returns frames written.
    size_t write(const float* src, size_t n) {
        size_t w = w_.load(std::memory_order_relaxed);
        size_t r = r_.load(std::memory_order_acquire);
        size_t room = buf_.size() - (w - r);
        if (n > room) n = room;
        for (size_t i = 0; i < n; i++) buf_[(w + i) & mask_] = src[i];
        w_.store(w + n, std::memory_order_release);
        return n;
    }

    // Consumer side. Reads up to n; returns frames read.
    size_t read(float* dst, size_t n) {
        size_t r = r_.load(std::memory_order_relaxed);
        size_t w = w_.load(std::memory_order_acquire);
        size_t avail = w - r;
        if (n > avail) n = avail;
        for (size_t i = 0; i < n; i++) dst[i] = buf_[(r + i) & mask_];
        r_.store(r + n, std::memory_order_release);
        return n;
    }

    // Consumer side. Drops up to n oldest frames.
    size_t skip(size_t n) {
        size_t r = r_.load(std::memory_order_relaxed);
        size_t w = w_.load(std::memory_order_acquire);
        if (n > w - r) n = w - r;
        r_.store(r + n, std::memory_order_release);
        return n;
    }

private:
    std::vector<float> buf_;
    size_t mask_;
    std::atomic<size_t> w_{0}, r_{0};
};
