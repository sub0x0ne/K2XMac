#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace kz::darwin {
// An address can hash to the same bucket as an unrelated word. Always
// wake all waiters and recheck the actual word under the bucket lock.
struct WaitBucket { std::mutex mutex; std::condition_variable cv; };
inline WaitBucket& bucket(const void* address) {
    static WaitBucket queues[128];
    return queues[(reinterpret_cast<uintptr_t>(address) >> 2) % 128];
}
template<class Word>
bool wait_word(const void* address, Word& word, uint32_t expected, uint64_t us) {
    auto& q = bucket(address);
    std::unique_lock guard(q.mutex);
    auto changed = [&] { return word.load() != expected; };
    if (us) return q.cv.wait_for(guard, std::chrono::microseconds(us), changed);
    q.cv.wait(guard, changed);
    return true;
}
inline void wake(const void* address) {
    auto& q = bucket(address);
    std::lock_guard guard(q.mutex);
    q.cv.notify_all();
}
} // namespace kz::darwin
