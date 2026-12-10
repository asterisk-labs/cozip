#ifndef KARU_ENGINE_HPP
#define KARU_ENGINE_HPP

#include "../config.hpp"
#include "../request_builder.hpp"
#include "batch.hpp"
#include "curl_types.hpp"
#include "resolver.hpp"
#include "transfer.hpp"
#include "transport.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace karu {

struct Retry {
    std::chrono::steady_clock::time_point due;
    std::unique_ptr<Transfer> transfer;
};

struct CurlShareState {
    std::array<std::mutex, CURL_LOCK_DATA_LAST> locks;
};

// Owned by the I/O thread. Other threads may call curl_multi_wakeup, set
// cancellation_pending or read occupied; transfers arrive through the engine's
// HTTP queue.
struct IoLoop {
    std::uint64_t bit = 0;
    std::size_t limit = 0;
    // Slots in use, as last published by the loop. Producers read it to choose
    // a loop; it may lag, so no transfer depends on it.
    std::atomic<std::size_t> occupied{0};
    Multi multi;
    std::thread thread;
    std::mt19937 random;
    std::vector<Easy> easy_pool;
    std::deque<std::unique_ptr<Transfer>> pending;
    std::unordered_map<Transfer*, std::unique_ptr<Transfer>> active;
    std::deque<Retry> retries;
    // Prepared transfers waiting for their host's first lookup; they hold slots.
    std::deque<std::unique_ptr<Transfer>> resolving;
    std::atomic<bool> cancellation_pending{false};
};

class Engine {
  public:
    explicit Engine(ConfigSnapshot config);
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    [[nodiscard]] std::unique_ptr<BatchCore> submit(std::span<const Request> requests,
                                                    const ClientOptions& plan_options,
                                                    karu_status& status);

    void cancel(BatchCore& batch);
    karu_status size_of(const Locator& locator, std::uint64_t& size);
    karu_status object_info(const Locator& locator, std::uint64_t& size, std::string& etag);
    // Stores the first head.size() and the last tail.size() visible bytes, or
    // all of them when the object is shorter.
    karu_status read_ends(const Locator& locator, std::span<std::byte> head,
                          std::span<std::byte> tail, std::uint64_t& size, std::string& etag,
                          transport::RangeStats* stats = nullptr);

  private:
    void io_loop(IoLoop& loop);
    void file_loop();
    void credential_loop();
    // `prepared` resumes a transfer that waited for its host's lookup.
    void start_transfer(IoLoop& loop, std::unique_ptr<Transfer> transfer,
                        bool prepared = false) noexcept;
    // Takes the transfer by reference, so it stays with the caller if building
    // `detail` throws.
    void finish_transfer(std::unique_ptr<Transfer>&& transfer, karu_status status,
                         std::string_view detail = {}) noexcept;
    // Prefixes `context` to `cause` when that text can be allocated, else reports
    // `cause` alone.
    void finish_transfer(std::unique_ptr<Transfer>&& transfer, karu_status status,
                         std::string_view context, std::string_view cause) noexcept;
    void deliver(Transfer& transfer, karu_status status, std::string_view detail) noexcept;
    void discard_transfer(std::unique_ptr<Transfer> transfer) noexcept;
    void discard_cancelled_http(IoLoop& loop);
    // Leaves the transfer with the caller if queueing throws.
    void queue_http(std::unique_ptr<Transfer>&& transfer);
    void take_http(IoLoop& loop);
    static void recycle_handle(IoLoop& loop, Transfer& transfer) noexcept;
    void wake_loops() noexcept;
    static void publish_occupied(IoLoop& loop) noexcept;
    // Wake one loop for queued transfers, never `except`.
    void wake_for_backlog(const IoLoop* except = nullptr) noexcept;
    void wake_idle_loop() noexcept;
    void stop_workers() noexcept;
    [[nodiscard]] Easy take_size_handle();
    void return_size_handle(Easy handle) noexcept;
    [[nodiscard]] std::expected<transport::RangeReply, transport::Failure>
    get_range(const Locator& locator, const transport::ByteRange& range,
              std::span<std::byte> destination, std::string_view if_match);

    std::atomic<bool> stop_{false};
    std::vector<std::thread> file_workers_;
    std::vector<std::thread> credential_workers_;

    RequestBuilder request_builder_;
    ClientOptions options_;
    CurlShareState share_state_;
    Share share_;
    std::vector<std::unique_ptr<IoLoop>> loops_;
    HostResolver resolver_{[this] { wake_loops(); }};
    // Synchronous probes need handles separate from the I/O loops.
    std::mutex size_pool_mutex_;
    std::vector<Easy> size_pool_;

    // Separate waits keep file work from waking credential workers and vice versa.
    std::mutex queue_mutex_;
    std::condition_variable file_cv_;
    std::condition_variable credential_cv_;
    std::deque<std::unique_ptr<Transfer>> file_queue_;
    std::deque<std::unique_ptr<Transfer>> credential_queue_;

    // Shared by all loops; each takes only as many transfers as it can run.
    std::mutex http_mutex_;
    std::deque<std::unique_ptr<Transfer>> http_queue_;
    std::atomic<std::size_t> http_backlog_{0};
    // Bits mark loops about to poll with spare capacity. Producers clear a
    // bit before waking that loop; see wake_idle_loop() and io_loop().
    std::atomic<std::uint64_t> idle_loops_{0};
};

} // namespace karu

#endif
