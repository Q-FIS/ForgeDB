#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace forge {

template <class T>
class BoundedQueue {
public:
    explicit BoundedQueue(std::size_t capacity);

    bool push(T item);
    bool try_push(T item);
    std::optional<T> pop();
    void close();

    std::size_t size() const;
    std::size_t capacity() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable not_empty_;
    std::condition_variable not_full_;
    std::deque<T> items_;
    std::size_t capacity_;
    bool closed_ = false;
};

template <class T>
BoundedQueue<T>::BoundedQueue(std::size_t capacity) : capacity_(capacity) {
    if (capacity == 0) {
        throw std::invalid_argument("BoundedQueue capacity must be at least one");
    }
}

template <class T>
bool BoundedQueue<T>::push(T item) {
    std::unique_lock<std::mutex> lock(mutex_);
    not_full_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
    if (closed_) return false;
    items_.push_back(std::move(item));
    lock.unlock();
    not_empty_.notify_one();
    return true;
}

template <class T>
bool BoundedQueue<T>::try_push(T item) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_ || items_.size() >= capacity_) return false;
        items_.push_back(std::move(item));
    }
    not_empty_.notify_one();
    return true;
}

template <class T>
std::optional<T> BoundedQueue<T>::pop() {
    std::unique_lock<std::mutex> lock(mutex_);
    not_empty_.wait(lock, [this] { return closed_ || !items_.empty(); });
    if (items_.empty()) return std::nullopt;
    std::optional<T> item(std::in_place, std::move(items_.front()));
    items_.pop_front();
    lock.unlock();
    not_full_.notify_one();
    return item;
}

template <class T>
void BoundedQueue<T>::close() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }
    not_empty_.notify_all();
    not_full_.notify_all();
}

template <class T>
std::size_t BoundedQueue<T>::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.size();
}

template <class T>
std::size_t BoundedQueue<T>::capacity() const {
    return capacity_;
}

}  // namespace forge