// Stands in for the std::priority_queue of DXC's scalarrepl-param-hlsl: C++ leaves the order of equal entries to the library, and libc++ picks another one than MSVC.
#pragma once
#include <cstddef>
#include <utility>
#include <vector>

template <typename T, typename Less>
class JageSizeQueue {
public:
    explicit JageSizeQueue(Less less) : less_(std::move(less)) {}
    bool empty() const { return heap_.empty(); }
    T top() const { return heap_.front(); }
    void push(T value) {
        heap_.push_back(value);
        rise(heap_.size() - 1, value);
    }
    void pop() {
        const T last = heap_.back();
        heap_.pop_back();
        if (heap_.empty()) return;
        std::size_t hole = 0;
        // of two equal children the right one, as MSVC and libstdc++ do
        for (std::size_t child = 2; child <= heap_.size(); child = 2 * hole + 2) {
            if (child == heap_.size() || less_(heap_[child], heap_[child - 1])) --child;
            heap_[hole] = heap_[child];
            hole = child;
        }
        rise(hole, last);
    }

private:
    void rise(std::size_t hole, T value) {
        for (; hole > 0 && less_(heap_[(hole - 1) / 2], value); hole = (hole - 1) / 2) heap_[hole] = heap_[(hole - 1) / 2];
        heap_[hole] = value;
    }
    std::vector<T> heap_;
    Less less_;
};
