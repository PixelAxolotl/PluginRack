#pragma once

#include <atomic>

namespace pluginrack {

// An atomic that is copied together with the object it belongs to, so that
// object needs no copy operations of its own. Copy only while no other thread
// uses the object.
template <class T>
struct CopyableAtomic : std::atomic<T> {
    CopyableAtomic(T value = {}) noexcept : std::atomic<T>(value) {}
    CopyableAtomic(const CopyableAtomic& other) noexcept
        : std::atomic<T>(other.load(std::memory_order_relaxed)) {}
    CopyableAtomic& operator=(const CopyableAtomic& other) noexcept {
        this->store(other.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    using std::atomic<T>::operator=;
};

} // namespace pluginrack
