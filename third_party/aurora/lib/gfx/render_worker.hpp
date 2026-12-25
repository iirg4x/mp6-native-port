#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace aurora::gfx::render_worker {

enum class ItemType : uint8_t {
  BeginFrame,
  EncodePass,
  EndFrame,
  Sync,
  Shutdown,
};

using WorkCallback = std::function<void()>;

struct SyncState {
  std::mutex mutex;
  std::condition_variable cv;
  bool complete = false;
};

struct QueueItem {
  ItemType type = ItemType::Sync;
  uint64_t frameId = 0;
  uint32_t passIndex = 0;
  WorkCallback work;
  std::shared_ptr<SyncState> sync;
};

class BoundedQueue {
public:
  explicit BoundedQueue(size_t capacity);

  bool push(QueueItem item);
  bool try_push(QueueItem item);
  std::optional<QueueItem> pop(bool& closed);
  void close();
  void reset();
  [[nodiscard]] size_t size() const;
  [[nodiscard]] bool has_space() const;

private:
  size_t m_capacity = 0;
  mutable std::mutex m_mutex;
  std::condition_variable m_notEmpty;
  std::condition_variable m_notFull;
  std::deque<QueueItem> m_items;
  bool m_closed = false;
};

class FrameSlotPool {
public:
  explicit FrameSlotPool(size_t slotCount);

  size_t acquire();
  std::optional<size_t> try_acquire();
  void release(size_t slot);
  void reset();
  [[nodiscard]] size_t free_count() const;
  [[nodiscard]] std::optional<size_t> first_free() const;
  [[nodiscard]] bool is_free(size_t slot) const;

private:
  mutable std::mutex m_mutex;
  std::condition_variable m_cv;
  std::vector<bool> m_freeSlots;
};

// Resource progress only: never signal a game-thread admission rollback.
uint64_t progress_version();
void notify_progress();
void wait_for_progress(uint64_t observed, std::chrono::nanoseconds timeout);
bool can_enqueue();

void initialize();
void shutdown();

void enqueue_begin_frame(uint64_t frameId, WorkCallback work);
bool try_enqueue_begin_frame(uint64_t frameId, WorkCallback work);
void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work);
void enqueue_end_frame(uint64_t frameId, WorkCallback work);
void enqueue_work(WorkCallback work);
void synchronize();

bool is_worker_thread() noexcept;
bool is_idle() noexcept;
// [MP6] Waits until `until` on the steady clock, waking within a fraction of a
// millisecond. std::this_thread::sleep_for is a Sleep in whole periods of the
// system timer: up to 15.6 ms when no timer resolution is in force (a window
// in the background, or Windows ignoring timeBeginPeriod for it).
void wait_until(std::chrono::steady_clock::time_point until);

} // namespace aurora::gfx::render_worker
