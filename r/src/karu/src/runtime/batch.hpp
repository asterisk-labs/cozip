#ifndef KARU_BATCH_HPP
#define KARU_BATCH_HPP

#include "../buffer.hpp"
#include "karu/karu.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>

namespace karu {

class Engine;

// Workers update these independently. They do not synchronize payload access.
struct BatchCounters {
    std::atomic<std::uint64_t> transfers{0};
    std::atomic<std::uint64_t> transfers_finished{0};
    std::atomic<std::uint64_t> requested_bytes{0};
    std::atomic<std::uint64_t> received_bytes{0};
    std::atomic<std::uint64_t> retries{0};
    std::atomic<std::uint64_t> throttled{0};
    std::atomic<std::uint64_t> new_connections{0};
    std::atomic<std::uint64_t> resumed{0};
    std::atomic<std::uint64_t> credential_refreshes{0};

    void add(std::atomic<std::uint64_t>& counter, std::uint64_t value) noexcept {
        counter.fetch_add(value, std::memory_order_relaxed);
    }
};

struct Completion {
    void* tag = nullptr;
    karu_status status = KARU_OK;
    std::uint64_t got = 0;
    void* buffer = nullptr;
    OwnedBuffer owned_buffer;
    std::string detail;

    [[nodiscard]] void* release_buffer() noexcept {
        return owned_buffer ? owned_buffer.release() : buffer;
    }
};

} // namespace karu

struct karu_batch {
    karu_batch();

    karu_batch(const karu_batch&) = delete;
    karu_batch& operator=(const karu_batch&) = delete;

    karu_status next(karu::Completion& out, int timeout_ms);
    void push(karu::Completion completion) noexcept;
    // Moves a node from spare to the end of ready. The caller holds mutex.
    [[nodiscard]] karu::Completion& claim() noexcept;
    void transfer_finished();
    [[nodiscard]] bool is_cancelled() const;
    // An inherited batch has no workers in the child; its mutex may be locked.
    [[nodiscard]] bool inherited() const;

    std::shared_ptr<karu::Engine> owner;
    const int owner_process;
    karu::BatchCounters counters;

    mutable std::mutex mutex;
    std::condition_variable cv;
    // Submit allocates a node for every part, so workers never allocate to
    // deliver, and a node is freed once the caller has read it.
    std::list<karu::Completion> spare;
    std::list<karu::Completion> ready;
    std::size_t pending_parts = 0;
    std::size_t live_transfers = 0;
    std::atomic<bool> cancelled{false};
};

namespace karu {

using BatchCore = ::karu_batch;

} // namespace karu

#endif
