#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace emboss {

// Pool of equally sized RGBA frame buffers. Frames hand the buffer to the core;
// when the last shared_ptr is released the buffer returns to the pool instead of
// being freed. Allocate the pool with std::make_shared (acquire() uses
// shared_from_this so a frame can never outlive its pool).
class FrameBufferPool : public std::enable_shared_from_this<FrameBufferPool> {
public:
    explicit FrameBufferPool(size_t bytes) : bytes_(bytes) {}
    ~FrameBufferPool() {
        for (std::vector<uint8_t>* buffer : free_) delete buffer;
    }
    FrameBufferPool(const FrameBufferPool&) = delete;
    FrameBufferPool& operator=(const FrameBufferPool&) = delete;

    std::shared_ptr<std::vector<uint8_t>> acquire() {
        std::vector<uint8_t>* buffer = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!free_.empty()) {
                buffer = free_.back();
                free_.pop_back();
            }
        }
        if (!buffer) buffer = new std::vector<uint8_t>(bytes_);
        std::shared_ptr<FrameBufferPool> pool = shared_from_this();
        return std::shared_ptr<std::vector<uint8_t>>(
            buffer, [pool](std::vector<uint8_t>* released) { pool->release(released); });
    }

    size_t bytes() const { return bytes_; }

private:
    void release(std::vector<uint8_t>* buffer) {
        std::lock_guard<std::mutex> lock(mutex_);
        free_.push_back(buffer);
    }

    const size_t bytes_;
    std::mutex mutex_;
    std::vector<std::vector<uint8_t>*> free_;
};

}  // namespace emboss
