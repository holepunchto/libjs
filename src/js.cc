#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <queue>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <utf.h>
#include <uv.h>

#include <v8-external-memory-accounter.h>
#include <v8-fast-api-calls.h>
#include <v8-inspector.h>
#include <v8.h>

#include "../include/js.h"

using namespace v8;
using namespace v8_inspector;

typedef struct js_unhandled_promise_s js_unhandled_promise_t;
typedef struct js_callback_s js_callback_t;
typedef struct js_typed_callback_s js_typed_callback_t;
typedef struct js_deleter_s js_deleter_t;
typedef struct js_finalizer_s js_finalizer_t;
template <typename T>
struct js_binding_callbacks_s;
typedef struct js_binding_callbacks_s<js_callback_t> js_function_callbacks_t;
typedef struct js_binding_callbacks_s<js_finalizer_t> js_finalizer_callbacks_t;
typedef struct js_binding_state_s js_binding_state_t;
typedef struct js_snapshot_state_s js_snapshot_state_t;
typedef struct js_delegate_s js_delegate_t;
typedef struct js_tracing_controller_s js_tracing_controller_t;
typedef struct js_task_handle_s js_task_handle_t;
typedef struct js_delayed_task_handle_s js_delayed_task_handle_t;
typedef struct js_idle_task_handle_s js_idle_task_handle_t;
typedef struct js_idle_task_s js_idle_task_t;
typedef struct js_task_runner_s js_task_runner_t;
typedef struct js_job_state_s js_job_state_t;
typedef struct js_job_handle_s js_job_handle_t;
typedef struct js_worker_s js_worker_t;
typedef struct js_heap_s js_heap_t;
typedef struct js_allocator_s js_allocator_t;
typedef struct js_teardown_queue_s js_teardown_queue_t;
typedef struct js_inspector_client_s js_inspector_client_t;
typedef struct js_inspector_channel_s js_inspector_channel_t;
typedef struct js_handle_scope_slot_s js_handle_scope_slot_t;
typedef struct js_isolate_scope_s js_isolate_scope_t;
typedef struct js_idle_window_s js_idle_window_t;
typedef struct js_env_scope_s js_env_scope_t;
typedef struct js_env_scope_options_s js_env_scope_options_t;
typedef struct js_microtask_s js_microtask_t;
typedef struct js_allocations_s js_allocations_t;

template <typename T, uint32_t S = 4>
struct js_segment_array_s;

template <typename T, uint32_t S = 4>
using js_segment_array_t = js_segment_array_s<T, S>;

typedef enum {
  js_task_nestable,
  js_task_non_nestable,
} js_task_nestability_t;

typedef enum {
  js_return_type,
  js_argument_type,
} js_type_position_t;

namespace {

// As V8 local handles are, by design, just a pointer to an allocation, we can
// treat them as pointers to the opaque `js_value_t` type.

static_assert(sizeof(Local<Value>) == sizeof(js_value_t *));

static inline Local<Value>
js_to_local(js_value_t *value) {
  return *reinterpret_cast<Local<Value> *>(&value);
}

template <typename T>
static inline Local<T>
js_to_local(js_value_t *value) {
  return js_to_local(value).As<T>();
}

static inline js_value_t *
js_from_local(Local<Value> local) {
  return *reinterpret_cast<js_value_t **>(&local);
}

} // namespace

namespace {

static const ExternalPointerTypeTag js_external_type_tag = kFastAPIPointerTag;

static const EmbedderDataTypeTag js_delegate_type_tag = 1;

static StartupData
js_serialize_internal_field(Local<Object> holder, int index, void *data);

static void
js_deserialize_internal_field(Local<Object> holder, int index, StartupData payload, void *data);

} // namespace

// A segment array holds its elements in a series of segments of geometrically
// increasing size. Elements never move once allocated and so may be referenced
// directly for as long as they live, while the array itself still grows in
// amortized constant time.
//
// https://danielchasehooper.com/posts/segment_array/
template <typename T, uint32_t S>
struct js_segment_array_s {
  // Elements are stored without a header of their own. A free element lends its
  // storage to the link to the next free element, and whether an element is
  // live is held in a bitmap allocated alongside the segment holding it.
  static_assert(sizeof(T) >= sizeof(void *), "Element must be able to hold a free list link");
  static_assert(alignof(T) >= alignof(void *), "Element must be aligned for a free list link");
  static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__, "Element must not be overaligned");

  struct slot_t {
    alignas(T) unsigned char value[sizeof(T)];
  };

  static_assert(sizeof(slot_t) == sizeof(T), "Element must be stored without padding");

  static constexpr uint32_t segment_len = 1 << S;
  static constexpr uint32_t segments_len = 32 - S;

  slot_t *segments[segments_len];
  uint32_t segments_used;
  uint32_t len;
  slot_t *available;

  js_segment_array_s()
      : segments(),
        segments_used(0),
        len(0),
        available(nullptr) {}

  js_segment_array_s(const js_segment_array_s &) = delete;

  ~js_segment_array_s() {
    clear();

    for (uint32_t segment = 0; segment < segments_used; segment++) {
      ::operator delete(segments[segment]);
    }
  }

  js_segment_array_s &
  operator=(const js_segment_array_s &) = delete;

  template <typename... Args>
  T *
  alloc(Args &&...args) {
    slot_t *slot;
    uint32_t i;

    if (available == nullptr) {
      i = len++;
      slot = reserve(i);
    } else {
      slot = available;
      i = index_of(slot);

      available = link(slot);
    }

    // Taken live before the element is constructed, as constructing it may
    // allocate with the engine and so collect, and a sweep that did not see the
    // slot as live could release the segment holding it.
    set_live(i, true);

    return new (slot->value) T(std::forward<Args>(args)...);
  }

  void
  free(T *value) {
    auto slot = reinterpret_cast<slot_t *>(value);

    auto i = index_of(slot);

    assert(is_live(i));

    value->~T();

    set_live(i, false);

    link(slot) = available;

    available = slot;
  }

  // Destroys every element still live, in reverse order of allocation so that
  // elements whose destruction must observe a stack discipline are destroyed
  // in the order they would have been by hand. An element stays live until its
  // destructor returns, as it would when freed, so that a destructor may itself
  // allocate or free elements. Those it allocates are picked up by another
  // sweep.
  void
  clear() {
    bool swept;

    do {
      swept = false;

      for (auto i = len; i-- > 0;) {
        if (!is_live(i)) continue;

        std::launder(reinterpret_cast<T *>(at(i)->value))->~T();

        set_live(i, false);

        swept = true;
      }
    } while (swept);

    len = 0;

    available = nullptr;
  }

  template <typename F>
  void
  each(F fn) {
    for (uint32_t i = 0; i < len; i++) {
      if (is_live(i)) fn(std::launder(reinterpret_cast<T *>(at(i)->value)));
    }
  }

  // The array may instead be used as a stack, adding and removing elements at its
  // end. This must not be mixed with alloc() and free().
  template <typename... Args>
  T *
  push(Args &&...args) {
    auto i = len++;

    auto slot = reserve(i);

    set_live(i, true);

    return new (slot->value) T(std::forward<Args>(args)...);
  }

  T *
  top() {
    if (len == 0) return nullptr;

    return std::launder(reinterpret_cast<T *>(at(len - 1)->value));
  }

  void
  pop() {
    assert(len > 0);

    top()->~T();

    set_live(--len, false);
  }

  // Releases the segments at the end of the array that hold no live element.
  // Elements that are still live do not move, so pointers to them remain valid,
  // but the free list is rebuilt as it may have held elements in the segments
  // being released.
  void
  shrink() {
    auto end = live_end();

    auto used = end == 0 ? 0 : segment_of(end - 1) + 1;

    if (used == segments_used) return;

    len = end;

    while (segments_used > used) {
      auto segment = --segments_used;

      ::operator delete(segments[segment]);

      segments[segment] = nullptr;
    }

    available = nullptr;

    // Threaded back to front so that the lowest element is handed out first.
    for (auto i = len; i-- > 0;) {
      if (is_live(i)) continue;

      auto slot = at(i);

      link(slot) = available;

      available = slot;
    }
  }

private:
  // The index just past the last live element, or zero if none are live.
  uint32_t
  live_end() {
    for (auto segment = segments_used; segment-- > 0;) {
      auto bits = bitmap(segment);

      for (auto byte = (segment_slots(segment) + 7) / 8; byte-- > 0;) {
        if (bits[byte] == 0) continue;

        return segment_base(segment) + byte * 8 + uint32_t(std::bit_width(bits[byte]));
      }
    }

    return 0;
  }

  static slot_t *&
  link(slot_t *slot) {
    return *reinterpret_cast<slot_t **>(slot->value);
  }

  static uint32_t
  segment_of(uint32_t i) {
    return uint32_t(std::bit_width((i >> S) + 1)) - 1;
  }

  static uint32_t
  segment_slots(uint32_t segment) {
    return segment_len << segment;
  }

  // The index the segment starts at, being the total size of those before it.
  static uint32_t
  segment_base(uint32_t segment) {
    return segment_slots(segment) - segment_len;
  }

  static size_t
  segment_bytes(uint32_t segment) {
    auto slots = size_t(segment_slots(segment));

    return slots * sizeof(slot_t) + (slots + 7) / 8;
  }

  uint8_t *
  bitmap(uint32_t segment) {
    return reinterpret_cast<uint8_t *>(segments[segment]) + size_t(segment_slots(segment)) * sizeof(slot_t);
  }

  bool
  is_live(uint32_t i) {
    auto segment = segment_of(i);
    auto offset = i - segment_base(segment);

    return bitmap(segment)[offset / 8] & (1 << (offset % 8));
  }

  void
  set_live(uint32_t i, bool live) {
    auto segment = segment_of(i);
    auto offset = i - segment_base(segment);

    auto &byte = bitmap(segment)[offset / 8];

    if (live) byte |= uint8_t(1 << (offset % 8));
    else byte &= uint8_t(~(1 << (offset % 8)));
  }

  slot_t *
  at(uint32_t i) {
    auto segment = segment_of(i);

    return &segments[segment][i - segment_base(segment)];
  }

  slot_t *
  reserve(uint32_t i) {
    auto segment = segment_of(i);

    if (segment == segments_used) {
      auto slots = size_t(segment_slots(segment));

      segments[segment] = reinterpret_cast<slot_t *>(::operator new(segment_bytes(segment)));

      segments_used++;

      memset(bitmap(segment), 0, (slots + 7) / 8);
    }

    return at(i);
  }

  uint32_t
  index_of(slot_t *slot) {
    auto address = reinterpret_cast<uintptr_t>(slot);

    // Half of all slots belong to the last segment, so searching from the back
    // settles on the right one in around two steps.
    for (auto segment = segments_used; segment-- > 0;) {
      auto offset = (address - reinterpret_cast<uintptr_t>(segments[segment])) / sizeof(slot_t);

      if (offset < segment_slots(segment)) return segment_base(segment) + uint32_t(offset);
    }

    abort();
  }
};

struct js_tracing_controller_s : public TracingController {
private: // V8 embedder API
};

using js_task_completion_cb = std::function<void()>;

struct js_task_handle_s {
  TaskPriority priority;
  std::unique_ptr<Task> task;
  js_task_nestability_t nestability;
  js_task_completion_cb on_completion;

  js_task_handle_s(TaskPriority priority, std::unique_ptr<Task> task, js_task_nestability_t nestability)
      : priority(priority),
        task(std::move(task)),
        nestability(nestability),
        on_completion() {}

  js_task_handle_s(const js_task_handle_s &) = delete;

  js_task_handle_s(js_task_handle_s &&) = default;

  js_task_handle_s &
  operator=(const js_task_handle_s &) = delete;

  js_task_handle_s &
  operator=(js_task_handle_s &&) = default;

  void
  run() {
    task->Run();

    if (on_completion) on_completion();
  }
};

struct js_delayed_task_handle_s : js_task_handle_t {
  uint64_t expiry;

  js_delayed_task_handle_s(TaskPriority priority, std::unique_ptr<Task> task, js_task_nestability_t nestability, uint64_t expiry)
      : js_task_handle_t(priority, std::move(task), nestability),
        expiry(expiry) {}

  friend bool
  operator<(const js_delayed_task_handle_t &a, const js_delayed_task_handle_t &b) {
    return a.expiry > b.expiry;
  }
};

struct js_idle_task_handle_s {
  std::unique_ptr<IdleTask> task;
  js_task_completion_cb on_completion;

  js_idle_task_handle_s(std::unique_ptr<IdleTask> task)
      : task(std::move(task)),
        on_completion() {}

  js_idle_task_handle_s(const js_idle_task_handle_s &) = delete;

  js_idle_task_handle_s(js_idle_task_handle_s &&) = default;

  js_idle_task_handle_s &
  operator=(const js_idle_task_handle_s &) = delete;

  js_idle_task_handle_s &
  operator=(js_idle_task_handle_s &&) = default;

  void
  run(double deadline) {
    task->Run(deadline);

    if (on_completion) on_completion();
  }
};

// The time budget, in seconds, granted to idle tasks when the loop is otherwise
// idle and no delayed task constrains the deadline sooner. This is a heuristic
// that lets background work such as incremental garbage collection make
// progress without monopolising the thread.
static const double js_idle_task_budget = 0.05;

struct js_idle_task_s : public Task {
  std::unique_ptr<IdleTask> task;
  double deadline;

  js_idle_task_s(std::unique_ptr<IdleTask> task, double deadline)
      : task(std::move(task)),
        deadline(deadline) {}

private: // V8 embedder API
  void
  Run() override {
    task->Run(deadline);
  }
};

struct js_task_runner_s : public TaskRunner {
  uv_loop_t *loop;
  uv_timer_t timer;
  uv_async_t async;
  uv_idle_t ready;

  int active_handles;

  // Whether the tasks of this runner may only be run by the thread that drives
  // the loop, in which case that thread has to be kept awake for them rather
  // than merely kept from exiting.
  bool exclusive;

  // The thread that last drove the loop. Liveness is held by loop handles,
  // which only that thread may touch, so work queued from anywhere else wakes
  // the loop and leaves it to settle liveness itself.
  uv_thread_t thread;

  // Keep a cyclic reference to the task runner itself that we'll only reset
  // once its handles have fully closed.
  std::shared_ptr<js_task_runner_t> self;

  std::deque<js_task_handle_t> tasks;
  std::priority_queue<js_delayed_task_handle_t> delayed_tasks;
  std::queue<js_idle_task_handle_t> idle_tasks;

  uint32_t depth;
  uint32_t outstanding;
  uint32_t disposable;

  bool closed;
  bool idling;

  std::mutex lock;
  std::condition_variable available;
  std::condition_variable drained;

  js_task_runner_s(uv_loop_t *loop, bool exclusive)
      : loop(loop),
        timer(),
        async(),
        ready(),
        active_handles(3),
        exclusive(exclusive),
        thread(uv_thread_self()),
        self(),
        tasks(),
        delayed_tasks(),
        idle_tasks(),
        depth(0),
        outstanding(0),
        disposable(0),
        closed(false),
        idling(false),
        lock(),
        available(),
        drained() {
    int err;

    err = uv_timer_init(loop, &timer);
    assert(err == 0);

    timer.data = this;

    // The async handle is what holds the loop open while there is work
    // outstanding, as well as what wakes it when that work comes from another
    // thread. It starts out holding the loop open so that work queued before
    // the loop is ever run isn't lost, and is settled from then on by whichever
    // thread drives it.
    err = uv_async_init(loop, &async, on_async);
    assert(err == 0);

    async.data = this;

    err = uv_idle_init(loop, &ready);
    assert(err == 0);

    ready.data = this;

    // The ready handle is started only to keep the loop from blocking, and so
    // must never hold it open on its own.
    uv_unref(reinterpret_cast<uv_handle_t *>(&ready));
  }

  js_task_runner_s(const js_task_runner_s &) = delete;

  js_task_runner_s &
  operator=(const js_task_runner_s &) = delete;

  void
  close() {
    std::unique_lock guard(lock);

    closed = true;

    // Cancel any outstanding tasks by dropping them. Tasks that are already
    // in-flight on a worker thread aren't tracked here and will run to
    // completion, but anything still queued is discarded.
    tasks.clear();

    while (!delayed_tasks.empty())
      delayed_tasks.pop();

    while (!idle_tasks.empty())
      idle_tasks.pop();

    // Wake any threads waiting for a task or for the queues to drain. They all
    // observe `closed` and so will stop waiting regardless of the outstanding
    // count, which we intentionally leave untouched for in-flight tasks.
    available.notify_all();
    drained.notify_all();

    uv_close(reinterpret_cast<uv_handle_t *>(&timer), on_handle_close);

    uv_close(reinterpret_cast<uv_handle_t *>(&async), on_handle_close);

    uv_close(reinterpret_cast<uv_handle_t *>(&ready), on_handle_close);
  }

  uint64_t
  now() {
    return uv_hrtime();
  }

  // Settle liveness on behalf of the thread that drives the loop, taking
  // ownership of the handles in the process. Only ever called from the loop's
  // own callbacks.
  void
  settle() {
    std::unique_lock guard(lock);

    thread = uv_thread_self();

    update(guard);
  }

  void
  push_task(js_task_handle_t &&task) {
    int err;

    std::unique_lock guard(lock);

    if (closed) return;

    outstanding++;

    task.on_completion = [this] { on_completion(); };

    tasks.push_back(std::move(task));

    available.notify_one();

    err = uv_async_send(&async);
    assert(err == 0);

    update_maybe(guard);
  }

  void
  push_task(js_delayed_task_handle_t &&task) {
    int err;

    std::unique_lock guard(lock);

    if (closed) return;

    outstanding++;

    // Tasks that are not user blocking are safe to dispose if all other tasks
    // have finished.
    auto is_disposable = task.priority != TaskPriority::kUserBlocking;

    if (is_disposable) disposable++;

    task.on_completion = [this, is_disposable] { on_completion(is_disposable); };

    delayed_tasks.push(std::move(task));

    if (driving(guard)) return update(guard);

    // The timer that delayed tasks expire on may only be armed by the loop
    // thread, so wake the loop and leave it to arm the timer itself.
    err = uv_async_send(&async);
    assert(err == 0);
  }

  void
  push_task(js_idle_task_handle_t &&task) {
    std::unique_lock guard(lock);

    if (closed) return;

    outstanding++;

    // Idle tasks only run when the loop is otherwise idle, so like best-effort
    // delayed tasks they must not keep the loop alive or block draining; account
    // for them as disposable.
    disposable++;

    task.on_completion = [this] { on_completion(true); };

    idle_tasks.push(std::move(task));

    update_maybe(guard);
  }

  std::optional<js_task_handle_t>
  pop_task() {
    std::unique_lock guard(lock);

    return pop_task(guard);
  }

  std::optional<js_task_handle_t>
  pop_task_wait() {
    std::unique_lock guard(lock);

    auto task = pop_task(guard);

    if (task) return task;

    while (!closed && !can_pop_task(guard)) {
      available.wait(guard);
    }

    return pop_task(guard);
  }

  void
  move_expired_tasks() {
    int err;

    std::unique_lock guard(lock);

    while (!delayed_tasks.empty()) {
      auto const &task = delayed_tasks.top();

      if (task.expiry > now()) break;

      tasks.push_back(std::move(const_cast<js_delayed_task_handle_t &>(task)));

      delayed_tasks.pop();

      available.notify_one();

      if (closed) continue;

      err = uv_async_send(&async);
      assert(err == 0);
    }

    adjust_timer(guard);

    update_maybe(guard);
  }

  void
  drain() {
    std::unique_lock guard(lock);

    while (!closed && outstanding > disposable) {
      drained.wait(guard);
    }
  }

  void
  set_idling(bool value) {
    std::unique_lock guard(lock);

    idling = value;
  }

private:
  bool
  driving(const std::unique_lock<std::mutex> &) {
    auto self = uv_thread_self();

    return uv_thread_equal(&thread, &self);
  }

  // Hold the loop open for as long as there is work outstanding, including
  // work that a worker thread has already claimed, and keep it from blocking
  // while there is work that only the loop thread can run. Both are handle
  // operations, so this may only be called from the thread driving the loop.
  void
  update(const std::unique_lock<std::mutex> &guard) {
    int err;

    if (closed) return;

    auto handle = reinterpret_cast<uv_handle_t *>(&async);

    if (outstanding > disposable) uv_ref(handle);
    else uv_unref(handle);

    if (!exclusive) return;

    if (can_pop_task(guard)) err = uv_idle_start(&ready, on_ready);
    else err = uv_idle_stop(&ready);

    assert(err == 0);
  }

  // Liveness has to be settled as work is queued rather than once the loop
  // comes back around, as the loop runs timers after everything else and so
  // offers nowhere to observe what their callbacks queued.
  void
  update_maybe(const std::unique_lock<std::mutex> &guard) {
    if (driving(guard)) update(guard);
  }

  std::optional<js_task_handle_t>
  pop_task(const std::unique_lock<std::mutex> &) {
    auto task = tasks.begin();

    while (task != tasks.end()) {
      if (depth == 0 || task->nestability == js_task_nestable) break;
      else task++;
    }

    if (task == tasks.end()) {
      // If we're idling and there are no runnable tasks left, fall back to an
      // idle task if one is available, wrapping it so that it runs with a
      // deadline derived from the next delayed task.
      if (idling && depth == 0 && !idle_tasks.empty()) {
        auto idle = std::move(idle_tasks.front());

        idle_tasks.pop();

        auto value = js_task_handle_t(
          TaskPriority::kBestEffort,
          std::make_unique<js_idle_task_t>(std::move(idle.task), idle_deadline()),
          js_task_non_nestable
        );

        // Preserve the completion callback so the outstanding count is still
        // decremented once the idle task has run.
        value.on_completion = std::move(idle.on_completion);

        return std::move(value);
      }

      return std::nullopt;
    }

    auto value = std::move(const_cast<js_task_handle_t &>(*task));

    tasks.erase(task);

    return std::move(value);
  }

  double
  idle_deadline() {
    auto deadline = double(now()) / 1e9 + js_idle_task_budget;

    if (!delayed_tasks.empty()) {
      deadline = std::min(deadline, double(delayed_tasks.top().expiry) / 1e9);
    }

    return deadline;
  }

  bool
  can_pop_task(const std::unique_lock<std::mutex> &) {
    if (depth == 0) return !tasks.empty();

    for (auto task = tasks.begin(); task != tasks.end(); task++) {
      if (task->nestability == js_task_nestable) return true;
    }

    return false;
  }

  void
  adjust_timer(const std::unique_lock<std::mutex> &) {
    int err;

    if (closed) return;

    if (delayed_tasks.empty()) {
      err = uv_timer_stop(&timer);
      assert(err == 0);
    } else {
      auto const &task = delayed_tasks.top();

      auto n = now();

      auto timeout = task.expiry > n ? (task.expiry - n) / 1000000 : 0;

      err = uv_timer_start(&timer, on_timer, timeout, 0);
      assert(err == 0);

      // Don't let the timer keep the loop alive if all outstanding tasks are
      // disposable.
      if (outstanding == disposable) {
        uv_unref(reinterpret_cast<uv_handle_t *>(&timer));
      }
    }
  }

  void
  on_completion(bool is_disposable = false) {
    int err;

    std::unique_lock guard(lock);

    if (is_disposable) disposable--;

    if (--outstanding <= disposable) {
      drained.notify_all();

      // A worker thread must not touch the loop's handles, so wake the loop
      // and leave it to observe that nothing is outstanding any more.
      if (!closed && !driving(guard)) {
        err = uv_async_send(&async);
        assert(err == 0);
      }
    }

    update_maybe(guard);
  }

  static void
  on_timer(uv_timer_t *handle) {
    auto tasks = reinterpret_cast<js_task_runner_t *>(handle->data);

    tasks->move_expired_tasks();

    tasks->settle();
  }

  // Nothing is run here. The handle is started only to tell the loop not to
  // block, and the work itself is run before it next would.
  static void
  on_ready(uv_idle_t *handle) {}

  static void
  on_async(uv_async_t *handle) {
    auto tasks = reinterpret_cast<js_task_runner_t *>(handle->data);

    tasks->settle();
  }

  static void
  on_handle_close(uv_handle_t *handle) {
    auto tasks = reinterpret_cast<js_task_runner_t *>(handle->data);

    if (--tasks->active_handles == 0) {
      tasks->self.reset();
    }
  }

private: // V8 embedder API
  void
  PostTaskImpl(std::unique_ptr<Task> task, const SourceLocation &location = SourceLocation::Current()) override {
    push_task(js_task_handle_t(TaskPriority::kBestEffort, std::move(task), js_task_nestable));
  }

  void
  PostNonNestableTaskImpl(std::unique_ptr<Task> task, const SourceLocation &location = SourceLocation::Current()) override {
    push_task(js_task_handle_t(TaskPriority::kUserBlocking, std::move(task), js_task_non_nestable));
  }

  void
  PostDelayedTaskImpl(std::unique_ptr<Task> task, double delay_in_seconds, const SourceLocation &location = SourceLocation::Current()) override {
    auto expiry = now() + uint64_t(delay_in_seconds * 1000000000);

    push_task(js_delayed_task_handle_t(TaskPriority::kBestEffort, std::move(task), js_task_nestable, expiry));
  }

  void
  PostNonNestableDelayedTaskImpl(std::unique_ptr<Task> task, double delay_in_seconds, const SourceLocation &location = SourceLocation::Current()) override {
    auto expiry = now() + uint64_t(delay_in_seconds * 1000000000);

    push_task(js_delayed_task_handle_t(TaskPriority::kUserBlocking, std::move(task), js_task_non_nestable, expiry));
  }

  void
  PostIdleTaskImpl(std::unique_ptr<IdleTask> task, const SourceLocation &location = SourceLocation::Current()) override {
    push_task(js_idle_task_handle_t(std::move(task)));
  }

  bool
  IdleTasksEnabled() override {
    return true;
  }

  bool
  NonNestableTasksEnabled() const override {
    return true;
  }

  bool
  NonNestableDelayedTasksEnabled() const override {
    return true;
  }
};

namespace {

static const auto js_invalid_task_id = uint8_t(-1);

} // namespace

struct js_job_state_s : std::enable_shared_from_this<js_job_state_s> {
  TaskPriority priority;
  std::unique_ptr<JobTask> task;
  std::shared_ptr<js_task_runner_t> task_runner;

  uint8_t available_parallelism;

  uint8_t active_workers;
  uint8_t pending_workers;

  std::atomic<uint64_t> task_ids;

  std::atomic<bool> cancelled;

  std::mutex lock;
  std::condition_variable worker_released;

  js_job_state_s(TaskPriority priority, std::unique_ptr<JobTask> task, std::shared_ptr<js_task_runner_t> task_runner, uint8_t available_parallelism)
      : priority(priority),
        task(std::move(task)),
        task_runner(std::move(task_runner)),
        available_parallelism(std::min<uint8_t>(available_parallelism, 64)),
        active_workers(0),
        pending_workers(0),
        task_ids(0),
        cancelled(false),
        lock(),
        worker_released() {}

  js_job_state_s(const js_job_state_s &) = delete;

  js_job_state_s &
  operator=(const js_job_state_s &) = delete;

  uint8_t
  acquire_task_id() {
    auto task_ids = this->task_ids.load(std::memory_order_relaxed);

    uint8_t task_id;
    bool ok;

    do {
      task_id = std::countr_one(task_ids) & 0xff;

      ok = this->task_ids.compare_exchange_weak(
        task_ids,
        task_ids | (uint64_t(1) << task_id),
        std::memory_order_acquire,
        std::memory_order_relaxed
      );
    } while (!ok);

    return task_id;
  }

  void
  release_task_id(uint8_t task_id) {
    task_ids.fetch_and(~(uint64_t(1) << task_id), std::memory_order_release);
  }

  void
  create_workers() {
    if (cancelled.load(std::memory_order_relaxed)) return;

    std::unique_lock guard(lock);

    auto concurrency = max_concurrency(guard);

    if (concurrency > active_workers + pending_workers) {
      concurrency -= active_workers + pending_workers;

      for (auto i = 0; i < concurrency; i++, pending_workers++) {
        schedule_run();
      }
    }
  }

  void
  join() {
    std::unique_lock guard(lock);

    update_priority(guard, TaskPriority::kUserBlocking);

    available_parallelism = std::min<uint8_t>(available_parallelism + 1, 64);

    active_workers++; // Reserved for the joining thread

    auto concurrency = wait_for_concurrency(guard);

    if (concurrency == 0) {
      active_workers--;

      return;
    }

    if (concurrency > active_workers + pending_workers) {
      concurrency -= active_workers + pending_workers;

      for (auto i = 0; i < concurrency; i++, pending_workers++) {
        schedule_run();
      }
    }

    do {
      guard.unlock();

      run(true);

      guard.lock();
    } while (wait_for_concurrency(guard));

    active_workers--;
  }

  void
  cancel() {
    cancelled.store(true, std::memory_order_relaxed);
  }

  void
  cancel_and_wait() {
    std::unique_lock guard(lock);

    cancel();

    while (active_workers) {
      worker_released.wait(guard);
    }
  }

  bool
  is_active() {
    std::unique_lock guard(lock);

    return max_concurrency(guard) != 0 || active_workers != 0;
  }

  void
  update_priority(TaskPriority priority) {
    std::unique_lock guard(lock);

    update_priority(guard, priority);
  }

private:
  uint8_t
  max_concurrency(const std::unique_lock<std::mutex> &, int8_t delta = 0) {
    auto worker_count = active_workers + delta;

    if (worker_count < 0) worker_count = 0;

    auto max_concurrency = task->GetMaxConcurrency(size_t(worker_count));

    if (max_concurrency > available_parallelism) return available_parallelism;

    return uint8_t(max_concurrency);
  }

  uint8_t
  wait_for_concurrency(std::unique_lock<std::mutex> &guard) {
    auto concurrency = max_concurrency(guard, -1);

    while (active_workers > concurrency && active_workers > 1) {
      worker_released.wait(guard);

      concurrency = max_concurrency(guard, -1);
    }

    if (concurrency == 0) cancelled.store(true, std::memory_order_relaxed);

    return concurrency;
  }

  void
  update_priority(const std::unique_lock<std::mutex> &, TaskPriority priority) {
    this->priority = priority;
  }

  void
  run(bool is_joining_thread = false) {
    js_job_delegate_s delegate(shared_from_this(), is_joining_thread);

    task->Run(&delegate);
  }

  void
  schedule_run() {
    auto task = std::make_unique<js_job_worker_s>(shared_from_this());

    task_runner->push_task(js_task_handle_t(priority, std::move(task), js_task_nestable));
  }

  bool
  should_start_task() {
    std::unique_lock guard(lock);

    pending_workers--;

    if (cancelled.load(std::memory_order_relaxed) || active_workers >= max_concurrency(guard)) {
      return false;
    }

    active_workers++;

    return true;
  }

  bool
  should_continue_task() {
    std::unique_lock guard(lock);

    if (cancelled.load(std::memory_order_relaxed) || active_workers > max_concurrency(guard, -1)) {
      active_workers--;

      worker_released.notify_one();

      return false;
    }

    return true;
  }

  struct js_job_worker_s : public Task {
    std::weak_ptr<js_job_state_t> state;

    js_job_worker_s(std::weak_ptr<js_job_state_t> state)
        : state(std::move(state)) {}

    js_job_worker_s(const js_job_worker_s &) = delete;

    js_job_worker_s &
    operator=(const js_job_worker_s &) = delete;

    void
    run() {
      auto state = this->state.lock();

      if (!state) return;
      if (!state->should_start_task()) return;

      do {
        state->run();
      } while (state->should_continue_task());
    }

  private: // V8 embedder API
    void
    Run() {
      run();
    }
  };

  struct js_job_delegate_s : public JobDelegate {
    std::shared_ptr<js_job_state_t> state;
    uint8_t task_id;
    bool is_joining_thread;
    bool cancelled;

    js_job_delegate_s(std::shared_ptr<js_job_state_t> state, bool is_joining_thread = false)
        : state(std::move(state)),
          task_id(js_invalid_task_id),
          is_joining_thread(is_joining_thread),
          cancelled(false) {}

    ~js_job_delegate_s() {
      release_task_id();
    }

    js_job_delegate_s(const js_job_delegate_s &) = delete;

    js_job_delegate_s &
    operator=(const js_job_delegate_s &) = delete;

  private:
    uint8_t
    acquire_task_id() {
      if (task_id == js_invalid_task_id) task_id = state->acquire_task_id();
      return task_id;
    }

    void
    release_task_id() {
      if (task_id != js_invalid_task_id) state->release_task_id(task_id);
    }

  private: // V8 embedder API
    bool
    ShouldYield() override {
      cancelled |= state->cancelled.load(std::memory_order_relaxed);
      return cancelled;
    }

    void
    NotifyConcurrencyIncrease() override {
      state->create_workers();
    }

    uint8_t
    GetTaskId() override {
      return acquire_task_id();
    }

    bool
    IsJoiningThread() const override {
      return is_joining_thread;
    }
  };
};

struct js_job_handle_s : public JobHandle {
  std::shared_ptr<js_job_state_t> state;

  js_job_handle_s(TaskPriority priority, std::unique_ptr<JobTask> task, std::shared_ptr<js_task_runner_t> task_runner, uint8_t available_parallelism)
      : state(new js_job_state_t(priority, std::move(task), std::move(task_runner), available_parallelism)) {}

  js_job_handle_s(const js_job_handle_s &) = delete;

  js_job_handle_s &
  operator=(const js_job_handle_s &) = delete;

private: // V8 embedder API
  void
  NotifyConcurrencyIncrease() override {
    state->create_workers();
  }

  void
  Join() override {
    state->join();
    state = nullptr;
  }

  void
  Cancel() override {
    state->cancel_and_wait();
    state = nullptr;
  }

  void
  CancelAndDetach() override {
    state->cancel();
    state = nullptr;
  }

  bool
  IsActive() override {
    return state->is_active();
  }

  bool
  IsValid() override {
    return state != nullptr;
  }

  bool
  UpdatePriorityEnabled() const override {
    return true;
  }

  void
  UpdatePriority(TaskPriority priority) override {
    state->update_priority(priority);
  }
};

struct js_worker_s {
  std::shared_ptr<js_task_runner_t> tasks;
  std::thread thread;

  js_worker_s(std::shared_ptr<js_task_runner_t> tasks)
      : tasks(std::move(tasks)),
        thread(&js_worker_t::on_thread, this) {}

  js_worker_s(const js_worker_s &) = delete;

  ~js_worker_s() {
    if (thread.joinable()) join();
  }

  js_worker_s &
  operator=(const js_worker_s &) = delete;

  void
  join() {
    thread.join();
  }

private:
  void
  on_thread() {
    while (auto task = tasks->pop_task_wait()) {
      task->run();
    }
  }
};

struct js_heap_s {
  js_heap_s() {}

  js_heap_s(const js_heap_s &) = delete;

  js_heap_s &
  operator=(const js_heap_s &) = delete;

  void *
  alloc(size_t size) {
    void *ptr = alloc_unsafe(size);
    if (ptr) memset(ptr, 0, size);
    return ptr;
  }

  void *
  alloc_unsafe(size_t size) {
    return ::malloc(size);
  }

  void
  free(void *ptr) {
    ::free(ptr);
  }
};

struct js_allocator_s : public ArrayBuffer::Allocator {
  js_heap_t heap;

  js_allocator_s() = default;

  js_allocator_s(const js_allocator_s &) = delete;

  js_allocator_s &
  operator=(const js_allocator_s &) = delete;

private: // V8 embedder API
  void *
  Allocate(size_t length) override {
    return heap.alloc(length);
  }

  void *
  AllocateUninitialized(size_t length) override {
    return heap.alloc_unsafe(length);
  }

  void
  Free(void *data, size_t length) override {
    heap.free(data);
  }
};

struct js_teardown_queue_s {
  using js_teardown_handle = std::pair<js_teardown_cb, void *>;
  using js_teardown_list = std::list<js_teardown_handle>;
  using js_teardown_index = std::map<js_teardown_handle, js_teardown_list::iterator>;

  enum class status {
    success = 0,
    drained = 1,
    already_registered = 2,
    not_registered = 3,
  };

  js_teardown_list handles;
  js_teardown_index index;
  bool drained;

  js_teardown_queue_s()
      : handles(),
        index(),
        drained(false) {}

  auto
  begin() {
    return handles.begin();
  }

  auto
  end() {
    return handles.end();
  }

  status
  push(js_teardown_cb cb, void *data) {
    if (drained) return status::drained;

    js_teardown_handle handle = std::make_pair(cb, data);

    if (index.contains(handle)) return status::already_registered;

    index[handle] = handles.insert(handles.begin(), handle);

    return status::success;
  }

  status
  pop(js_teardown_cb cb, void *data) {
    js_teardown_handle handle = std::make_pair(cb, data);

    if (!index.contains(handle)) return status::not_registered;

    if (drained) return status::success;

    handles.erase(index[handle]);
    index.erase(handle);

    return status::success;
  }

  status
  drain(js_env_t *env) {
    if (drained) return status::drained;

    drained = true;

    for (auto const &[cb, data] : handles) {
      cb(data);
    }

    handles.clear();

    return status::success;
  }
};

struct js_platform_s : public Platform {
  js_platform_options_t options;

  uv_loop_t *loop;
  uv_prepare_t prepare;
  uv_check_t check;

  int active_handles;

  std::set<js_env_t *> environments;

  std::map<Isolate *, std::shared_ptr<js_task_runner_t>> foreground;
  std::shared_ptr<js_task_runner_t> background;

  std::vector<std::shared_ptr<js_worker_t>> workers;
  std::unique_ptr<js_tracing_controller_t> trace;

  std::mutex lock;

  js_platform_s(js_platform_options_t options, uv_loop_t *loop)
      : options(std::move(options)),
        loop(loop),
        prepare(),
        check(),
        active_handles(2),
        environments(),
        foreground(),
        background(new js_task_runner_t(loop, false)),
        workers(),
        trace(new js_tracing_controller_t()),
        lock() {
    int err;

    bool success;

    success = V8::InitializeICU();
    assert(success);

    V8::InitializePlatform(this);

    success = V8::Initialize();
    assert(success);

    background->self = background;

    err = uv_prepare_init(loop, &prepare);
    assert(err == 0);

    err = uv_prepare_start(&prepare, on_prepare);
    assert(err == 0);

    prepare.data = this;

    // Neither handle should keep the loop alive; that's for the task runner,
    // which holds it open for as long as it has work. These are just where
    // that work is run, before the loop blocks, and where the runner is handed
    // the loop once it has polled.
    uv_unref(reinterpret_cast<uv_handle_t *>(&prepare));

    err = uv_check_init(loop, &check);
    assert(err == 0);

    err = uv_check_start(&check, on_check);
    assert(err == 0);

    check.data = this;

    uv_unref(reinterpret_cast<uv_handle_t *>(&check));

    workers.reserve(std::max<size_t>(uv_available_parallelism() - 1 /* main thread */, 1));

    while (workers.size() < workers.capacity()) {
      workers.emplace_back(new js_worker_t(background));
    }
  }

  js_platform_s(const js_platform_s &) = delete;

  js_platform_s &
  operator=(const js_platform_s &) = delete;

  void
  close() {
    background->close();

    for (auto &worker : workers) {
      worker->join();
    }

    uv_close(reinterpret_cast<uv_handle_t *>(&prepare), on_handle_close);

    uv_close(reinterpret_cast<uv_handle_t *>(&check), on_handle_close);
  }

  uint64_t
  now() {
    return uv_hrtime();
  }

  void
  drain() {
    background->drain();
  }

  void
  attach(js_env_t *env, std::unique_lock<std::mutex> &guard) {
    environments.insert(env);
  }

  void
  detach(js_env_t *env, std::unique_lock<std::mutex> &guard) {
    environments.erase(env);

    dispose_maybe(guard);
  }

private:
  void
  dispose_maybe(std::unique_lock<std::mutex> &lock) {
    if (active_handles == 0 && environments.empty()) {
      V8::Dispose();
      V8::DisposePlatform();

      lock.unlock();

      delete this;
    }
  }

  void
  run_tasks() {
    background->move_expired_tasks();

    while (auto task = background->pop_task()) {
      task->run();
    }
  }

  static void
  on_prepare(uv_prepare_t *handle) {
    auto platform = reinterpret_cast<js_platform_t *>(handle->data);

    platform->run_tasks();

    platform->background->settle();
  }

  static void
  on_check(uv_check_t *handle) {
    auto platform = reinterpret_cast<js_platform_t *>(handle->data);

    platform->background->settle();
  }

  static void
  on_handle_close(uv_handle_t *handle) {
    auto platform = reinterpret_cast<js_platform_t *>(handle->data);

    std::unique_lock guard(platform->lock);

    platform->active_handles--;

    platform->dispose_maybe(guard);
  }

private: // V8 embedder API
  PageAllocator *
  GetPageAllocator() override {
    return nullptr;
  }

  int
  NumberOfWorkerThreads() override {
    return int(workers.size());
  }

  std::shared_ptr<TaskRunner>
  GetForegroundTaskRunner(Isolate *isolate, TaskPriority priority) override {
    std::unique_lock guard(lock);

    return foreground[isolate];
  }

  std::unique_ptr<JobHandle>
  CreateJobImpl(TaskPriority priority, std::unique_ptr<JobTask> task, const SourceLocation &location) override {
    return std::make_unique<js_job_handle_t>(priority, std::move(task), background, workers.size());
  }

  void
  PostTaskOnWorkerThreadImpl(TaskPriority priority, std::unique_ptr<Task> task, const SourceLocation &location) override {
    background->push_task(js_task_handle_t(priority, std::move(task), js_task_nestable));
  }

  void
  PostDelayedTaskOnWorkerThreadImpl(TaskPriority priority, std::unique_ptr<Task> task, double delay_in_seconds, const SourceLocation &location) override {
    auto expiry = background->now() + uint64_t(delay_in_seconds * 1000000000);

    background->push_task(js_delayed_task_handle_t(priority, std::move(task), js_task_nestable, expiry));
  }

  double
  MonotonicallyIncreasingTime() override {
    return double(now()) / 1000000000;
  }

  double
  CurrentClockTimeMillis() override {
    return SystemClockTimeMillis();
  }

  TracingController *
  GetTracingController() override {
    return trace.get();
  }
};

template <typename T>
struct js_binding_callbacks_s {
  std::vector<T *> entries;
  std::vector<uint32_t> free;

  inline uint32_t
  add(T *entry) {
    if (!free.empty()) {
      auto index = free.back();

      free.pop_back();

      entries[index] = entry;

      return index;
    }

    entries.push_back(entry);

    return uint32_t(entries.size() - 1);
  }

  inline void
  remove(uint32_t index, T *entry) {
    if (index >= entries.size() || entries[index] != entry) return;

    entries[index] = nullptr;

    free.push_back(index);
  }
};

struct js_binding_state_s {
  js_function_callbacks_t functions;

  js_finalizer_callbacks_t finalizers;
};

struct js_snapshot_state_s {
  SnapshotCreator *creator;
  SnapshotCreator::FunctionCodeHandling function_code_handling;

  std::vector<intptr_t> external_references;

  js_snapshot_state_s(std::vector<intptr_t> references)
      : creator(nullptr),
        function_code_handling(SnapshotCreator::FunctionCodeHandling::kClear),
        external_references(std::move(references)) {}
};

// Allocations this library hands back to a caller live in one of these arrays,
// which the environment owns and empties when it is torn down. Such memory
// therefore never outlives the isolate, not even for the constructs that would
// otherwise only be released by garbage collection. The few allocations that
// the environment cannot own are allocated on their own instead, each saying
// why where it is declared.
struct js_allocations_s;

namespace {

static js_allocations_t *
js__create_allocations();

static void
js__shrink_allocations(js_allocations_t *allocations);

static void
js__finalize_allocations(js_allocations_t *allocations);

static void
js__release_allocations(js_allocations_t *allocations);

static void
js__destroy_allocations(js_allocations_t *allocations);

static void
js__close_threadsafe_functions(js_env_t *env);

static void
js__finalize_external_strings(js_env_t *env);

} // namespace

// Entering a V8 isolate is reference counted and costs a few nanoseconds per
// call. libjs enters the isolate around every call into V8; when the calling
// thread is already inside it, because the call comes from a native callback
// or from code that libjs itself entered, entering again is redundant. The
// thread-local pointer records the isolate libjs has entered on this thread,
// and the scope only enters and exits when it differs. Scopes nest strictly:
// each one restores the previous isolate when it leaves.
static thread_local Isolate *js__entered_isolate = nullptr;

struct js_isolate_scope_s {
  Isolate *current;
  Isolate *previous;

  explicit js_isolate_scope_s(Isolate *isolate)
      : current(nullptr),
        previous(nullptr) {
    if (js__entered_isolate != isolate) [[unlikely]] {
      previous = js__entered_isolate;
      js__entered_isolate = isolate;
      current = isolate;
      isolate->Enter();
    }
  }

  ~js_isolate_scope_s() {
    if (current != nullptr) [[unlikely]] {
      current->Exit();
      js__entered_isolate = previous;
    }
  }

  js_isolate_scope_s(const js_isolate_scope_s &) = delete;

  js_isolate_scope_s &
  operator=(const js_isolate_scope_s &) = delete;
};

// V8 only samples an isolate for profiling while it's entered, and libjs only
// enters it during calls. To record time spent waiting on the loop as idle, the
// idle window enters every isolate on the loop while it polls for I/O. Entries
// must be exited in reverse order, so a single window per loop owns them all.
// It's safe to hold the entries across the poll as libuv always runs prepare
// and check handles in pairs, and isolates are only disposed from close
// callbacks, which run after the check handles.
static thread_local std::map<uv_loop_t *, js_idle_window_t *> js__idle_windows;

struct js_idle_window_s {
  uv_prepare_t prepare;
  uv_check_t check;

  int active_handles;

  std::vector<Isolate *> isolates;

  // Isolates are only added while the window is open, so the entered ones are
  // always the first ones.
  size_t entered;

  static void
  attach(uv_loop_t *loop, Isolate *isolate) {
    auto &window = js__idle_windows[loop];

    if (window == nullptr) window = new js_idle_window_t(loop);

    window->isolates.push_back(isolate);
  }

  static void
  detach(uv_loop_t *loop, Isolate *isolate) {
    auto window = js__idle_windows.at(loop);

    assert(window->entered == 0);

    std::erase(window->isolates, isolate);

    if (window->isolates.empty()) {
      js__idle_windows.erase(loop);

      uv_close(reinterpret_cast<uv_handle_t *>(&window->prepare), on_handle_close);

      uv_close(reinterpret_cast<uv_handle_t *>(&window->check), on_handle_close);
    }
  }

private:
  js_idle_window_s(uv_loop_t *loop)
      : prepare(),
        check(),
        active_handles(2),
        isolates(),
        entered(0) {
    int err;

    // Prepare handles run in reverse start order, so starting the window before
    // the handles of its environments opens it after their tasks have run.
    err = uv_prepare_init(loop, &prepare);
    assert(err == 0);

    err = uv_prepare_start(&prepare, on_prepare);
    assert(err == 0);

    prepare.data = this;

    uv_unref(reinterpret_cast<uv_handle_t *>(&prepare));

    err = uv_check_init(loop, &check);
    assert(err == 0);

    err = uv_check_start(&check, on_check);
    assert(err == 0);

    check.data = this;

    uv_unref(reinterpret_cast<uv_handle_t *>(&check));
  }

  js_idle_window_s(const js_idle_window_s &) = delete;

  js_idle_window_s &
  operator=(const js_idle_window_s &) = delete;

  static void
  on_prepare(uv_prepare_t *handle) {
    auto window = reinterpret_cast<js_idle_window_t *>(handle->data);

    for (auto isolate : window->isolates) {
      isolate->Enter();
      isolate->SetIdle(true);
    }

    window->entered = window->isolates.size();
  }

  static void
  on_check(uv_check_t *handle) {
    auto window = reinterpret_cast<js_idle_window_t *>(handle->data);

    while (window->entered > 0) {
      auto isolate = window->isolates[--window->entered];

      isolate->SetIdle(false);
      isolate->Exit();
    }
  }

  static void
  on_handle_close(uv_handle_t *handle) {
    auto window = reinterpret_cast<js_idle_window_t *>(handle->data);

    if (--window->active_handles == 0) delete window;
  }
};

struct js_unhandled_promise_s {
  Global<Promise> promise;
  Global<Value> snapshot;
};

struct js_env_s {
  uv_loop_t *loop;
  uv_prepare_t prepare;
  uv_check_t check;
  uv_async_t teardown;

  int active_handles;

  uint32_t refs;

  bool closing;

  std::set<js_threadsafe_function_t *> threadsafe_functions;

  js_platform_t *platform;

  std::shared_ptr<js_task_runner_t> tasks;

  uint32_t depth;

  TryCatch *callback_try_catch;

  Isolate *isolate;

  Global<Context> context;

  Global<Private> wrapper;
  Global<Private> delegate;
  Global<Private> tag;
  Global<Private> continuation;

  Global<Value> exception;

  // Whether V8 also holds the exception as pending, which is how a stale one
  // is told apart. An exception with no JavaScript there to receive it, like
  // one thrown at the top level, is not held as V8 discards it on its own.
  bool exception_held;

  ExternalMemoryAccounter memory;

  std::multimap<int, js_module_t *> modules;

  Global<Symbol> default_module_id;

  std::vector<std::pair<js_dynamic_import_cb, void *>> dynamic_import_handlers;

  std::list<js_unhandled_promise_t> unhandled_promises;

  js_teardown_queue_t teardown_queue;

  std::set<std::pair<js_deferred_teardown_cb, void *>> deferred_teardowns;

  js_allocations_t *allocations;

  std::shared_ptr<js_inspector_client_t> inspector;

  struct {
    js_uncaught_exception_cb uncaught_exception;
    void *uncaught_exception_data;

    js_unhandled_rejection_cb unhandled_rejection;
    void *unhandled_rejection_data;

    js_stack_emptied_cb stack_emptied;
    void *stack_emptied_data;

    js_dynamic_import_cb dynamic_import;
    void *dynamic_import_data;
  } callbacks;

  js_binding_state_t bindings;

  js_snapshot_state_t snapshot;

  js_env_s(uv_loop_t *loop, js_platform_t *platform, Isolate *isolate, std::vector<intptr_t> references, const js_rebind_handlers_t *rebind_handlers)
      : loop(loop),
        prepare(),
        check(),
        teardown(),
        active_handles(3),
        refs(0),
        closing(false),
        threadsafe_functions(),
        platform(platform),
        tasks(),
        depth(0),
        callback_try_catch(nullptr),
        isolate(isolate),
        context(),
        wrapper(),
        delegate(),
        tag(),
        continuation(),
        exception(),
        exception_held(false),
        modules(),
        default_module_id(),
        unhandled_promises(),
        teardown_queue(),
        deferred_teardowns(),
        allocations(js__create_allocations()),
        inspector(),
        callbacks(),
        bindings(),
        snapshot(std::move(references)) {
    int err;

    std::unique_lock guard(platform->lock);

    tasks = platform->foreground[isolate];

    platform->attach(this, guard);

    guard.unlock();

    tasks->self = tasks;

    // Isolates start out idle. Mark this one busy so that work done in calls
    // outside the idle window isn't recorded as idle.
    isolate->SetIdle(false);

    js_idle_window_t::attach(loop, isolate);

    err = uv_prepare_init(loop, &prepare);
    assert(err == 0);

    err = uv_prepare_start(&prepare, on_prepare);
    assert(err == 0);

    prepare.data = this;

    // Neither handle should keep the loop alive; that's for the task runner,
    // which holds it open for as long as it has work. These are just where
    // that work is run, before the loop blocks, and where the runner is handed
    // the loop once it has polled.
    uv_unref(reinterpret_cast<uv_handle_t *>(&prepare));

    err = uv_check_init(loop, &check);
    assert(err == 0);

    err = uv_check_start(&check, on_check);
    assert(err == 0);

    check.data = this;

    uv_unref(reinterpret_cast<uv_handle_t *>(&check));

    err = uv_async_init(loop, &teardown, on_teardown);
    assert(err == 0);

    teardown.data = this;

    uv_unref(reinterpret_cast<uv_handle_t *>(&teardown));

    isolate->SetData(0, this);

    isolate->AddGCEpilogueCallback(on_garbage_collection, this, GCType::kGCTypeMarkSweepCompact);

    js_isolate_scope_t isolate_scope(isolate);
    auto scope = HandleScope(isolate);

    // Pass the delegate deserialize hook so a delegate's per-instance pointer is
    // reconstructed from its internal field when booting from a snapshot. It is
    // never invoked for a freshly created context.
    context.Reset(
      isolate,
      Context::New(
        isolate,
        nullptr,
        MaybeLocal<ObjectTemplate>(),
        MaybeLocal<Value>(),
        DeserializeInternalFieldsCallback(js_deserialize_internal_field, const_cast<js_rebind_handlers_t *>(rebind_handlers))
      )
    );

    context.Get(isolate)->Enter();

    wrapper.Reset(isolate, Private::New(isolate));
    delegate.Reset(isolate, Private::New(isolate));
    tag.Reset(isolate, Private::New(isolate));
    continuation.Reset(isolate, Private::New(isolate));
  }

  ~js_env_s() {
    isolate->RemoveGCEpilogueCallback(on_garbage_collection, this);

    if (inspector) inspector.reset();

    // The finalizer table does not own its entries, so just drop the lookup
    // mappings; any finalizer destroyed during teardown then sees an empty
    // table and skips its slot removal.
    bindings.finalizers.entries.clear();
    bindings.finalizers.free.clear();

    {
      js_isolate_scope_t isolate_scope(isolate);
      auto scope = HandleScope(isolate);

      js__finalize_allocations(allocations);

      if (snapshot.creator == nullptr) {
        wrapper.Reset();
        delegate.Reset();
        tag.Reset();
        continuation.Reset();
        exception.Reset();
        default_module_id.Reset();

        unhandled_promises.clear();

        context.Get(isolate)->Exit();
        context.Reset();
      }

      js__release_allocations(allocations);
    }

    if (snapshot.creator) delete snapshot.creator;

    if (js__entered_isolate == isolate) js__entered_isolate = nullptr;

    js_idle_window_t::detach(loop, isolate);

    isolate->Dispose();

    js__destroy_allocations(allocations);

    std::unique_lock guard(platform->lock);

    platform->foreground.erase(isolate);

    platform->detach(this, guard);
  }

  js_env_s(const js_env_s &) = delete;

  js_env_s &
  operator=(const js_env_s &) = delete;

  // Returns the identifier shared by all compilation units that do not carry
  // one of their own, such as scripts run with `js_run_script()`. The
  // identifier is created lazily and remains stable for the lifetime of the
  // environment.
  inline Local<Symbol>
  default_module_identifier() {
    if (default_module_id.IsEmpty()) {
      default_module_id.Reset(isolate, Symbol::New(isolate));
    }

    return default_module_id.Get(isolate);
  }

  static inline js_env_t *
  from(Isolate *isolate) {
    return reinterpret_cast<js_env_t *>(isolate->GetData(0));
  }

  bool
  ref() {
    refs++;

    return true;
  }

  bool
  unref() {
    int err;

    if (refs == 0) return false;

    if (--refs == 0 && teardown_queue.drained) {
      err = uv_async_send(&teardown);
      assert(err == 0);
    }

    return true;
  }

  void
  close_maybe() {
    teardown_queue.drain(this);

    if (refs == 0) close();
    else {
      uv_ref(reinterpret_cast<uv_handle_t *>(&teardown));
    }
  }

  uint64_t
  now() {
    return uv_hrtime();
  }

  void
  run_idle_tasks() {
    // Now that the loop would otherwise be idle, run any pending idle tasks for
    // this isolate, giving them a deadline based on the next delayed task.
    tasks->set_idling(true);

    run_macrotasks();

    tasks->set_idling(false);
  }

  void
  run_microtasks() {
    if (isolate->IsExecutionTerminating()) return;

    depth++;

    isolate->PerformMicrotaskCheckpoint();

    if (callbacks.unhandled_rejection == nullptr) unhandled_promises.clear();
    else {
      while (!unhandled_promises.empty()) {
        auto rejection = std::move(unhandled_promises.front());

        unhandled_promises.pop_front();

        auto scope = HandleScope(isolate);

        auto local = rejection.promise.Get(isolate);

        call_with_continuation_snapshot(rejection.snapshot.Get(isolate), [&] {
          call_into_native<void>(
            [&] {
              callbacks.unhandled_rejection(
                this,
                js_from_local(local->Result()),
                js_from_local(local),
                callbacks.unhandled_rejection_data
              );
            },
            depth == 1 /* detached */
          );
        });

        // Within a call into JavaScript, an exception thrown by the handler is
        // rethrown for that call to catch. Otherwise, nothing is there to
        // receive it. Either way, the remaining rejections are left for the
        // next checkpoint rather than handlers that could do nothing with an
        // exception pending.
        if (!exception.IsEmpty()) {
          if (depth > 1) propagate_exception();

          break;
        }

        if (isolate->IsExecutionTerminating()) break;

        isolate->PerformMicrotaskCheckpoint();
      }
    }

    depth--;

    if (depth == 0) stack_emptied();
  }

  void
  stack_emptied() {
    if (callbacks.stack_emptied == nullptr || isolate->IsExecutionTerminating()) return;

    callbacks.stack_emptied(this, callbacks.stack_emptied_data);
  }

  void
  run_macrotasks() {
    tasks->move_expired_tasks();

    js_isolate_scope_t isolate_scope(isolate);

    while (auto task = tasks->pop_task()) {
      tasks->depth++;

      // JavaScript run by a task, such as a finalization registry callback,
      // must receive the exceptions thrown into it rather than have them
      // reported as uncaught.
      depth++;

      task->run();

      depth--;

      run_microtasks();

      tasks->depth--;
    }
  }

  // A fast call is invoked by V8 directly, so no frame of ours takes back an
  // exception it records. If V8 no longer holds the exception, JavaScript has
  // caught it and the record is stale.
  void
  discard_caught_exception() {
    if (!exception.IsEmpty() && exception_held && !isolate->HasPendingException()) exception.Reset();
  }

  void
  record_exception(Local<Value> error, bool held) {
    exception.Reset(isolate, error);

    exception_held = held;
  }

  bool
  is_exception_pending() {
    discard_caught_exception();

    return !exception.IsEmpty();
  }

  bool
  propagate_exception() {
    if (exception.IsEmpty()) return false;

    auto error = exception.Get(isolate);

    exception.Reset();

    isolate->ThrowException(error);

    return true;
  }

  MaybeLocal<Value>
  take_exception() {
    if (exception.IsEmpty()) return MaybeLocal<Value>();

    auto error = exception.Get(isolate);

    exception.Reset();

    return error;
  }

  void
  uncaught_exception(Local<Value> error) {
    if (callbacks.uncaught_exception) {
      call_into_native<void>(
        [&] {
          callbacks.uncaught_exception(this, js_from_local(error), callbacks.uncaught_exception_data);
        },
        true /* detached */
      );
    } else {
      record_exception(error, false);
    }
  }

  Local<Context>
  current_context() {
    return isolate->GetCurrentContext();
  }

  Local<Value>
  get_continuation_snapshot() {
    return isolate->GetContinuationPreservedEmbedderData().As<Value>();
  }

  void
  set_continuation_snapshot(Local<Value> snapshot) {
    if (snapshot.IsEmpty()) snapshot = Undefined(isolate);

    isolate->SetContinuationPreservedEmbedderData(snapshot);
  }

  // Finalizers run in the empty snapshot, so they do not inherit whatever
  // snapshot happens to be current when the garbage collector runs.
  template <typename F>
  void
  call_into_finalizer(F &&fn) {
    auto scope = HandleScope(isolate);

    if (get_continuation_snapshot()->IsUndefined()) {
      call_into_native<void>(fn, true /* detached */);
    } else {
      call_with_continuation_snapshot(Local<Value>(), [&] {
        call_into_native<void>(fn, true /* detached */);
      });
    }
  }

  template <typename F>
  void
  call_with_continuation_snapshot(Local<Value> snapshot, F &&fn) {
    auto scope = HandleScope(isolate);

    auto previous = get_continuation_snapshot();

    set_continuation_snapshot(snapshot);

    fn();

    set_continuation_snapshot(previous);
  }

  template <typename T>
  T
  try_catch(const std::function<T()> &fn) {
    auto try_catch = TryCatch(isolate);

    depth++;

    auto result = fn();

    depth--;

    if (try_catch.HasCaught() && try_catch.CanContinue()) {
      auto error = try_catch.Exception();

      if (depth == 0) uncaught_exception(error);
      else {
        record_exception(error, true);

        try_catch.ReThrow();

        // The call itself may have succeeded with the exception thrown at a
        // microtask checkpoint after it, but the caller must still see it.
        return T();
      }
    }

    if (depth == 0) stack_emptied();

    return std::move(result);
  }

  template <typename T>
  Maybe<T>
  try_catch(const std::function<Maybe<T>()> &fn) {
    return try_catch<Maybe<T>>(fn);
  }

  template <typename T>
  MaybeLocal<T>
  try_catch(const std::function<MaybeLocal<T>()> &fn) {
    return try_catch<MaybeLocal<T>>(fn);
  }

  template <typename T>
  T
  call_into_javascript(const std::function<T()> &fn, bool always_checkpoint = false) {
    return try_catch<T>(
      [&] {
        auto result = fn();

        if (depth == 1 || always_checkpoint) run_microtasks();

        return result;
      }
    );
  }

  template <typename T>
  Maybe<T>
  call_into_javascript(const std::function<Maybe<T>()> &fn, bool always_checkpoint = false) {
    return call_into_javascript<Maybe<T>>(fn, always_checkpoint);
  }

  template <typename T>
  MaybeLocal<T>
  call_into_javascript(const std::function<MaybeLocal<T>()> &fn, bool always_checkpoint = false) {
    return call_into_javascript<MaybeLocal<T>>(fn, always_checkpoint);
  }

  // A detached callback has no JavaScript there to receive the exceptions it
  // throws, so they are left pending for the embedder instead.
  template <typename T, typename F>
  T
  call_into_native(F &&fn, bool detached = false) {
    js_callback_scope_s callback_scope(this, detached);

    return fn();
  }

  auto
  add_teardown_callback(js_teardown_cb cb, void *data) {
    return teardown_queue.push(cb, data);
  }

  auto
  remove_teardown_callback(js_teardown_cb cb, void *data) {
    return teardown_queue.pop(cb, data);
  }

  static void
  on_uncaught_exception(Local<Message> message, Local<Value> error) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    env->uncaught_exception(error);
  }

  static void
  on_fatal_error(const char *location, const char *message) {
    abort();
  }

  static void
  on_out_of_memory_error(const char *location, const OOMDetails &details) {
    abort();
  }

  static void
  on_promise_reject(PromiseRejectMessage message) {
    auto promise = message.GetPromise();

    auto isolate = Isolate::GetCurrent();

    auto env = js_env_t::from(isolate);

    switch (message.GetEvent()) {
    case kPromiseRejectWithNoHandler:
      env->unhandled_promises.push_back({
        Global<Promise>(isolate, promise),
        Global<Value>(isolate, env->get_continuation_snapshot()),
      });
      break;

    case kPromiseHandlerAddedAfterReject:
      for (auto it = env->unhandled_promises.begin(); it != env->unhandled_promises.end(); it++) {
        auto unhandled_promise = it->promise.Get(isolate);

        if (unhandled_promise == promise) {
          env->unhandled_promises.erase(it);

          break;
        }
      }
      break;

    default:
      return;
    }
  }

  void
  retain_handle() {
    active_handles++;
  }

  void
  release_handle() {
    active_handles--;

    dispose_maybe();
  }

private:
  void
  close() {
    closing = true;

    tasks->close();

    js__close_threadsafe_functions(this);

    uv_close(reinterpret_cast<uv_handle_t *>(&prepare), on_handle_close);

    uv_close(reinterpret_cast<uv_handle_t *>(&check), on_handle_close);

    uv_close(reinterpret_cast<uv_handle_t *>(&teardown), on_handle_close);
  }

  void
  dispose() {
    delete this;
  }

  void
  dispose_maybe() {
    if (active_handles == 0) dispose();
  }

  static void
  on_garbage_collection(Isolate *isolate, GCType type, GCCallbackFlags flags, void *data) {
    auto env = reinterpret_cast<js_env_t *>(data);

    js__finalize_external_strings(env);

    js__shrink_allocations(env->allocations);
  }

  static void
  on_prepare(uv_prepare_t *handle) {
    auto env = reinterpret_cast<js_env_t *>(handle->data);

    env->run_macrotasks();

    env->tasks->settle();
  }

  static void
  on_check(uv_check_t *handle) {
    auto env = reinterpret_cast<js_env_t *>(handle->data);

    env->tasks->settle();

    // Liveness is settled as work is queued, so the loop having nothing left
    // means it really is about to go idle rather than merely looking like it.
    if (uv_loop_alive(env->loop)) return;

    env->run_idle_tasks();

    // With nothing left to run, hand back whatever the allocations have
    // outgrown rather than hold it while idle.
    js__shrink_allocations(env->allocations);

    env->tasks->settle();
  }

  static void
  on_teardown(uv_async_t *handle) {
    auto env = reinterpret_cast<js_env_t *>(handle->data);

    if (env->refs == 0) env->close();
  }

  static void
  on_handle_close(uv_handle_t *handle) {
    auto env = reinterpret_cast<js_env_t *>(handle->data);

    env->active_handles--;

    env->dispose_maybe();
  }

  struct js_callback_scope_s {
    js_env_t *env;
    bool detached;
    TryCatch try_catch;
    TryCatch *previous;

    js_callback_scope_s(js_env_t *env, bool detached)
        : env(env),
          detached(detached),
          try_catch(env->isolate),
          previous(std::exchange(env->callback_try_catch, &try_catch)) {}

    // The TryCatch is destroyed after the body has run, and with it whatever
    // V8 holds of an exception the callback threw, so a stale record can only
    // be told apart here.
    ~js_callback_scope_s() {
      env->discard_caught_exception();

      if (detached) env->exception_held = false;

      env->callback_try_catch = previous;
    }

    js_callback_scope_s(const js_callback_scope_s &) = delete;

    js_callback_scope_s &
    operator=(const js_callback_scope_s &) = delete;
  };
};

struct js_env_scope_options_s {
  bool handle_scope = false;
};

struct js_env_scope_s {
  js_isolate_scope_t isolate_scope;
  std::optional<HandleScope> handle_scope;

  js_env_scope_s(js_env_t *env, js_env_scope_options_t options = {})
      : isolate_scope(env->isolate),
        handle_scope() {
    if (options.handle_scope) handle_scope.emplace(env->isolate);
  }

  js_env_scope_s(const js_env_scope_s &) = delete;

  js_env_scope_s &
  operator=(const js_env_scope_s &) = delete;
};

struct js_context_s {
  Global<Context> context;

  js_context_s(js_env_t *env, Local<Context> local)
      : context(env->isolate, local) {
    auto parent_context = env->context.Get(env->isolate);

    local->SetSecurityToken(parent_context->GetSecurityToken());
  }

  js_context_s(const js_context_s &) = delete;

  js_context_s &
  operator=(const js_context_s &) = delete;
};

// The environment owns the storage for handle scopes, but does not destroy any
// left open when it is torn down: they must be destroyed in the exact reverse
// of the order they were opened, interleaved with the scopes held on the native
// stack, and no sweep can reconstruct that order. Only their storage is
// released, after the isolate is disposed.
struct js_handle_scope_s {
  HandleScope scope;

  js_handle_scope_s(Isolate *isolate)
      : scope(isolate) {}

  js_handle_scope_s(const js_handle_scope_s &) = delete;

  js_handle_scope_s &
  operator=(const js_handle_scope_s &) = delete;
};

struct js_escapable_handle_scope_s {
  EscapableHandleScope scope;

  js_escapable_handle_scope_s(Isolate *isolate)
      : scope(isolate) {}

  js_escapable_handle_scope_s(const js_escapable_handle_scope_s &) = delete;

  js_escapable_handle_scope_s &
  operator=(const js_escapable_handle_scope_s &) = delete;
};

struct js_continuation_scope_s {
  Local<Value> previous;

  js_continuation_scope_s(Local<Value> previous)
      : previous(previous) {}

  js_continuation_scope_s(const js_continuation_scope_s &) = delete;

  js_continuation_scope_s &
  operator=(const js_continuation_scope_s &) = delete;
};

// Handle scopes are opened and closed often, and must close in the reverse order
// they were opened. Their storage is therefore kept as a stack on the
// environment and reused as scopes are opened again.
struct js_handle_scope_slot_s {
  union {
    js_handle_scope_t handle_scope;
    js_escapable_handle_scope_t escapable_handle_scope;
  };

  js_handle_scope_slot_s() {}

  js_handle_scope_slot_s(const js_handle_scope_slot_s &) = delete;

  ~js_handle_scope_slot_s() {}

  js_handle_scope_slot_s &
  operator=(const js_handle_scope_slot_s &) = delete;
};

// Every unit compiled by this library carries host-defined options of its own,
// which the engine hands back when the unit dynamically imports. Slot 0 holds
// the identifier of the unit and slot 1 the index of the handler registered for
// it, if any.

static const int js_host_defined_option_id = 0;
static const int js_host_defined_option_dynamic_import = 1;

static const int js_host_defined_options_len = 2;

struct js_module_s {
  Global<Module> module;

  Global<Symbol> id;

  Global<PrimitiveArray> host_defined_options;

  std::string name;

  struct {
    js_module_resolve_cb resolve;
    void *resolve_data;

    js_module_meta_cb meta;
    void *meta_data;

    js_module_evaluate_cb evaluate;
    void *evaluate_data;
  } callbacks;

  js_module_s(Isolate *isolate, Local<Module> module, Local<Symbol> id, Local<PrimitiveArray> host_defined_options, std::string name)
      : module(isolate, module),
        id(isolate, id),
        host_defined_options(isolate, host_defined_options),
        name(std::move(name)),
        callbacks() {}

  js_module_s(const js_module_s &) = delete;

  js_module_s &
  operator=(const js_module_s &) = delete;

  static inline js_module_t *
  from_local(Local<Context> context, Local<Module> local) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    auto range = env->modules.equal_range(local->GetIdentityHash());

    for (auto it = range.first; it != range.second; ++it) {
      if (it->second->module == local) {
        return it->second;
      }
    }

    return nullptr;
  }

  static MaybeLocal<Module>
  on_resolve(Local<Context> context, Local<String> specifier, Local<FixedArray> raw_assertions, Local<Module> referrer) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    auto module = js_module_t::from_local(context, referrer);

    auto assertions = Object::New(env->isolate, Null(env->isolate), nullptr, nullptr, 0);

    for (int i = 0; i < raw_assertions->Length(); i += 3) {
      assertions
        ->Set(
          context,
          raw_assertions->Get(i).As<String>(),
          raw_assertions->Get(i + 1).As<Value>()
        )
        .Check();
    }

    auto result = env->call_into_native<js_module_t *>(
      [&] {
        return module->callbacks.resolve(
          env,
          js_from_local(specifier),
          js_from_local(assertions),
          module,
          module->callbacks.resolve_data
        );
      }
    );

    if (env->propagate_exception()) return MaybeLocal<Module>();

    if (result->callbacks.resolve == nullptr) {
      result->callbacks.resolve = module->callbacks.resolve;
      result->callbacks.resolve_data = module->callbacks.resolve_data;
    }

    return result->module.Get(env->isolate);
  }

  static MaybeLocal<Value>
  on_evaluate(Local<Context> context, Local<Module> referrer) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    auto module = js_module_t::from_local(context, referrer);

    env->call_into_native<void>(
      [&] {
        module->callbacks.evaluate(env, module, module->callbacks.evaluate_data);
      }
    );

    if (env->propagate_exception()) return MaybeLocal<Value>();

    auto resolver = Promise::Resolver::New(context).ToLocalChecked();

    auto success = resolver->Resolve(context, Undefined(env->isolate));

    success.Check();

    return resolver->GetPromise();
  }

  static MaybeLocal<Promise>
  on_dynamic_import(Local<Context> context, Local<Data> data, Local<Value> referrer, Local<String> specifier, Local<FixedArray> raw_assertions) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    auto assertions = Object::New(env->isolate, Null(env->isolate), nullptr, nullptr, 0);

    // Unlike those passed to `on_resolve()`, the attributes of a dynamic import
    // carry no source locations, so each entry is a key and a value only.
    for (int i = 0; i < raw_assertions->Length(); i += 2) {
      assertions
        ->Set(
          context,
          raw_assertions->Get(i).As<String>(),
          raw_assertions->Get(i + 1).As<Value>()
        )
        .Check();
    }

    // The host-defined options carry the identifier of the referring script or
    // module, and the handler registered for it if it has one of its own. When
    // the options are empty, such as for scripts run with `js_run_script()`, we
    // fall back to a shared identifier owned by the environment and to the
    // handler registered for the environment as a whole.

    Local<Symbol> id;

    auto cb = env->callbacks.dynamic_import;
    auto cb_data = env->callbacks.dynamic_import_data;

    if (!data.IsEmpty()) {
      auto options = data.As<PrimitiveArray>();

      if (options->Length() > js_host_defined_option_id) {
        auto value = options->Get(env->isolate, js_host_defined_option_id);

        if (value->IsSymbol()) id = value.As<Symbol>();
      }

      if (options->Length() > js_host_defined_option_dynamic_import) {
        auto value = options->Get(env->isolate, js_host_defined_option_dynamic_import);

        auto index = value->IsUint32() ? value.As<Uint32>()->Value() : env->dynamic_import_handlers.size();

        if (index < env->dynamic_import_handlers.size()) {
          const auto &handler = env->dynamic_import_handlers[index];

          cb = handler.first;
          cb_data = handler.second;
        }
      }
    }

    if (id.IsEmpty()) id = env->default_module_identifier();

    // A unit with a handler of its own may import even when the environment has
    // none, which is the point of registering one.

    if (cb == nullptr) {
      auto message = String::NewFromUtf8Literal(env->isolate, "Dynamic import() is not supported");

      return reject_dynamic_import(context, Exception::Error(message));
    }

    js_value_t *result = env->call_into_native<js_value_t *>(
      [&] {
        return cb(
          env,
          js_from_local(specifier),
          js_from_local(assertions),
          js_from_local(referrer),
          js_from_local(id),
          cb_data
        );
      }
    );

    Local<Value> error;

    if (env->take_exception().ToLocal(&error)) return reject_dynamic_import(context, error);

    if (result == nullptr) return MaybeLocal<Promise>();

    auto local = js_to_local(result);

    if (local->IsPromise()) return local.As<Promise>();

    auto resolver = Promise::Resolver::New(context).ToLocalChecked();

    auto success = resolver->Resolve(context, local);

    success.Check();

    return resolver->GetPromise();
  }

  static void
  on_import_meta(Local<Context> context, Local<Module> local, Local<Object> meta) {
    auto env = js_env_t::from(Isolate::GetCurrent());

    auto module = js_module_t::from_local(context, local);

    if (module->callbacks.meta == nullptr) return;

    env->call_into_native<void>(
      [&] {
        module->callbacks.meta(
          env,
          module,
          js_from_local(meta),
          module->callbacks.meta_data
        );
      }
    );

    env->propagate_exception();
  }

private:
  static MaybeLocal<Promise>
  reject_dynamic_import(Local<Context> context, Local<Value> error) {
    auto resolver = Promise::Resolver::New(context).ToLocalChecked();

    auto success = resolver->Reject(context, error);

    success.Check();

    return resolver->GetPromise();
  }
};

struct js_script_s {
  Global<UnboundScript> script;

  Global<Symbol> id;

  Global<PrimitiveArray> host_defined_options;

  std::string name;

  js_script_s(Isolate *isolate, Local<UnboundScript> script, Local<Symbol> id, Local<PrimitiveArray> host_defined_options, std::string name)
      : script(isolate, script),
        id(isolate, id),
        host_defined_options(isolate, host_defined_options),
        name(std::move(name)) {}

  js_script_s(const js_script_s &) = delete;

  js_script_s &
  operator=(const js_script_s &) = delete;
};

struct js_ref_s {
  Global<Value> value;
  uint32_t count;

  js_ref_s(Isolate *isolate, Local<Value> value, uint32_t count)
      : value(isolate, value),
        count(count) {}

  js_ref_s(const js_ref_s &) = delete;

  js_ref_s &
  operator=(const js_ref_s &) = delete;

  void
  set_weak() {
    value.SetWeak(this, on_finalize, WeakCallbackType::kParameter);
  }

  void
  clear_weak() {
    value.ClearWeak<js_ref_t>();
  }

private:
  static void
  on_finalize(const WeakCallbackInfo<js_ref_t> &info) {
    auto reference = info.GetParameter();

    reference->value.Reset();
  }
};

struct js_deferred_s {
  Global<Promise::Resolver> resolver;

  js_deferred_s(Isolate *isolate, Local<Promise::Resolver> resolver)
      : resolver(isolate, resolver) {}

  js_deferred_s(const js_deferred_s &) = delete;

  js_deferred_s &
  operator=(const js_deferred_s &) = delete;
};

struct js_callback_s {
  Global<Value> instance;
  uint32_t index;
  js_env_t *env;
  js_function_cb cb;
  void *data;

  js_callback_s(js_env_t *env, js_function_cb cb, void *data)
      : instance(),
        index(env->bindings.functions.add(this)),
        env(env),
        cb(cb),
        data(data) {}

  js_callback_s(js_env_t *env, js_function_cb cb, void *data, uint32_t index)
      : instance(),
        index(index),
        env(env),
        cb(cb),
        data(data) {}

  js_callback_s(const js_callback_s &) = delete;

  virtual ~js_callback_s() {
    env->bindings.functions.remove(index, this);
  }

  virtual void
  destroy();

  js_callback_s &
  operator=(const js_callback_s &) = delete;

  MaybeLocal<Function>
  to_function(Isolate *isolate, Local<Context> context) {
    auto function = Function::New(
      context,
      on_call,
      Integer::NewFromUnsigned(isolate, index),
      0,
      ConstructorBehavior::kAllow,
      SideEffectType::kHasSideEffect
    );

    Local<Function> local;

    if (function.ToLocal(&local)) hold_weakly(isolate, local);

    return function;
  }

  Local<FunctionTemplate>
  to_function_template(Isolate *isolate, Local<Signature> signature = Local<Signature>()) {
    return FunctionTemplate::New(
      isolate,
      on_call,
      Integer::NewFromUnsigned(isolate, index),
      signature,
      0,
      ConstructorBehavior::kAllow,
      SideEffectType::kHasSideEffect
    );
  }

  void
  hold_weakly(Isolate *isolate, Local<Value> function) {
    instance.Reset(isolate, function);

    instance.SetWeak(static_cast<js_callback_t *>(this), on_finalize, WeakCallbackType::kParameter);
  }

  static void
  on_call(const FunctionCallbackInfo<Value> &info) {
    auto env = js_env_t::from(info.GetIsolate());

    auto callback = env->bindings.functions.entries[size_t(info.DataV2().As<Integer>()->Value())];

    auto result = env->call_into_native<js_value_t *>(
      [&] {
        return callback->cb(env, reinterpret_cast<js_callback_info_t *>(const_cast<FunctionCallbackInfo<Value> *>(&info)));
      }
    );

    if (env->propagate_exception()) return;

    if (result) {
      info.GetReturnValue().Set(js_to_local(result));
    }
  }

protected:
  static void
  on_finalize(const WeakCallbackInfo<js_callback_t> &info) {
    auto callback = info.GetParameter();

    callback->destroy();
  }
};

struct js_typed_callback_s : js_callback_t {
  CTypeInfo result;
  std::vector<CTypeInfo> args;
  CFunctionInfo type;
  CFunction function;

  js_typed_callback_s(js_env_t *env, js_function_cb cb, void *data, CTypeInfo result, std::vector<CTypeInfo> args, const void *address, CFunctionInfo::Int64Representation integer_representation)
      : js_callback_t(env, cb, data),
        result(std::move(result)),
        args(std::move(args)),
        type(this->result, uint16_t(this->args.size()), this->args.data(), integer_representation),
        function(address, &this->type) {}

  js_typed_callback_s(const js_typed_callback_s &) = delete;

  js_typed_callback_s &
  operator=(const js_typed_callback_s &) = delete;

  void
  destroy() override;

  Local<FunctionTemplate>
  to_function_template(Isolate *isolate, Local<Signature> signature = Local<Signature>()) {
    return FunctionTemplate::New(
      isolate,
      on_call,
      Integer::NewFromUnsigned(isolate, index),
      signature,
      0,
      ConstructorBehavior::kThrow,
      SideEffectType::kHasNoSideEffect,
      &function
    );
  }
};

// The engine owns these outright and releases them along with the backing
// store they were handed to, which for a shared backing store may be long
// after the environment that created it is gone. They are therefore allocated
// on their own rather than from the environment.
struct js_deleter_s {
  void *data;

  js_finalize_cb finalize_cb;
  void *finalize_hint;

  js_deleter_s(void *data, js_finalize_cb finalize_cb, void *finalize_hint)
      : data(data),
        finalize_cb(finalize_cb),
        finalize_hint(finalize_hint) {}

  js_deleter_s(const js_deleter_s &) = delete;

  js_deleter_s &
  operator=(const js_deleter_s &) = delete;
};

struct js_finalizer_s {
  static constexpr uint32_t unregistered = UINT32_MAX;

  Global<Value> value;
  uint32_t index;
  js_env_t *env;
  void *data;
  js_finalize_cb finalize_cb;
  void *finalize_hint;

  js_finalizer_s(js_env_t *env, void *data, js_finalize_cb finalize_cb, void *finalize_hint)
      : value(),
        index(unregistered),
        env(env),
        data(data),
        finalize_cb(finalize_cb),
        finalize_hint(finalize_hint) {}

  js_finalizer_s(const js_finalizer_s &) = delete;

  virtual ~js_finalizer_s() {
    env->bindings.finalizers.remove(index, this);
  }

  js_finalizer_s &
  operator=(const js_finalizer_s &) = delete;

  virtual void
  destroy();

  void
  attach_to(Isolate *isolate, Local<Value> local) {
    value.Reset(isolate, local);

    value.SetWeak(this, on_finalize, WeakCallbackType::kParameter);
  }

  void
  detach() {
    value.ClearWeak<js_finalizer_t>();
  }

  // Invokes the finalize callback of a value that is still alive, or whose
  // second pass callback is still pending, as the environment is destroyed.
  // The callback is cleared first so that a pending second pass callback does
  // not invoke it again.
  void
  finalize() {
    value.Reset();

    auto cb = std::exchange(finalize_cb, nullptr);

    if (cb) cb(env, data, finalize_hint);
  }

private:
  static void
  on_finalize(const WeakCallbackInfo<js_finalizer_t> &info) {
    auto finalizer = info.GetParameter();

    finalizer->value.Reset();

    if (finalizer->finalize_cb) {
      info.SetSecondPassCallback(on_second_pass_finalize);
    } else {
      finalizer->destroy();
    }
  }

  static void
  on_second_pass_finalize(const WeakCallbackInfo<js_finalizer_t> &info) {
    auto finalizer = info.GetParameter();

    if (finalizer->finalize_cb) {
      auto env = finalizer->env;

      env->call_into_finalizer([&] {
        finalizer->finalize_cb(env, finalizer->data, finalizer->finalize_hint);
      });
    }

    finalizer->destroy();
  }
};

struct js_delegate_s : js_finalizer_t {
  js_delegate_callbacks_t callbacks;

  js_delegate_s(js_env_t *env, js_delegate_callbacks_t callbacks, void *data, js_finalize_cb finalize_cb, void *finalize_hint)
      : js_finalizer_t(env, data, finalize_cb, finalize_hint),
        callbacks(std::move(callbacks)) {}

  js_delegate_s(const js_delegate_s &) = delete;

  js_delegate_s &
  operator=(const js_delegate_s &) = delete;

  void
  destroy() override;

  Local<ObjectTemplate>
  to_object_template(Isolate *isolate) {
    auto tpl = ObjectTemplate::New(isolate);

    tpl->SetInternalFieldCount(1);

    tpl->SetHandler(NamedPropertyHandlerConfiguration(
      on_get<Name>,
      on_set<Name>,
      nullptr,
      on_delete<Name>,
      on_enumerate
    ));

    tpl->SetHandler(IndexedPropertyHandlerConfiguration(
      on_get_indexed,
      on_set_indexed,
      nullptr,
      on_delete_indexed
    ));

    return tpl;
  }

private:
  template <typename T>
  static js_delegate_t *
  from(const PropertyCallbackInfo<T> &info) {
    return reinterpret_cast<js_delegate_t *>(info.Holder()->GetAlignedPointerFromInternalField(0, js_delegate_type_tag));
  }

public:
  template <typename T>
  static Intercepted
  on_get(Local<T> property, const PropertyCallbackInfo<Value> &info) {
    auto env = js_env_t::from(info.GetIsolate());

    auto delegate = from(info);

    if (delegate->callbacks.has) {
      auto exists = env->call_into_native<bool>(
        [&] {
          return delegate->callbacks.has(env, js_from_local(property), delegate->data);
        }
      );

      if (env->propagate_exception()) return Intercepted::kNo;

      if (!exists) return Intercepted::kYes;
    }

    if (delegate->callbacks.get) {
      auto result = env->call_into_native<js_value_t *>(
        [&] {
          return delegate->callbacks.get(env, js_from_local(property), delegate->data);
        }
      );

      if (env->propagate_exception()) return Intercepted::kNo;

      if (result) {
        info.GetReturnValue().Set(js_to_local(result));

        return Intercepted::kYes;
      }
    }

    return Intercepted::kNo;
  }

  static Intercepted
  on_get_indexed(uint32_t index, const PropertyCallbackInfo<Value> &info) {
    auto isolate = info.GetIsolate();

    auto property = Int32::NewFromUnsigned(isolate, index);

    return on_get(property, info);
  }

  template <typename T>
  static Intercepted
  on_set(Local<T> property, Local<Value> value, const PropertyCallbackInfo<Boolean> &info) {
    auto env = js_env_t::from(info.GetIsolate());

    auto delegate = from(info);

    if (delegate->callbacks.set) {
      auto result = env->call_into_native<bool>(
        [&] {
          return delegate->callbacks.set(env, js_from_local(property), js_from_local(value), delegate->data);
        }
      );

      if (env->propagate_exception()) return Intercepted::kNo;

      if (result) {
        info.GetReturnValue().Set(true);

        return Intercepted::kYes;
      }
    }

    return Intercepted::kNo;
  }

  static Intercepted
  on_set_indexed(uint32_t index, Local<Value> value, const PropertyCallbackInfo<Boolean> &info) {
    auto isolate = info.GetIsolate();

    auto property = Int32::NewFromUnsigned(isolate, index);

    return on_set(property, value, info);
  }

  template <typename T>
  static Intercepted
  on_delete(Local<T> property, const PropertyCallbackInfo<Boolean> &info) {
    auto env = js_env_t::from(info.GetIsolate());

    auto delegate = from(info);

    if (delegate->callbacks.delete_property) {
      auto result = env->call_into_native<bool>(
        [&] {
          return delegate->callbacks.delete_property(env, js_from_local(property), delegate->data);
        }
      );

      if (env->propagate_exception()) return Intercepted::kNo;

      if (result) {
        info.GetReturnValue().Set(true);

        return Intercepted::kYes;
      }
    }

    return Intercepted::kNo;
  }

  static Intercepted
  on_delete_indexed(uint32_t index, const PropertyCallbackInfo<Boolean> &info) {
    auto isolate = info.GetIsolate();

    auto property = Int32::NewFromUnsigned(isolate, index);

    return on_delete(property, info);
  }

  static void
  on_enumerate(const PropertyCallbackInfo<Array> &info) {
    auto env = js_env_t::from(info.GetIsolate());

    auto delegate = from(info);

    if (delegate->callbacks.own_keys) {
      auto result = env->call_into_native<js_value_t *>(
        [&] {
          return delegate->callbacks.own_keys(env, delegate->data);
        }
      );

      if (env->propagate_exception()) return;

      if (result) {
        info.GetReturnValue().Set(js_to_local<Array>(result));
      }
    }
  }
};

// The engine may dispose of these on a worker thread in the middle of a
// collection, or while garbage collection is held off, and neither allows
// calling into the environment. Disposing of one therefore only defers its
// finalizer to the end of the next full collection.
template <typename R, typename C>
struct js_external_string_s : R {
  js_env_t *env;

  C *str;
  size_t len;

  js_finalize_cb finalize_cb;
  void *finalize_hint;

  js_external_string_s *next;

  js_external_string_s(js_env_t *env, void *str, size_t len, js_finalize_cb finalize_cb, void *finalize_hint)
      : env(env),
        str(static_cast<C *>(str)),
        len(len),
        finalize_cb(finalize_cb),
        finalize_hint(finalize_hint),
        next(nullptr) {}

  js_external_string_s(const js_external_string_s &) = delete;

  js_external_string_s &
  operator=(const js_external_string_s &) = delete;

  void
  finalize() {
    auto cb = std::exchange(finalize_cb, nullptr);

    if (cb) cb(env, str, finalize_hint);
  }

  void
  Dispose() override;

  const C *
  data() const override {
    return str;
  }

  size_t
  length() const override {
    return len;
  }
};

using js_external_string_utf16le_t = js_external_string_s<String::ExternalStringResource, uint16_t>;
using js_external_string_latin1_t = js_external_string_s<String::ExternalOneByteStringResource, char>;

template <>
void
js_external_string_utf16le_t::Dispose();

template <>
void
js_external_string_latin1_t::Dispose();

template <typename T>
struct js_external_strings_s {
  js_segment_array_t<T> resources;
  std::atomic<T *> disposed;
};

struct js_string_view_s {
  String::ValueView value;

  js_string_encoding_t encoding;

  const void *data;
  size_t len;

  js_string_view_s(Isolate *isolate, Local<String> string)
      : value(isolate, string),
        encoding(value.is_one_byte() ? js_latin1 : js_utf16le),
        data(value.is_one_byte() ? reinterpret_cast<const void *>(value.data8()) : reinterpret_cast<const void *>(value.data16())),
        len(value.length()) {}

  js_string_view_s(const js_string_view_s &) = delete;

  js_string_view_s &
  operator=(const js_string_view_s &) = delete;
};

// Snapshots and code caches outlive the environment that created them, so they
// are allocated on their own rather than from it.
struct js_snapshot_s {
  StartupData blob;

  js_snapshot_s(StartupData blob)
      : blob(blob) {}

  js_snapshot_s(const js_snapshot_s &) = delete;

  js_snapshot_s &
  operator=(const js_snapshot_s &) = delete;

  ~js_snapshot_s() {
    delete[] blob.data;
  }
};

struct js_code_cache_s {
  std::unique_ptr<ScriptCompiler::CachedData> cached;

  js_code_cache_s(ScriptCompiler::CachedData *cached)
      : cached(cached) {}
};

// A backing store is how memory is shared between environments, so it is taken
// in one and released in another, possibly on another thread and after the
// first is gone. It is therefore allocated on its own rather than from either.
struct js_arraybuffer_backing_store_s {
  std::shared_ptr<BackingStore> backing_store;

  js_arraybuffer_backing_store_s(std::shared_ptr<BackingStore> backing_store)
      : backing_store(std::move(backing_store)) {}

  js_arraybuffer_backing_store_s(const js_arraybuffer_backing_store_s &) = delete;

  js_arraybuffer_backing_store_s &
  operator=(const js_arraybuffer_backing_store_s &) = delete;
};

namespace {

static const uint8_t js_threadsafe_function_idle = 0x0;
static const uint8_t js_threadsafe_function_running = 0x1;
static const uint8_t js_threadsafe_function_pending = 0x2;

} // namespace

// The lifetime of a threadsafe function is shared between the loop and the
// threads holding it: it is released only once its async handle has finished
// closing and every thread has let go of it, possibly on another thread. It is
// allocated on its own for that reason.
struct js_threadsafe_function_s {
  enum class status {
    open,
    closing,
    closed,
  };

  Global<Value> function;
  js_env_t *env;

  uv_async_t async;

  std::mutex lock;
  std::condition_variable available;
  std::deque<void *> queue;
  const size_t queue_limit;

  status state;
  size_t thread_count;
  bool aborted;

  std::atomic<uint8_t> dispatch_state;

  bool handle_closing;

  void *context;
  js_finalize_cb finalize_cb;
  void *finalize_hint;

  js_threadsafe_function_cb cb;

  js_threadsafe_function_s(js_env_t *env, size_t queue_limit, size_t thread_count, js_threadsafe_function_cb cb, void *context, js_finalize_cb finalize_cb, void *finalize_hint)
      : function(),
        env(env),
        async(),
        lock(),
        available(),
        queue(),
        queue_limit(queue_limit),
        state(status::open),
        thread_count(thread_count),
        aborted(false),
        dispatch_state(js_threadsafe_function_idle),
        handle_closing(false),
        context(context),
        finalize_cb(finalize_cb),
        finalize_hint(finalize_hint),
        cb(cb) {
    int err;

    err = uv_async_init(env->loop, &async, on_async);
    assert(err == 0);

    async.data = this;

    env->retain_handle();
  }

  js_threadsafe_function_s(const js_threadsafe_function_s &) = delete;

  js_threadsafe_function_s &
  operator=(const js_threadsafe_function_s &) = delete;

  int
  push(void *data, js_threadsafe_function_call_mode_t mode) {
    {
      std::unique_lock guard(lock);

      while (state == status::open && queue_limit > 0 && queue.size() >= queue_limit) {
        if (mode == js_threadsafe_function_nonblocking) return js_queue_full;

        available.wait(guard);
      }

      if (state == status::open) {
        queue.push_back(data);

        signal();

        return 0;
      }

      if (thread_count == 0) return js_invalid_state;

      thread_count--;

      if (state != status::closed || thread_count > 0) return js_closing;
    }

    delete this;

    return js_closing;
  }

  int
  acquire() {
    std::unique_lock guard(lock);

    if (state != status::open) return js_closing;

    thread_count++;

    return 0;
  }

  int
  release(js_threadsafe_function_release_mode_t mode) {
    {
      std::unique_lock guard(lock);

      if (thread_count == 0) return js_invalid_state;

      thread_count--;

      if ((thread_count == 0 || mode == js_threadsafe_function_abort) && state == status::open) {
        state = status::closing;

        aborted = mode == js_threadsafe_function_abort;

        available.notify_all();

        signal();
      }

      if (state != status::closed || thread_count > 0) return 0;
    }

    delete this;

    return 0;
  }

  void
  ref() {
    uv_ref(reinterpret_cast<uv_handle_t *>(&async));
  }

  void
  unref() {
    uv_unref(reinterpret_cast<uv_handle_t *>(&async));
  }

  void
  close() {
    if (handle_closing) return;

    handle_closing = true;

    {
      std::unique_lock guard(lock);

      if (state == status::open) state = status::closing;

      available.notify_all();
    }

    uv_close(reinterpret_cast<uv_handle_t *>(&async), on_close);
  }

private:
  bool
  call() {
    int err;

    void *data = nullptr;

    auto popped = false;
    auto drained = false;

    {
      std::unique_lock guard(lock);

      if (!aborted && !queue.empty()) {
        data = queue.front();

        queue.pop_front();

        popped = true;

        available.notify_one();
      }

      drained = (aborted || queue.empty()) && state != status::open;
    }

    if (popped) {
      js_env_scope_t env_scope(env, {.handle_scope = true});

      auto fn = function.IsEmpty() ? nullptr : js_from_local(function.Get(env->isolate));

      if (cb) cb(env, fn, context, data);
      else {
        js_value_t *receiver;
        err = js_get_undefined(env, &receiver);
        assert(err == 0);

        err = js_call_function(env, receiver, fn, 0, nullptr, nullptr);
        (void) err;
      }
    }

    if (drained) close();

    return popped;
  }

  void
  signal() {
    int err;

    auto state = dispatch_state.fetch_or(js_threadsafe_function_pending, std::memory_order_acq_rel);

    if (state & js_threadsafe_function_running) {
      return;
    }

    err = uv_async_send(&async);
    assert(err == 0);
  }

  void
  dispatch() {
    auto done = false;

    auto iterations = 1024;

    while (!done && --iterations >= 0) {
      dispatch_state.store(js_threadsafe_function_running, std::memory_order_release);

      done = call() == false;

      if (dispatch_state.exchange(js_threadsafe_function_idle, std::memory_order_acq_rel) != js_threadsafe_function_running) {
        done = false;
      }
    }

    if (!done && !handle_closing) signal();
  }

  static void
  on_async(uv_async_t *handle) {
    auto function = reinterpret_cast<js_threadsafe_function_t *>(handle->data);

    function->dispatch();
  }

  static void
  on_close(uv_handle_t *handle) {
    auto function = reinterpret_cast<js_threadsafe_function_t *>(handle->data);

    auto env = function->env;

    std::deque<void *> queue;

    {
      std::unique_lock guard(function->lock);

      queue.swap(function->queue);
    }

    for (auto data : queue) {
      if (function->cb) function->cb(nullptr, nullptr, function->context, data);
    }

    if (function->finalize_cb) function->finalize_cb(env, function->context, function->finalize_hint);

    function->function.Reset();

    env->threadsafe_functions.erase(function);

    auto release = false;

    {
      std::unique_lock guard(function->lock);

      function->state = status::closed;

      release = function->thread_count == 0;
    }

    if (release) delete function;

    env->release_handle();
  }
};

struct js_deferred_teardown_s {
  js_env_t *env;
  js_deferred_teardown_cb cb;
  void *data;

  js_deferred_teardown_s(js_env_t *env, js_deferred_teardown_cb cb, void *data)
      : env(env),
        cb(cb),
        data(data) {
    env->ref();
  }

  ~js_deferred_teardown_s() {
    env->unref();
  }
};

struct js_inspector_channel_s : public V8Inspector::Channel {
  js_env_t *env;
  js_inspector_t *inspector;
  js_inspector_message_cb cb;
  void *data;

  js_inspector_channel_s(js_env_t *env, js_inspector_t *inspector)
      : env(env),
        inspector(inspector),
        cb(),
        data() {}

  js_inspector_channel_s(const js_inspector_channel_s &) = delete;

  js_inspector_channel_s &
  operator=(const js_inspector_channel_s &) = delete;

private: // V8 embedder API
  void
  send(const StringView &string) {
    if (cb == nullptr) return;

    std::vector<utf8_t> utf8;

    if (string.is8Bit()) {
      auto utf8_len = utf8_length_from_latin1(reinterpret_cast<const latin1_t *>(string.characters8()), string.length());

      utf8 = std::vector<utf8_t>(utf8_len + 1 /* NULL */);

      latin1_convert_to_utf8(reinterpret_cast<const latin1_t *>(string.characters8()), string.length(), utf8.data());
    } else {
      auto utf8_len = utf8_length_from_utf16le(reinterpret_cast<const utf16_t *>(string.characters16()), string.length());

      utf8 = std::vector<utf8_t>(utf8_len + 1 /* NULL */);

      utf16le_convert_to_utf8(reinterpret_cast<const utf16_t *>(string.characters16()), string.length(), utf8.data());
    }

    env->call_into_native<void>(
      [&] {
        cb(env, inspector, reinterpret_cast<char *>(utf8.data()), utf8.size() - 1 /* NULL */, data);
      },
      true /* detached */
    );
  }

  void
  sendResponse(int callId, std::unique_ptr<StringBuffer> message) override {
    send(message->string());
  }

  void
  sendNotification(std::unique_ptr<StringBuffer> message) override {
    send(message->string());
  }

  void
  flushProtocolNotifications() override {}
};

struct js_inspector_client_s : public V8InspectorClient {
  js_env_t *env;

  bool paused;

  std::list<js_inspector_t *> sessions;

  std::unique_ptr<V8Inspector> inspector;

  js_inspector_client_s(js_env_t *env)
      : env(env),
        paused(),
        sessions(),
        inspector(V8Inspector::create(env->isolate, this)) {
    inspector->contextCreated(V8ContextInfo(env->context.Get(env->isolate), 1, StringView()));
  }

private:
  static bool
  on_pause(js_inspector_t *session);

private: // V8 embedder API
  v8::Local<v8::Context>
  ensureDefaultContextInGroup(int contextGroupId) override {
    return env->context.Get(env->isolate);
  }

  void
  runMessageLoopOnPause(int contextGroupId) override {
    if (paused || sessions.empty()) return;

    paused = true;

    while (paused) {
      for (auto &session : sessions) {
        paused = on_pause(session) && paused;
      }

      env->run_macrotasks();
    }

    paused = false;
  }

  void
  quitMessageLoopOnPause() override {
    paused = false;
  }
};

struct js_inspector_s {
  js_env_t *env;
  js_inspector_channel_t channel;
  js_inspector_paused_cb cb;

  void *data;

  std::shared_ptr<js_inspector_client_t> client;

  std::unique_ptr<V8InspectorSession> session;

  bool paused;

  js_inspector_s(js_env_t *env)
      : env(env),
        channel(env, this),
        cb(),
        data(),
        session(),
        paused(false) {
    if (env->inspector == nullptr) env->inspector = std::make_shared<js_inspector_client_t>(env);

    client = env->inspector;

    client->sessions.push_back(this);
  }

  ~js_inspector_s() {
    client->sessions.remove(this);

    if (client->sessions.empty()) env->inspector = nullptr;
  }

  js_inspector_s(const js_inspector_s &) = delete;

  js_inspector_s &
  operator=(const js_inspector_s &) = delete;

  void
  connect() {
    session = client->inspector->connect(
      1,
      &channel,
      StringView(),
      V8Inspector::kFullyTrusted,
      V8Inspector::kNotWaitingForDebugger
    );
  }

  void
  attach(Local<Context> context, StringView name = StringView()) {
    client->inspector->contextCreated(V8ContextInfo(context, 1, name));
  }

  void
  detach(Local<Context> context) {
    client->inspector->contextDestroyed(context);
  }

  void
  send(const char *message, size_t len) {
    if (len == size_t(-1)) len = strlen(message);

    auto utf16_len = utf16_length_from_utf8(reinterpret_cast<const utf8_t *>(message), len);

    auto utf16 = std::vector<utf16_t>(utf16_len);

    utf8_convert_to_utf16le(reinterpret_cast<const utf8_t *>(message), len, utf16.data());

    // JavaScript evaluated by the inspector must receive the exceptions thrown
    // into it rather than have them reported as uncaught.
    env->depth++;

    session->dispatchProtocolMessage(StringView(utf16.data(), utf16_len));

    env->depth--;

    if (env->depth == 0) env->stack_emptied();
  }
};

bool
js_inspector_client_s::on_pause(js_inspector_t *session) {
  if (session->cb == nullptr) return false;

  return session->env->call_into_native<bool>(
    [&] {
      return session->cb(session->env, session, session->data);
    },
    true /* detached */
  );
}

namespace {

static void
js_garbage_collection_tracking_prologue(Isolate *isolate, GCType type, GCCallbackFlags flags, void *data);

static void
js_garbage_collection_tracking_epilogue(Isolate *isolate, GCType type, GCCallbackFlags flags, void *data);

} // namespace

struct js_garbage_collection_tracking_s {
  js_env_t *env;

  js_garbage_collection_tracking_options_t options;

  void *data;

  js_garbage_collection_tracking_s(js_env_t *env, js_garbage_collection_tracking_options_t options, void *data)
      : env(env),
        options(options),
        data(data) {
    auto filter = static_cast<GCType>(GCType::kGCTypeScavenge | GCType::kGCTypeMarkSweepCompact);

    env->isolate->AddGCPrologueCallback(js_garbage_collection_tracking_prologue, this, filter);
    env->isolate->AddGCEpilogueCallback(js_garbage_collection_tracking_epilogue, this, filter);
  }

  js_garbage_collection_tracking_s(const js_garbage_collection_tracking_s &) = delete;

  ~js_garbage_collection_tracking_s() {
    env->isolate->RemoveGCPrologueCallback(js_garbage_collection_tracking_prologue, this);
    env->isolate->RemoveGCEpilogueCallback(js_garbage_collection_tracking_epilogue, this);
  }

  js_garbage_collection_tracking_s &
  operator=(const js_garbage_collection_tracking_s &) = delete;
};

struct js_microtask_s {
  js_env_t *env;
  js_task_cb cb;
  void *data;

  js_microtask_s(js_env_t *env, js_task_cb cb, void *data)
      : env(env),
        cb(cb),
        data(data) {}

  js_microtask_s(const js_microtask_s &) = delete;

  js_microtask_s &
  operator=(const js_microtask_s &) = delete;

  static void
  on_run(void *data);
};

struct js_allocations_s {
  js_segment_array_t<js_context_t> contexts;
  js_segment_array_t<js_script_t> scripts;
  js_segment_array_t<js_module_t> modules;
  js_segment_array_t<js_ref_t> references;
  js_segment_array_t<js_deferred_t> deferreds;
  js_segment_array_t<js_string_view_t> string_views;
  js_segment_array_t<js_garbage_collection_tracking_t> garbage_collection_tracking;
  js_segment_array_t<js_deferred_teardown_t> deferred_teardowns;
  js_segment_array_t<js_inspector_t> inspectors;
  js_segment_array_t<js_microtask_t> microtasks;
  js_external_strings_s<js_external_string_utf16le_t> external_strings_utf16le;
  js_external_strings_s<js_external_string_latin1_t> external_strings_latin1;

  js_segment_array_t<js_callback_t> callbacks;
  js_segment_array_t<js_typed_callback_t> typed_callbacks;
  js_segment_array_t<js_finalizer_t> finalizers;
  js_segment_array_t<js_delegate_t> delegates;

  js_segment_array_t<js_handle_scope_slot_t> handle_scopes;
  js_segment_array_t<js_continuation_scope_t> continuation_scopes;
};

namespace {

static js_allocations_t *
js__create_allocations() {
  return new js_allocations_t();
}

static void
js__shrink_allocations(js_allocations_t *allocations) {
  allocations->contexts.shrink();
  allocations->scripts.shrink();
  allocations->modules.shrink();
  allocations->references.shrink();
  allocations->deferreds.shrink();
  allocations->string_views.shrink();
  allocations->garbage_collection_tracking.shrink();
  allocations->deferred_teardowns.shrink();
  allocations->inspectors.shrink();
  allocations->microtasks.shrink();
  allocations->external_strings_utf16le.resources.shrink();
  allocations->external_strings_latin1.resources.shrink();
  allocations->callbacks.shrink();
  allocations->typed_callbacks.shrink();
  allocations->finalizers.shrink();
  allocations->delegates.shrink();
  allocations->handle_scopes.shrink();
  allocations->continuation_scopes.shrink();
}

static void
js__finalize_allocations(js_allocations_t *allocations) {
  allocations->finalizers.each([](js_finalizer_t *finalizer) {
    finalizer->finalize();
  });

  allocations->delegates.each([](js_delegate_t *delegate) {
    delegate->finalize();
  });

  allocations->external_strings_utf16le.resources.each([](js_external_string_utf16le_t *string) {
    string->finalize();
  });

  allocations->external_strings_latin1.resources.each([](js_external_string_latin1_t *string) {
    string->finalize();
  });
}

static void
js__close_threadsafe_functions(js_env_t *env) {
  for (auto function : env->threadsafe_functions) function->close();
}

static void
js__release_allocations(js_allocations_t *allocations) {
  allocations->callbacks.clear();
  allocations->microtasks.clear();
  allocations->inspectors.clear();
  allocations->deferred_teardowns.clear();
  allocations->garbage_collection_tracking.clear();
  allocations->string_views.clear();
  allocations->deferreds.clear();
  allocations->references.clear();
  allocations->modules.clear();
  allocations->scripts.clear();
  allocations->contexts.clear();

  // The engine may still reach these until the isolate is disposed: typed
  // callbacks through the signatures its compiler threads read, and finalizers
  // through second pass callbacks that are still pending, which any collection
  // runs first. They therefore only let go of their handles here and are freed
  // along with the allocations. External strings are left alone entirely, as
  // the engine still disposes of them when the isolate is disposed.

  allocations->typed_callbacks.each([](js_typed_callback_t *callback) {
    callback->instance.Reset();
  });

  allocations->finalizers.each([](js_finalizer_t *finalizer) {
    finalizer->value.Reset();
  });

  allocations->delegates.each([](js_delegate_t *delegate) {
    delegate->value.Reset();
  });
}

static void
js__destroy_allocations(js_allocations_t *allocations) {
  delete allocations;
}

template <typename T, typename F>
static inline void
js__drain_external_strings(js_external_strings_s<T> &strings, F finalize) {
  auto string = strings.disposed.exchange(nullptr, std::memory_order_acquire);

  while (string) {
    auto next = string->next;

    finalize(string);

    strings.resources.free(string);

    string = next;
  }
}

static void
js__finalize_external_strings(js_env_t *env) {
  auto finalize = [env](auto string) {
    if (string->finalize_cb == nullptr) return;

    env->call_into_finalizer([&] {
      string->finalize();
    });
  };

  js__drain_external_strings(env->allocations->external_strings_utf16le, finalize);
  js__drain_external_strings(env->allocations->external_strings_latin1, finalize);
}

} // namespace

void
js_callback_s::destroy() {
  env->allocations->callbacks.free(this);
}

void
js_typed_callback_s::destroy() {
  env->allocations->typed_callbacks.free(this);
}

void
js_finalizer_s::destroy() {
  env->allocations->finalizers.free(this);
}

void
js_delegate_s::destroy() {
  env->allocations->delegates.free(this);
}

template <typename T>
static inline void
js__defer_external_string(js_external_strings_s<T> &strings, T *string) {
  auto next = strings.disposed.load(std::memory_order_relaxed);

  do {
    string->next = next;
  } while (!strings.disposed.compare_exchange_weak(next, string, std::memory_order_release, std::memory_order_relaxed));
}

template <>
void
js_external_string_utf16le_t::Dispose() {
  js__defer_external_string(env->allocations->external_strings_utf16le, this);
}

template <>
void
js_external_string_latin1_t::Dispose() {
  js__defer_external_string(env->allocations->external_strings_latin1, this);
}

void
js_microtask_s::on_run(void *data) {
  auto task = static_cast<js_microtask_t *>(data);

  auto env = task->env;

  // A microtask is not part of the call that queued it, so nothing is there to
  // receive its exceptions. V8 would drop them, so report them as uncaught.
  env->call_into_native<void>(
    [&] {
      task->cb(env, task->data);
    },
    true /* detached */
  );

  Local<Value> error;

  if (env->take_exception().ToLocal(&error)) env->uncaught_exception(error);

  env->allocations->microtasks.free(task);
}

namespace {

static inline MaybeLocal<String>
js__checked_string(js_env_t *env, MaybeLocal<String> string) {
  int err;

  if (string.IsEmpty() && !env->is_exception_pending()) {
    err = js_throw_range_error(env, NULL, "Invalid string length");
    assert(err == 0);
  }

  return string;
}

template <int N>
static inline Local<String>
js_to_string_utf8_literal(js_env_t *env, const char (&literal)[N], bool internalize = false) {
  auto type = internalize ? NewStringType::kInternalized : NewStringType::kNormal;

  return String::NewFromUtf8Literal(env->isolate, literal, type);
}

static inline MaybeLocal<String>
js_to_string_utf8(js_env_t *env, const char *data, int len = -1, bool internalize = false) {
  auto type = internalize ? NewStringType::kInternalized : NewStringType::kNormal;

  return js__checked_string(env, String::NewFromUtf8(env->isolate, data, type, len));
}

static inline MaybeLocal<String>
js_to_string_utf8(js_env_t *env, const char *data, size_t len, bool internalize = false) {
  if (len == size_t(-1)) return js_to_string_utf8(env, data, -1, internalize);

  int err;

  if (len > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid string length");
    assert(err == 0);

    return MaybeLocal<String>();
  }

  return js_to_string_utf8(env, data, static_cast<int>(len), internalize);
}

static inline MaybeLocal<String>
js_to_string_utf8(js_env_t *env, const utf8_t *data, size_t len, bool internalize = false) {
  return js_to_string_utf8(env, reinterpret_cast<const char *>(data), len, internalize);
}

static inline MaybeLocal<String>
js_to_string_utf16le(js_env_t *env, const utf16_t *data, int len = -1, bool internalize = false) {
  auto type = internalize ? NewStringType::kInternalized : NewStringType::kNormal;

  return js__checked_string(env, String::NewFromTwoByte(env->isolate, data, type, len));
}

static inline MaybeLocal<String>
js_to_string_utf16le(js_env_t *env, const utf16_t *data, size_t len, bool internalize = false) {
  if (len == size_t(-1)) return js_to_string_utf16le(env, data, -1, internalize);

  int err;

  if (len > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid string length");
    assert(err == 0);

    return MaybeLocal<String>();
  }

  return js_to_string_utf16le(env, data, static_cast<int>(len), internalize);
}

static inline MaybeLocal<String>
js_to_string_latin1(js_env_t *env, const latin1_t *data, int len = -1, bool internalize = false) {
  auto type = internalize ? NewStringType::kInternalized : NewStringType::kNormal;

  return js__checked_string(env, String::NewFromOneByte(env->isolate, data, type, len));
}

static inline MaybeLocal<String>
js_to_string_latin1(js_env_t *env, const latin1_t *data, size_t len, bool internalize = false) {
  if (len == size_t(-1)) return js_to_string_latin1(env, data, -1, internalize);

  int err;

  if (len > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid string length");
    assert(err == 0);

    return MaybeLocal<String>();
  }

  return js_to_string_latin1(env, data, static_cast<int>(len), internalize);
}

} // namespace

namespace {

static const char *js_platform_identifier = "v8";

static const char *js_platform_version = V8::GetVersion();

static const js_platform_options_t js_platform_default_options = {
  .version = 1,
};

template <auto js_platform_options_t::*P, typename T>
static inline T
js_option(const js_platform_options_t *options, int min_version, T fallback = T(js_platform_default_options.*P)) {
  return T(options && options->version >= min_version ? options->*P : fallback);
}

} // namespace

extern "C" int
js_create_platform(uv_loop_t *loop, const js_platform_options_t *options, js_platform_t **result) {
  auto flags = std::string();

  // Don't freeze the flags after initialising the platform. This is both not
  // needed and also ensures that V8 doesn't attempt to call `mprotect()`, which
  // isn't allowed on iOS in unprivileged processes.
  flags += "--no-freeze-flags-after-init";

  if (js_option<&js_platform_options_t::expose_garbage_collection, bool>(options, 0)) {
    flags += " --expose-gc";
  }

  if (js_option<&js_platform_options_t::trace_garbage_collection, bool>(options, 0)) {
    flags += " --trace-gc";
  }

  if (js_option<&js_platform_options_t::optimize_for_memory, bool>(options, 1)) {
    flags += " --lite-mode";
  } else if (js_option<&js_platform_options_t::disable_optimizing_compiler, bool>(options, 0)) {
    flags += " --jitless";
  } else {
    if (js_option<&js_platform_options_t::trace_optimizations, bool>(options, 0)) {
      flags += " --trace-opt";
    }

    if (js_option<&js_platform_options_t::trace_deoptimizations, bool>(options, 0)) {
      flags += " --trace-deopt";
    }
  }

  if (js_option<&js_platform_options_t::enable_sampling_profiler, bool>(options, 0)) {
    flags += " --prof";

    auto interval = js_option<&js_platform_options_t::sampling_profiler_interval, int>(options, 0);

    if (interval > 0) {
      flags += " --prof_sampling_interval=" + std::to_string(interval);
    }
  }

  V8::SetFlagsFromString(flags.c_str());

  *result = new js_platform_t(options ? *options : js_platform_options_t(), loop);

  return 0;
}

extern "C" int
js_destroy_platform(js_platform_t *platform) {
  platform->close();

  return 0;
}

extern "C" int
js_get_platform_identifier(js_platform_t *platform, const char **result) {
  *result = js_platform_identifier;

  return 0;
}

extern "C" int
js_get_platform_version(js_platform_t *platform, const char **result) {
  *result = js_platform_version;

  return 0;
}

extern "C" int
js_get_platform_limits(js_platform_t *platform, js_platform_limits_t *result) {
  result->arraybuffer_length = ArrayBuffer::kMaxByteLength;
  result->string_length = String::kMaxLength;

  return 0;
}

extern "C" int
js_get_platform_loop(js_platform_t *platform, uv_loop_t **result) {
  *result = platform->loop;

  return 0;
}

namespace {

static const js_env_options_t js_env_default_options = {
  .version = 0,
};

template <auto js_env_options_t::*P, typename T>
static inline T
js_option(const js_env_options_t *options, int min_version, T fallback = T(js_env_default_options.*P)) {
  return T(options && options->version >= min_version ? options->*P : fallback);
}

} // namespace

// The addresses are kept null-terminated, as the engine expects.
struct js_external_references_s {
  std::vector<intptr_t> addresses{0};
};

extern "C" int
js_create_external_references(js_external_references_t **result) {
  *result = new js_external_references_t();

  return 0;
}

extern "C" int
js_add_external_reference(js_external_references_t *references, const void *address) {
  auto &addresses = references->addresses;

  addresses.back() = reinterpret_cast<intptr_t>(address);

  addresses.push_back(0);

  return 0;
}

extern "C" int
js_get_external_references(js_external_references_t *references, const intptr_t **data, size_t *len) {
  auto &addresses = references->addresses;

  if (data) *data = addresses.data();
  if (len) *len = addresses.size() - 1;

  return 0;
}

extern "C" int
js_destroy_external_references(js_external_references_t *references) {
  delete references;

  return 0;
}

struct js_rebind_handlers_s {
  struct entry {
    js_rebind_cb cb;
    void *data;
  };

  std::vector<entry> entries;
};

extern "C" int
js_create_rebind_handlers(js_rebind_handlers_t **result) {
  *result = new js_rebind_handlers_t();

  return 0;
}

extern "C" int
js_add_rebind_handler(js_rebind_handlers_t *handlers, js_rebind_cb cb, void *data) {
  handlers->entries.push_back({cb, data});

  return 0;
}

extern "C" int
js_destroy_rebind_handlers(js_rebind_handlers_t *handlers) {
  delete handlers;

  return 0;
}

namespace {

// Context data slot layout, shared by `js_take_snapshot` (which `AddData`s in
// this order) and `js_rebind_from_snapshot` (which reads it back). The metadata
// array and the wrapper and continuation symbols occupy fixed slots; each
// serialized module record follows in iteration order, so module `i` lands at
// `js_snapshot_data_modules + i`. Each prepared script's `UnboundScript`
// follows the modules, so script `j` lands at `js_snapshot_data_modules +
// module_count + j`; the consumer recovers `module_count` from the length of
// the module id list.
enum {
  js_snapshot_data_metadata = 0,
  js_snapshot_data_wrapper = 1,
  js_snapshot_data_continuation = 2,
  js_snapshot_data_modules = 3,
};

// Isolate data slot layout, holding the host-defined options of each serialized
// unit in the same order as the records above: module `i` at
// `js_snapshot_data_module_options + i` and script `j` at
// `js_snapshot_data_module_options + module_count + j`.
//
// The options need a slot of their own because they are a `PrimitiveArray`,
// which no public accessor hands back from a deserialized `Module` or
// `UnboundScript`, and the consumer needs the very array the engine embedded in
// the unit for a handler registered after restore to be the one dynamic
// `import()` finds. They ride the isolate rather than the context because V8
// keeps every `Script` on the isolate, which puts the options in the startup
// snapshot; referencing them from the context snapshot instead trips a debug
// check forbidding context-to-startup pointers outside the root array.
enum {
  js_snapshot_data_module_options = 0,
};

// Metadata array layout: the manifests and id lists `js_rebind_from_snapshot`
// replays, indexed within the metadata array stored at
// `js_snapshot_data_metadata`.
enum {
  js_snapshot_metadata_functions = 0,
  js_snapshot_metadata_wraps = 1,
  js_snapshot_metadata_module_ids = 2,
  js_snapshot_metadata_script_ids = 3,
};

// Reads back the host-defined options a unit was serialized with. The handler
// slot is cleared: it indexes `js_env_t::dynamic_import_handlers`, whose entries
// are native callbacks that cannot survive a snapshot, and clearing it both
// keeps a stale index from being dispatched through and lets the embedder
// register a handler again, the slot being write-once.
static Local<PrimitiveArray>
js_restore_host_defined_options(Isolate *isolate, size_t index) {
  Local<Data> data;
  if (!isolate->GetDataFromSnapshotOnce<Data>(index).ToLocal(&data)) return Local<PrimitiveArray>();

  auto options = *reinterpret_cast<Local<PrimitiveArray> *>(&data);

  // A synthetic module was serialized with a zero-length stand-in, and so has no
  // options to restore.
  if (options->Length() < js_host_defined_options_len) return Local<PrimitiveArray>();

  options->Set(isolate, js_host_defined_option_dynamic_import, Undefined(isolate));

  return options;
}

// Asks each handler, in order, to claim a reconstructed binding - described by
// the populated `info` (its type tag, the resolved callbacks, and any holder) -
// and supply its `data` / `finalize_hint`. Returns an empty payload when none
// claim it.
static js_binding_payload_t
js_rebind(const js_rebind_handlers_t *handlers, js_env_t *env, const js_rebind_info_t &info) {
  if (handlers != nullptr) {
    for (const auto &entry : handlers->entries) {
      js_binding_payload_t result = {nullptr, nullptr};

      if (entry.cb(env, &info, entry.data, &result)) {
        return result;
      }
    }
  }

  return {nullptr, nullptr};
}

// Finds a native address's position in the combined external-reference array, so
// it can be named in a snapshot manifest. Every snapshotted callback must be a
// registered reference.
static uint32_t
js_external_reference_index(js_env_t *env, const void *address) {
  auto value = reinterpret_cast<intptr_t>(address);

  size_t index = 0;
  while (index < env->snapshot.external_references.size() && env->snapshot.external_references[index] != value) {
    index++;
  }

  assert(index < env->snapshot.external_references.size());

  return uint32_t(index);
}

// Resolves an index in the combined external-reference array back to its
// address, the inverse of `js_external_reference_index`. A negative index
// denotes an absent callback and resolves to null.
static void *
js_external_reference(js_env_t *env, int64_t index) {
  return index < 0 ? nullptr : reinterpret_cast<void *>(env->snapshot.external_references[size_t(index)]);
}

// The serialized form of a delegate's internal field: its callbacks' positions
// in the combined external-reference array (-1 for a null callback). `data` and
// `finalize_hint` are not serializable and are re-supplied on load.
struct js_delegate_fields_t {
  int32_t version;
  int32_t get;
  int32_t has;
  int32_t set;
  int32_t delete_property;
  int32_t own_keys;
  int32_t finalize_cb;
};

static StartupData
js_serialize_internal_field(Local<Object> holder, int index, void *data) {
  auto env = js_env_t::from(Isolate::GetCurrent());

  auto delegate = reinterpret_cast<js_delegate_t *>(holder->GetAlignedPointerFromInternalField(index, js_delegate_type_tag));

  auto reference = [&](const void *address) {
    return address ? int32_t(js_external_reference_index(env, address)) : -1;
  };

  js_delegate_fields_t fields = {
    delegate->callbacks.version,
    reference(reinterpret_cast<const void *>(delegate->callbacks.get)),
    reference(reinterpret_cast<const void *>(delegate->callbacks.has)),
    reference(reinterpret_cast<const void *>(delegate->callbacks.set)),
    reference(reinterpret_cast<const void *>(delegate->callbacks.delete_property)),
    reference(reinterpret_cast<const void *>(delegate->callbacks.own_keys)),
    reference(reinterpret_cast<const void *>(delegate->finalize_cb)),
  };

  // The engine releases the payload with `delete[]`.
  auto payload = new char[sizeof(fields)];

  memcpy(payload, &fields, sizeof(fields));

  return StartupData{payload, int(sizeof(fields))};
}

static void
js_deserialize_internal_field(Local<Object> holder, int index, StartupData payload, void *data) {
  if (payload.raw_size != int(sizeof(js_delegate_fields_t))) return;

  auto handlers = reinterpret_cast<const js_rebind_handlers_t *>(data);

  auto env = js_env_t::from(Isolate::GetCurrent());

  auto fields = reinterpret_cast<const js_delegate_fields_t *>(payload.data);

  auto resolve = [&](int32_t reference) -> void * {
    return js_external_reference(env, reference);
  };

  js_delegate_callbacks_t callbacks = {};
  callbacks.version = fields->version;
  callbacks.get = reinterpret_cast<js_delegate_get_cb>(resolve(fields->get));
  callbacks.has = reinterpret_cast<js_delegate_has_cb>(resolve(fields->has));
  callbacks.set = reinterpret_cast<js_delegate_set_cb>(resolve(fields->set));
  callbacks.delete_property = reinterpret_cast<js_delegate_delete_property_cb>(resolve(fields->delete_property));
  callbacks.own_keys = reinterpret_cast<js_delegate_own_keys_cb>(resolve(fields->own_keys));

  auto finalize_cb = reinterpret_cast<js_finalize_cb>(resolve(fields->finalize_cb));

  js_rebind_info_t info = {};
  info.version = 0;
  info.type = js_binding_delegate;
  info.delegate.callbacks = callbacks;
  info.delegate.holder = js_from_local(holder);

  auto rebound = js_rebind(handlers, env, info);

  auto delegate = env->allocations->delegates.alloc(env, callbacks, rebound.data, finalize_cb, rebound.finalize_hint);

  holder->SetAlignedPointerInInternalField(index, delegate, js_delegate_type_tag);

  delegate->attach_to(env->isolate, holder);
}

// Builds the null-terminated external-reference array V8 needs: libjs's stable
// core addresses first, then the embedder's, in a fixed order shared by snapshot
// production and consumption. Snapshot manifest entries index into the result.
static void
js_build_external_references(std::vector<intptr_t> &result, const js_external_references_t *references) {
  result.clear();

  result.push_back(reinterpret_cast<intptr_t>(&js_callback_t::on_call));
  result.push_back(reinterpret_cast<intptr_t>(&js_env_t::on_uncaught_exception));
  result.push_back(reinterpret_cast<intptr_t>(&js_env_t::on_promise_reject));
  result.push_back(reinterpret_cast<intptr_t>(&js_module_t::on_dynamic_import));
  result.push_back(reinterpret_cast<intptr_t>(&js_module_t::on_import_meta));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_get<Name>));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_set<Name>));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_delete<Name>));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_enumerate));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_get_indexed));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_set_indexed));
  result.push_back(reinterpret_cast<intptr_t>(&js_delegate_t::on_delete_indexed));

  if (references) {
    result.insert(result.end(), references->addresses.begin(), references->addresses.end() - 1);
  }

  result.push_back(0);
}

// Rebuilds native binding state after deserializing a snapshot, from the data
// `js_take_snapshot` attaches: a `[function manifest, wrap manifest]` array at
// index 0, the wrapper `Private` symbol at index 1, and the continuation
// `Private` symbol at index 2.
//
//   - function manifest: flat `[slot, cb-index]` pairs; rebuilds the function
//     side table, with `data` from the rebind handlers.
//   - wrapper symbol: adopted as `env->wrapper` so deserialized wrapped objects'
//     private properties resolve.
//   - continuation symbol: adopted as `env->continuation` so deserialized
//     continuation snapshots resolve.
//   - wrap manifest: flat `[object, slot, cb-index]` triples; rebuilds the
//     finalizer side table and re-arms each finalizer (`cb-index` < 0 means no
//     finalize callback).
static void
js_rebind_from_snapshot(js_env_t *env, const js_rebind_handlers_t *handlers) {
  auto isolate = env->isolate;

  auto scope = HandleScope(isolate);

  auto context = env->current_context();

  Local<Value> value;
  if (!context->GetDataFromSnapshotOnce<Value>(js_snapshot_data_metadata).ToLocal(&value)) return;
  if (!value->IsArray()) return;

  auto metadata = value.As<Array>();

  auto functions = metadata->Get(context, js_snapshot_metadata_functions).ToLocalChecked().As<Array>();
  auto wraps = metadata->Get(context, js_snapshot_metadata_wraps).ToLocalChecked().As<Array>();

  // Adopt the serialized wrapper symbol so private properties on deserialized
  // wrapped objects, keyed by it, resolve.
  Local<Private> wrapper;
  if (context->GetDataFromSnapshotOnce<Private>(js_snapshot_data_wrapper).ToLocal(&wrapper)) {
    env->wrapper.Reset(isolate, wrapper);
  }

  // Adopt the serialized continuation symbol so continuation snapshots taken
  // before the snapshot, such as those held by pending promise reactions, can
  // still be read.
  Local<Private> continuation;
  if (context->GetDataFromSnapshotOnce<Private>(js_snapshot_data_continuation).ToLocal(&continuation)) {
    env->continuation.Reset(isolate, continuation);
  }

  for (uint32_t i = 0; i + 1 < functions->Length(); i += 2) {
    auto slot = uint32_t(functions->Get(context, i).ToLocalChecked().As<Integer>()->Value());
    auto cb_index = functions->Get(context, i + 1).ToLocalChecked().As<Integer>()->Value();

    auto cb = reinterpret_cast<js_function_cb>(js_external_reference(env, cb_index));

    js_rebind_info_t info = {};
    info.version = 0;
    info.type = js_binding_function;
    info.function.cb = cb;

    auto data = js_rebind(handlers, env, info).data;

    if (env->bindings.functions.entries.size() <= slot) {
      env->bindings.functions.entries.resize(slot + 1, nullptr);
    }

    env->bindings.functions.entries[slot] = env->allocations->callbacks.alloc(env, cb, data, slot);
  }

  for (uint32_t i = 0; i + 2 < wraps->Length(); i += 3) {
    auto object = wraps->Get(context, i).ToLocalChecked().As<Object>();
    auto slot = uint32_t(wraps->Get(context, i + 1).ToLocalChecked().As<Integer>()->Value());
    auto cb_index = wraps->Get(context, i + 2).ToLocalChecked().As<Integer>()->Value();

    auto finalize_cb = reinterpret_cast<js_finalize_cb>(js_external_reference(env, cb_index));

    js_rebind_info_t info = {};
    info.version = 0;
    info.type = js_binding_finalizer;
    info.finalizer.cb = finalize_cb;
    info.finalizer.holder = js_from_local(object);

    auto payload = js_rebind(handlers, env, info);

    auto finalizer = env->allocations->finalizers.alloc(env, payload.data, finalize_cb, payload.finalize_hint);

    finalizer->index = slot;

    if (env->bindings.finalizers.entries.size() <= slot) {
      env->bindings.finalizers.entries.resize(slot + 1, nullptr);
    }

    env->bindings.finalizers.entries[slot] = finalizer;

    finalizer->attach_to(isolate, object);
  }

  // Module records: rebuild a `js_module_t` for each serialized module, paired by
  // index with its id symbol. Only fully evaluated modules are serialized, so
  // their callbacks are never invoked again and are left empty; the embedder
  // reconnects its handles to the records by id via `js_get_module_by_id`.
  auto modules = metadata->Get(context, js_snapshot_metadata_module_ids).ToLocalChecked().As<Array>();

  for (uint32_t i = 0; i < modules->Length(); i++) {
    auto id = modules->Get(context, i).ToLocalChecked().As<Symbol>();

    Local<Module> module;
    if (!context->GetDataFromSnapshotOnce<Module>(js_snapshot_data_modules + i).ToLocal(&module)) continue;

    auto options = js_restore_host_defined_options(isolate, js_snapshot_data_module_options + i);

    // Recover the name from the module's resource name (the same string passed at
    // creation, for both source-text and synthetic modules).
    std::string name;

    auto resource = module->GetResourceName();
    if (!resource.IsEmpty() && resource->IsString()) {
      auto string = resource.As<String>();
      auto length = string->Utf8LengthV2(isolate);
      name.resize(length);
      string->WriteUtf8V2(isolate, name.data(), length, String::WriteFlags::kReplaceInvalidUtf8);
    }

    auto record = env->allocations->modules.alloc(isolate, module, id, options, std::move(name));

    env->modules.emplace(module->GetIdentityHash(), record);
  }

  // Prepared scripts: rebuild a `js_script_t` for each serialized `UnboundScript`,
  // paired by index with its id symbol. A prepared script carries no callbacks
  // and no per-instance `data`, so there is nothing to rebind; the embedder
  // reconnects its handles to the records by id via `js_get_script_by_id`. The
  // records follow the modules in the data slots, so they begin at
  // `js_snapshot_data_modules + module_count`.
  auto scripts = metadata->Get(context, js_snapshot_metadata_script_ids).ToLocalChecked().As<Array>();

  for (uint32_t j = 0; j < scripts->Length(); j++) {
    auto id = scripts->Get(context, j).ToLocalChecked().As<Symbol>();

    Local<Data> data;
    if (!context->GetDataFromSnapshotOnce<Data>(js_snapshot_data_modules + modules->Length() + j).ToLocal(&data)) continue;

    auto script = *reinterpret_cast<Local<UnboundScript> *>(&data);

    auto options = js_restore_host_defined_options(isolate, js_snapshot_data_module_options + modules->Length() + j);

    // Recover the name from the script's resource name (the same string passed
    // as the file name at preparation), exactly as modules recover theirs.
    std::string name;

    auto resource = script->GetScriptName();
    if (!resource.IsEmpty() && resource->IsString()) {
      auto string = resource.As<String>();
      auto length = string->Utf8LengthV2(isolate);
      name.resize(length);
      string->WriteUtf8V2(isolate, name.data(), length, String::WriteFlags::kReplaceInvalidUtf8);
    }

    env->allocations->scripts.alloc(isolate, script, id, options, std::move(name));
  }
}

} // namespace

extern "C" int
js_create_env(uv_loop_t *loop, js_platform_t *platform, const js_env_options_t *options, js_env_t **result) {
  Isolate::CreateParams params;

  params.array_buffer_allocator_shared = std::make_shared<js_allocator_t>();

  auto memory_limit = js_option<&js_env_options_t::memory_limit, size_t>(options, 0);

  if (memory_limit > 0) {
    params.constraints.ConfigureDefaultsFromHeapSize(0, memory_limit);

    // The code range is shared by every isolate in the process and is created
    // by the first one that asks for it, so its size must not depend on the
    // heap limit of a single isolate. In jitless mode, asking for one at all
    // also moves the process-wide code cage away from where isolates without
    // a code range expect it.
    params.constraints.set_code_range_size_in_bytes(0);
  } else {
    auto constrained_memory = uv_get_constrained_memory();
    auto total_memory = uv_get_total_memory();

    if (constrained_memory > 0 && constrained_memory < total_memory) {
      total_memory = constrained_memory;
    }

    if (total_memory > 0) {
      params.constraints.ConfigureDefaults(total_memory, 0);
    }
  }

  auto user_references = js_option<&js_env_options_t::external_references, const js_external_references_t *>(options, 1);

  auto snapshot = js_option<&js_env_options_t::snapshot, const void *>(options, 1);
  auto snapshot_len = js_option<&js_env_options_t::snapshot_len, size_t>(options, 1);

  // The combined core + embedder reference array. Built whenever a snapshot is
  // consumed (the blob references libjs's core addresses) or the embedder
  // supplies references. Moved onto the env below so it outlives the lazy
  // deserialization that reads it.
  std::vector<intptr_t> external_references;

  if (snapshot || user_references) {
    js_build_external_references(external_references, user_references);
    params.external_references = external_references.data();
  }

  // Must outlive `Isolate::Initialize()` below; the snapshot bytes themselves
  // must outlive the environment, as V8 deserializes from them lazily.
  StartupData startup_data;

  if (snapshot) {
    startup_data.data = static_cast<const char *>(snapshot);
    startup_data.raw_size = static_cast<int>(snapshot_len);

    params.snapshot_blob = &startup_data;
  }

  auto isolate = Isolate::Allocate();

  auto tasks = new js_task_runner_t(loop, true);

  std::unique_lock guard(platform->lock);

  platform->foreground.emplace(isolate, std::move(tasks));

  guard.unlock();

  Isolate::Initialize(isolate, params);

  js_isolate_scope_t isolate_scope(isolate);

  isolate->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);

  isolate->AddMessageListener(js_env_t::on_uncaught_exception);

  isolate->SetPromiseRejectCallback(js_env_t::on_promise_reject);

  isolate->SetHostImportModuleDynamicallyCallback(js_module_t::on_dynamic_import);

  isolate->SetHostInitializeImportMetaObjectCallback(js_module_t::on_import_meta);

  auto rebind_handlers = js_option<&js_env_options_t::rebind_handlers, const js_rebind_handlers_t *>(options, 1);

  // The reference buffer is moved, not copied, so the pointer handed to V8 above
  // stays valid for the lifetime of the env. The rebind handlers are needed
  // during construction (the delegate deserialize hook fires inside
  // `Context::New`) as well as for the function and wrap rebuild below.
  auto env = new js_env_t(loop, platform, isolate, std::move(external_references), rebind_handlers);

  if (snapshot) js_rebind_from_snapshot(env, rebind_handlers);

  *result = env;

  return 0;
}

extern "C" int
js_destroy_env(js_env_t *env) {
  env->close_maybe();

  return 0;
}

namespace {

static const js_snapshot_options_t js_snapshot_default_options = {
  .version = 0,
};

template <auto js_snapshot_options_t::*P, typename T>
static inline T
js_option(const js_snapshot_options_t *options, int min_version, T fallback = T(js_snapshot_default_options.*P)) {
  return T(options && options->version >= min_version ? options->*P : fallback);
}

} // namespace

extern "C" int
js_create_snapshot(uv_loop_t *loop, js_platform_t *platform, const js_snapshot_options_t *options, js_env_t **result) {
  Isolate::CreateParams params;

  params.array_buffer_allocator_shared = std::make_shared<js_allocator_t>();

  auto user_references = js_option<&js_snapshot_options_t::external_references, const js_external_references_t *>(options, 0);

  // The producer always needs the combined core + embedder references: `on_call`
  // and the isolate callbacks installed below are serialized by index. Moved onto
  // the env after construction so it outlives `CreateBlob`.
  std::vector<intptr_t> external_references;
  js_build_external_references(external_references, user_references);
  params.external_references = external_references.data();

  // Allocate the isolate ourselves and register its task runner *before* it is
  // initialised, exactly as `js_create_env` does: the snapshot creator
  // initialises and enters the isolate, which makes V8 call
  // `GetForegroundTaskRunner` (an `operator[]` insert), and a later `emplace`
  // would not overwrite that null entry. We therefore use the non-owning
  // creator and dispose the isolate ourselves at teardown.
  auto isolate = Isolate::Allocate();

  auto tasks = new js_task_runner_t(loop, true);

  std::unique_lock guard(platform->lock);

  platform->foreground.emplace(isolate, std::move(tasks));

  guard.unlock();

  auto creator = new SnapshotCreator(isolate, params);

  isolate->SetMicrotasksPolicy(MicrotasksPolicy::kExplicit);

  isolate->AddMessageListener(js_env_t::on_uncaught_exception);

  isolate->SetPromiseRejectCallback(js_env_t::on_promise_reject);

  isolate->SetHostImportModuleDynamicallyCallback(js_module_t::on_dynamic_import);

  isolate->SetHostInitializeImportMetaObjectCallback(js_module_t::on_import_meta);

  auto env = new js_env_t(loop, platform, isolate, std::move(external_references), nullptr);

  env->snapshot.creator = creator;

  env->snapshot.function_code_handling =
    js_option<&js_snapshot_options_t::function_code_handling, js_snapshot_function_code_handling_t>(options, 0) == js_snapshot_keep_function_code
      ? SnapshotCreator::FunctionCodeHandling::kKeep
      : SnapshotCreator::FunctionCodeHandling::kClear;

  *result = env;

  return 0;
}

extern "C" int
js_take_snapshot(js_env_t *env, const void **data, size_t *len, js_snapshot_t **result) {
  auto creator = env->snapshot.creator;

  auto isolate = env->isolate;

  {
    auto scope = HandleScope(isolate);

    auto context = env->context.Get(isolate);

    // Snapshot metadata, built while the context is still entered and replayed by
    // `js_rebind_from_snapshot` on load: a 3-element array
    // `[function manifest, wrap manifest, module ids]`, plus the wrapper and
    // continuation symbols and each module record attached as their own data
    // slots.

    // Function manifest: `[slot, cb-index]` pairs, `cb-index` indexing the
    // combined external-reference array.
    auto functions = Array::New(isolate);

    uint32_t fn = 0;

    for (uint32_t slot = 0; slot < env->bindings.functions.entries.size(); slot++) {
      auto callback = env->bindings.functions.entries[slot];

      if (callback == nullptr) continue;

      auto cb_index = js_external_reference_index(env, reinterpret_cast<const void *>(callback->cb));

      functions->Set(context, fn++, Integer::NewFromUnsigned(isolate, slot)).Check();
      functions->Set(context, fn++, Integer::NewFromUnsigned(isolate, cb_index)).Check();
    }

    // Wrap manifest: `[object, slot, cb-index]` triples, the wrapped object
    // stored inline so the consumer gets a handle to re-arm its finalizer
    // (`cb-index` -1 when there is no finalize callback).
    auto wraps = Array::New(isolate);

    uint32_t wn = 0;

    for (uint32_t slot = 0; slot < env->bindings.finalizers.entries.size(); slot++) {
      auto finalizer = env->bindings.finalizers.entries[slot];

      if (finalizer == nullptr || finalizer->value.IsEmpty()) continue;

      auto cb_index = finalizer->finalize_cb
                        ? int32_t(js_external_reference_index(env, reinterpret_cast<const void *>(finalizer->finalize_cb)))
                        : -1;

      wraps->Set(context, wn++, finalizer->value.Get(isolate)).Check();
      wraps->Set(context, wn++, Integer::NewFromUnsigned(isolate, slot)).Check();
      wraps->Set(context, wn++, Integer::New(isolate, cb_index)).Check();
    }

    // A synthetic module has no host-defined options of its own, but every unit
    // still takes an options slot to keep the slot layout uniform; a zero-length
    // array stands in, which the consumer reads back as "no options".
    auto no_host_defined_options = PrimitiveArray::New(isolate, 0);

    // Module ids: the id symbol of every module, in iteration order. Each
    // module's compiled record is added below as snapshot data at index
    // `js_snapshot_data_modules + i`, so the consumer pairs `ids[i]` with the
    // module at the same offset.
    auto modules = Array::New(isolate);

    std::vector<Local<Module>> module_records;
    std::vector<Local<PrimitiveArray>> module_options;

    uint32_t mn = 0;

    for (const auto &entry : env->modules) {
      auto module = entry.second;

      auto record = module->module.Get(isolate);

      // Only fully evaluated modules survive a snapshot: their callbacks are
      // never invoked again, and other states (instantiating, mid-top-level-await,
      // errored) carry no meaningful warmed-up result.
      if (record->GetStatus() != Module::Status::kEvaluated) continue;

      modules->Set(context, mn++, module->id.Get(isolate)).Check();
      module_records.push_back(record);

      module_options.push_back(
        module->host_defined_options.IsEmpty()
          ? no_host_defined_options
          : module->host_defined_options.Get(isolate)
      );
    }

    // Script ids: the id symbol of every prepared script, in iteration order.
    // Each script's compiled `UnboundScript` is added below as snapshot data at
    // index `js_snapshot_data_modules + module_count + j`, so the consumer
    // pairs `ids[j]` with the script at the same offset.
    auto scripts = Array::New(isolate);

    std::vector<Local<UnboundScript>> script_records;
    std::vector<Local<PrimitiveArray>> script_options;

    uint32_t sn = 0;

    env->allocations->scripts.each([&](js_script_t *script) {
      scripts->Set(context, sn++, script->id.Get(isolate)).Check();
      script_records.push_back(script->script.Get(isolate));
      script_options.push_back(script->host_defined_options.Get(isolate));
    });

    auto metadata = Array::New(isolate);
    metadata->Set(context, js_snapshot_metadata_functions, functions).Check();
    metadata->Set(context, js_snapshot_metadata_wraps, wraps).Check();
    metadata->Set(context, js_snapshot_metadata_module_ids, modules).Check();
    metadata->Set(context, js_snapshot_metadata_script_ids, scripts).Check();

    // The wrapper and continuation symbols are `Private`s, not `Value`s, so they
    // ride their own data slots rather than the metadata array.
    auto wrapper = env->wrapper.Get(isolate);
    auto continuation = env->continuation.Get(isolate);

    context->Exit();

    creator->SetDefaultContext(context, SerializeInternalFieldsCallback(js_serialize_internal_field));

    // `AddData` assigns indices in call order; assert that order matches the
    // shared slot layout the consumer reads back.
    auto metadata_index = creator->AddData(context, metadata);
    assert(metadata_index == size_t(js_snapshot_data_metadata));

    auto wrapper_index = creator->AddData(context, wrapper);
    assert(wrapper_index == size_t(js_snapshot_data_wrapper));

    auto continuation_index = creator->AddData(context, continuation);
    assert(continuation_index == size_t(js_snapshot_data_continuation));

    for (size_t i = 0; i < module_records.size(); i++) {
      auto module_index = creator->AddData(context, module_records[i]);
      assert(module_index == size_t(js_snapshot_data_modules) + i);
    }

    for (size_t j = 0; j < script_records.size(); j++) {
      auto script_index = creator->AddData(context, script_records[j]);
      assert(script_index == size_t(js_snapshot_data_modules) + module_records.size() + j);
    }

    for (size_t i = 0; i < module_options.size(); i++) {
      auto options_index = creator->AddData(module_options[i]);
      assert(options_index == size_t(js_snapshot_data_module_options) + i);
    }

    for (size_t j = 0; j < script_options.size(); j++) {
      auto options_index = creator->AddData(script_options[j]);
      assert(options_index == size_t(js_snapshot_data_module_options) + module_options.size() + j);
    }
  }

  // Release every Global into the isolate before serializing: `CreateBlob()`
  // takes ownership of the default context and rejects any lingering global
  // handles into the serialized heap. The per-env privates are re-created from
  // scratch when the blob is booted, and the side table's weak handles on each
  // function instance are no longer needed (the table is rebuilt on load).
  env->wrapper.Reset();
  env->delegate.Reset();
  env->tag.Reset();
  env->continuation.Reset();
  env->exception.Reset();
  env->default_module_id.Reset();
  env->context.Reset();

  env->unhandled_promises.clear();

  for (auto callback : env->bindings.functions.entries) {
    if (callback) callback->instance.Reset();
  }

  env->allocations->finalizers.each([](js_finalizer_t *finalizer) {
    finalizer->value.Reset();
  });

  env->allocations->delegates.each([](js_delegate_t *delegate) {
    delegate->value.Reset();
  });

  env->allocations->references.each([](js_ref_t *reference) {
    reference->value.Reset();
  });

  env->allocations->deferreds.each([](js_deferred_t *deferred) {
    deferred->resolver.Reset();
  });

  env->allocations->contexts.each([](js_context_t *context) {
    context->context.Reset();
  });

  for (auto function : env->threadsafe_functions) function->function.Reset();

  for (auto &entry : env->modules) {
    entry.second->module.Reset();
    entry.second->id.Reset();
  }

  env->allocations->scripts.each([](js_script_t *script) {
    script->script.Reset();
    script->id.Reset();
  });

  // Must run outside any handle scope.
  auto snapshot = new js_snapshot_t(creator->CreateBlob(env->snapshot.function_code_handling));

  // Consume the environment. The destructor deletes the creator, which disposes
  // the isolate.
  env->close_maybe();

  *data = snapshot->blob.data;
  *len = size_t(snapshot->blob.raw_size);

  *result = snapshot;

  return 0;
}

extern "C" int
js_release_snapshot(js_snapshot_t *snapshot) {
  delete snapshot;

  return 0;
}

extern "C" int
js_on_uncaught_exception(js_env_t *env, js_uncaught_exception_cb cb, void *data) {
  env->callbacks.uncaught_exception = cb;
  env->callbacks.uncaught_exception_data = data;

  return 0;
}

extern "C" int
js_on_unhandled_rejection(js_env_t *env, js_unhandled_rejection_cb cb, void *data) {
  env->callbacks.unhandled_rejection = cb;
  env->callbacks.unhandled_rejection_data = data;

  return 0;
}

extern "C" int
js_on_stack_emptied(js_env_t *env, js_stack_emptied_cb cb, void *data) {
  env->callbacks.stack_emptied = cb;
  env->callbacks.stack_emptied_data = data;

  return 0;
}

extern "C" int
js_on_dynamic_import(js_env_t *env, js_dynamic_import_cb cb, void *data) {
  env->callbacks.dynamic_import = cb;
  env->callbacks.dynamic_import_data = data;

  return 0;
}

extern "C" int
js_get_env_loop(js_env_t *env, uv_loop_t **result) {
  *result = env->loop;

  return 0;
}

extern "C" int
js_get_env_platform(js_env_t *env, js_platform_t **result) {
  *result = env->platform;

  return 0;
}

namespace {

static inline int
js__error(js_env_t *env) {
  return env->is_exception_pending() ? js_pending_exception : js_uncaught_exception;
}

} // namespace

namespace {

// Handlers are interned, so the table is bounded by the number of distinct
// handlers rather than by the number of units sharing one. An entry is reachable
// for as long as any unit stamped with its index survives, and so is only
// released with the environment.

static uint32_t
js__intern_dynamic_import(js_env_t *env, js_dynamic_import_cb cb, void *data) {
  auto &handlers = env->dynamic_import_handlers;

  for (uint32_t i = 0; i < handlers.size(); i++) {
    if (handlers[i].first == cb && handlers[i].second == data) return i;
  }

  handlers.emplace_back(cb, data);

  return static_cast<uint32_t>(handlers.size() - 1);
}

static int
js__on_dynamic_import(js_env_t *env, Local<PrimitiveArray> host_defined_options, js_dynamic_import_cb cb, void *data) {
  int err;

  // A handler is write-once, so that a unit cannot be taken over by whoever
  // reaches it second.

  auto value = host_defined_options->Get(env->isolate, js_host_defined_option_dynamic_import);

  if (value->IsUint32()) {
    err = js_throw_error(env, NULL, "Dynamic import handler has already been registered");
    assert(err == 0);

    return js__error(env);
  }

  auto index = js__intern_dynamic_import(env, cb, data);

  host_defined_options->Set(
    env->isolate,
    js_host_defined_option_dynamic_import,
    Integer::NewFromUnsigned(env->isolate, index)
  );

  return 0;
}

template <typename T>
static inline T *
js__open_handle_scope(js_env_t *env) {
  auto slot = env->allocations->handle_scopes.push();

  return new (slot) T(env->isolate);
}

template <typename T>
static inline void
js__close_handle_scope(js_env_t *env, T *scope) {
  scope->~T();

  env->allocations->handle_scopes.pop();
}

} // namespace

extern "C" int
js_open_handle_scope(js_env_t *env, js_handle_scope_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js__open_handle_scope<js_handle_scope_t>(env);

  return 0;
}

extern "C" int
js_close_handle_scope(js_env_t *env, js_handle_scope_t *scope) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  js__close_handle_scope(env, scope);

  return 0;
}

extern "C" int
js_open_escapable_handle_scope(js_env_t *env, js_escapable_handle_scope_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js__open_handle_scope<js_escapable_handle_scope_t>(env);

  return 0;
}

extern "C" int
js_close_escapable_handle_scope(js_env_t *env, js_escapable_handle_scope_t *scope) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  js__close_handle_scope(env, scope);

  return 0;
}

extern "C" int
js_escape_handle(js_env_t *env, js_escapable_handle_scope_t *scope, js_value_t *escapee, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(escapee);

  *result = js_from_local(scope->scope.Escape(local));

  return 0;
}

extern "C" int
js_create_context(js_env_t *env, js_context_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto context = Context::New(env->isolate);

  if (context.IsEmpty()) return js__error(env);

  *result = env->allocations->contexts.alloc(env, context);

  return 0;
}

extern "C" int
js_destroy_context(js_env_t *env, js_context_t *context) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->allocations->contexts.free(context);

  return 0;
}

extern "C" int
js_enter_context(js_env_t *env, js_context_t *context) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  context->context.Get(env->isolate)->Enter();

  return 0;
}

extern "C" int
js_exit_context(js_env_t *env, js_context_t *context) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  context->context.Get(env->isolate)->Exit();

  return 0;
}

extern "C" int
js_get_bindings(js_env_t *env, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  *result = js_from_local(context->GetExtrasBindingObject());

  return 0;
}

extern "C" int
js_run_script(js_env_t *env, const char *file, size_t len, int offset, js_value_t *source, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto string = js_to_string_utf8(env, file, len, true);

  if (string.IsEmpty()) return js__error(env);

  auto origin = ScriptOrigin(
    string.ToLocalChecked(),
    offset,
    0,
    false,
    -1,
    Local<Value>(),
    false,
    false,
    false,
    Local<Data>()
  );

  auto compiler_source = ScriptCompiler::Source(js_to_local<String>(source), origin);

  auto compiled = env->try_catch<Script>(
    [&] {
      return ScriptCompiler::Compile(context, &compiler_source);
    }
  );

  if (compiled.IsEmpty()) return js__error(env);

  auto local = env->call_into_javascript<Value>(
    [&] {
      return compiled.ToLocalChecked()->Run(context);
    }
  );

  if (local.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_prepare_script(js_env_t *env, const char *file, size_t len, int offset, js_value_t *source, js_script_t **result) {
  return js_prepare_script_with_code_cache(env, file, len, offset, source, nullptr, 0, nullptr, result);
}

extern "C" int
js_prepare_script_with_code_cache(js_env_t *env, const char *file, size_t len, int offset, js_value_t *source, const void *cached_data, size_t cached_data_len, bool *cache_rejected, js_script_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, file, len, true);

  if (string.IsEmpty()) return js__error(env);

  // Mint a unique identifier for the script and stamp it into the host-defined
  // options so it can be recovered as the referrer of any dynamic import(). The
  // identifier is embedder state, not part of any code cache, so it is minted
  // afresh on every load whether or not the compile is served from a cache. So
  // is the handler slot beside it, which starts empty either way and must be
  // registered again for every load.

  auto id = Symbol::New(env->isolate, string.ToLocalChecked());

  auto host_defined_options = PrimitiveArray::New(env->isolate, js_host_defined_options_len);

  host_defined_options->Set(env->isolate, js_host_defined_option_id, id);

  auto origin = ScriptOrigin(
    string.ToLocalChecked(),
    offset,
    0,
    false,
    -1,
    Local<Value>(),
    false,
    false,
    false,
    host_defined_options
  );

  // If the caller supplied a code cache, hand it to the engine as a consume
  // hint. Ownership of the `CachedData` wrapper transfers to the `Source`, but
  // the underlying buffer stays owned by the caller (`BufferNotOwned`).

  ScriptCompiler::CachedData *cached = nullptr;

  if (cached_data) {
    cached = new ScriptCompiler::CachedData(
      static_cast<const uint8_t *>(cached_data),
      static_cast<int>(cached_data_len),
      ScriptCompiler::CachedData::BufferNotOwned
    );
  }

  auto compiler_source = ScriptCompiler::Source(js_to_local<String>(source), origin, cached);

  auto options = cached
                   ? ScriptCompiler::kConsumeCodeCache
                   : ScriptCompiler::kNoCompileOptions;

  // Compile to a context-independent script so the handle can be run in any
  // context entered when it is later run.

  auto compiled = env->try_catch<UnboundScript>(
    [&] {
      return ScriptCompiler::CompileUnboundScript(env->isolate, &compiler_source, options);
    }
  );

  if (compiled.IsEmpty()) return js__error(env);

  // A code cache is a hint, never correctness: on any mismatch the engine
  // silently recompiles from source, so report the rejection but do not fail.

  if (cache_rejected) {
    auto data = compiler_source.GetCachedData();

    *cache_rejected = data == nullptr ? false : data->rejected;
  }

  std::string script_name;

  if (len == size_t(-1)) {
    script_name = std::string(file);
  } else {
    script_name = std::string(file, len);
  }

  auto script = env->allocations->scripts.alloc(env->isolate, compiled.ToLocalChecked(), id, host_defined_options, std::move(script_name));

  *result = script;

  return 0;
}

static int
js__create_code_cache(ScriptCompiler::CachedData *cached, const void **data, size_t *len, js_code_cache_t **result) {
  auto cache = new js_code_cache_t(cached);

  *data = cached->data;
  *len = size_t(cached->length);

  *result = cache;

  return 0;
}

extern "C" int
js_create_script_code_cache(js_env_t *env, js_script_t *script, const void **data, size_t *len, js_code_cache_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto unbound = script->script.Get(env->isolate);

  // The cache holds compiled bytecode only; the script's identifier is embedder
  // state and is not serialized.

  auto cached = ScriptCompiler::CreateCodeCache(unbound);

  if (cached == nullptr) {
    err = js_throw_error(env, NULL, "Failed to create code cache");
    assert(err == 0);

    return js__error(env);
  }

  return js__create_code_cache(cached, data, len, result);
}

extern "C" int
js_release_code_cache(js_code_cache_t *cache) {
  delete cache;

  return 0;
}

extern "C" int
js_run_prepared_script(js_env_t *env, js_script_t *script, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto compiled = script->script.Get(env->isolate)->BindToCurrentContext();

  auto local = env->call_into_javascript<Value>(
    [&] {
      return compiled->Run(context);
    }
  );

  if (local.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_delete_script(js_env_t *env, js_script_t *script) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->allocations->scripts.free(script);

  return 0;
}

extern "C" int
js_get_script_name(js_env_t *env, js_script_t *script, const char **result) {
  // Allow continuing even with a pending exception

  *result = script->name.data();

  return 0;
}

extern "C" int
js_get_script_id(js_env_t *env, js_script_t *script, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(script->id.Get(env->isolate));

  return 0;
}

extern "C" int
js_get_script_by_id(js_env_t *env, js_value_t *id, js_script_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  auto symbol = js_to_local<Symbol>(id);

  js_script_t *found = nullptr;

  env->allocations->scripts.each([&](js_script_t *script) {
    if (script->id.Get(env->isolate) == symbol) found = script;
  });

  if (found) {
    *result = found;

    return 0;
  }

  err = js_throw_error(env, NULL, "Could not find script");
  assert(err == 0);

  return js__error(env);
}

extern "C" int
js_on_script_dynamic_import(js_env_t *env, js_script_t *script, js_dynamic_import_cb cb, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  return js__on_dynamic_import(env, script->host_defined_options.Get(env->isolate), cb, data);
}

extern "C" int
js_create_module(js_env_t *env, const char *name, size_t len, int offset, js_value_t *source, js_module_meta_cb cb, void *data, js_module_t **result) {
  return js_create_module_with_code_cache(env, name, len, offset, source, nullptr, 0, nullptr, cb, data, result);
}

extern "C" int
js_create_module_with_code_cache(js_env_t *env, const char *name, size_t len, int offset, js_value_t *source, const void *cached_data, size_t cached_data_len, bool *cache_rejected, js_module_meta_cb cb, void *data, js_module_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, name, len, true);

  if (string.IsEmpty()) return js__error(env);

  // Mint a unique identifier for the module and stamp it into the host-defined
  // options so it can be recovered as the referrer of any dynamic import(). The
  // identifier is embedder state, not part of any code cache, so it is minted
  // afresh on every load whether or not the compile is served from a cache. So
  // is the handler slot beside it, which starts empty either way and must be
  // registered again for every load.

  auto id = Symbol::New(env->isolate, string.ToLocalChecked());

  auto host_defined_options = PrimitiveArray::New(env->isolate, js_host_defined_options_len);

  host_defined_options->Set(env->isolate, js_host_defined_option_id, id);

  auto origin = ScriptOrigin(
    string.ToLocalChecked(),
    offset,
    0,
    false,
    -1,
    Local<Value>(),
    false,
    false,
    true,
    host_defined_options
  );

  // If the caller supplied a code cache, hand it to the engine as a consume
  // hint. Ownership of the `CachedData` wrapper transfers to the `Source`, but
  // the underlying buffer stays owned by the caller (`BufferNotOwned`).

  ScriptCompiler::CachedData *cached = nullptr;

  if (cached_data) {
    cached = new ScriptCompiler::CachedData(
      static_cast<const uint8_t *>(cached_data),
      static_cast<int>(cached_data_len),
      ScriptCompiler::CachedData::BufferNotOwned
    );
  }

  auto compiler_source = ScriptCompiler::Source(js_to_local<String>(source), origin, cached);

  auto options = cached
                   ? ScriptCompiler::kConsumeCodeCache
                   : ScriptCompiler::kNoCompileOptions;

  auto compiled = env->try_catch<Module>(
    [&] {
      return ScriptCompiler::CompileModule(env->isolate, &compiler_source, options);
    }
  );

  if (compiled.IsEmpty()) return js__error(env);

  // A code cache is a hint, never correctness: on any mismatch the engine
  // silently recompiles from source, so report the rejection but do not fail.

  if (cache_rejected) {
    auto cache = compiler_source.GetCachedData();

    *cache_rejected = cache == nullptr ? false : cache->rejected;
  }

  auto local = compiled.ToLocalChecked();

  std::string module_name;

  if (len == size_t(-1)) {
    module_name = std::string(name);
  } else {
    module_name = std::string(name, len);
  }

  auto module = env->allocations->modules.alloc(env->isolate, local, id, host_defined_options, std::move(module_name));

  module->callbacks.meta = cb;
  module->callbacks.meta_data = data;

  env->modules.emplace(local->GetIdentityHash(), module);

  *result = module;

  return 0;
}

extern "C" int
js_create_module_code_cache(js_env_t *env, js_module_t *module, const void **data, size_t *len, js_code_cache_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto local = module->module.Get(env->isolate);

  // Synthetic modules have no source and so cannot be serialized.

  if (!local->IsSourceTextModule()) {
    err = js_throw_error(env, NULL, "Cannot create a code cache for a synthetic module");
    assert(err == 0);

    return js__error(env);
  }

  // The unbound module script is only available while the module is unevaluated,
  // i.e. its status is not kEvaluating, kEvaluated or kErrored.

  if (local->GetStatus() >= Module::kEvaluating) {
    err = js_throw_error(env, NULL, "Cannot create a code cache for an evaluated module");
    assert(err == 0);

    return js__error(env);
  }

  auto unbound = local->GetUnboundModuleScript();

  // The cache holds compiled bytecode only; the module's identifier is embedder
  // state and is not serialized.

  auto cached = ScriptCompiler::CreateCodeCache(unbound);

  if (cached == nullptr) {
    err = js_throw_error(env, NULL, "Failed to create code cache");
    assert(err == 0);

    return js__error(env);
  }

  return js__create_code_cache(cached, data, len, result);
}

extern "C" int
js_create_synthetic_module(js_env_t *env, const char *name, size_t len, js_value_t *const export_names[], size_t export_names_len, js_module_evaluate_cb cb, void *data, js_module_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, name, len, true);

  if (string.IsEmpty()) return js__error(env);

  auto id = Symbol::New(env->isolate, string.ToLocalChecked());

  auto local_export_names = reinterpret_cast<Local<String> *>(const_cast<js_value_t **>(export_names));

  auto local = Module::CreateSyntheticModule(
    env->isolate,
    string.ToLocalChecked(),
    MemorySpan<const Local<String>>(
      std::vector(local_export_names, local_export_names + export_names_len).begin(),
      export_names_len
    ),
    js_module_t::on_evaluate
  );

  std::string module_name;

  if (len == size_t(-1)) {
    module_name = name;
  } else {
    module_name = std::string(name, len);
  }

  auto module = env->allocations->modules.alloc(env->isolate, local, id, Local<PrimitiveArray>(), std::move(module_name));

  module->callbacks.evaluate = cb;
  module->callbacks.evaluate_data = data;

  env->modules.emplace(local->GetIdentityHash(), module);

  *result = module;

  return 0;
}

extern "C" int
js_delete_module(js_env_t *env, js_module_t *module) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env, {.handle_scope = true});

  auto local = module->module.Get(env->isolate);

  auto range = env->modules.equal_range(local->GetIdentityHash());

  for (auto it = range.first; it != range.second; ++it) {
    if (it->second->module == local) {
      env->modules.erase(it);
      break;
    }
  }

  env->allocations->modules.free(module);

  return 0;
}

extern "C" int
js_get_module_name(js_env_t *env, js_module_t *module, const char **result) {
  // Allow continuing even with a pending exception

  *result = module->name.data();

  return 0;
}

extern "C" int
js_get_module_id(js_env_t *env, js_module_t *module, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(module->id.Get(env->isolate));

  return 0;
}

extern "C" int
js_get_module_by_id(js_env_t *env, js_value_t *id, js_module_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  auto symbol = js_to_local<Symbol>(id);

  for (const auto &entry : env->modules) {
    auto module = entry.second;

    if (module->id.Get(env->isolate) == symbol) {
      *result = module;

      return 0;
    }
  }

  err = js_throw_error(env, NULL, "Could not find module");
  assert(err == 0);

  return js__error(env);
}

extern "C" int
js_get_default_module_id(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(env->default_module_identifier());

  return 0;
}

extern "C" int
js_get_module_namespace(js_env_t *env, js_module_t *module, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto local = module->module.Get(env->isolate);

  if (local->GetStatus() < Module::Status::kInstantiated) {
    err = js_throw_error(env, NULL, "Cannot get the namespace of an uninstantiated module");
    assert(err == 0);

    return js__error(env);
  }

  *result = js_from_local(local->GetModuleNamespace());

  return 0;
}

extern "C" int
js_set_module_export(js_env_t *env, js_module_t *module, js_value_t *name, js_value_t *value) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto local = module->module.Get(env->isolate);

  auto success = env->try_catch<bool>(
    [&] {
      return local->SetSyntheticModuleExport(env->isolate, js_to_local<String>(name), js_to_local(value));
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_instantiate_module(js_env_t *env, js_module_t *module, js_module_resolve_cb cb, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = module->module.Get(env->isolate);

  auto status = local->GetStatus();

  if (status == Module::Status::kInstantiating || status == Module::Status::kEvaluating) {
    err = js_throw_error(env, NULL, "Cannot instantiate a module that is already being instantiated or evaluated");
    assert(err == 0);

    return js__error(env);
  }

  module->callbacks.resolve = cb;
  module->callbacks.resolve_data = data;

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->InstantiateModule(context, js_module_t::on_resolve);
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_run_module(js_env_t *env, js_module_t *module, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto module_local = module->module.Get(env->isolate);

  auto status = module_local->GetStatus();

  if (status != Module::Status::kInstantiated && status != Module::Status::kEvaluated && status != Module::Status::kErrored) {
    err = js_throw_error(env, NULL, status == Module::Status::kEvaluating ? "Cannot run a module that is already evaluating" : "Cannot run an uninstantiated module");
    assert(err == 0);

    return js__error(env);
  }

  auto local = env->call_into_javascript<Value>(
    [&] {
      return module_local->Evaluate(context);
    }
  );

  if (local.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_on_module_dynamic_import(js_env_t *env, js_module_t *module, js_dynamic_import_cb cb, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  // Synthetic modules have no source and so can never be the referrer of a
  // dynamic import().

  if (module->host_defined_options.IsEmpty()) {
    err = js_throw_error(env, NULL, "Cannot register a dynamic import handler for a synthetic module");
    assert(err == 0);

    return js__error(env);
  }

  return js__on_dynamic_import(env, module->host_defined_options.Get(env->isolate), cb, data);
}

extern "C" int
js_create_reference(js_env_t *env, js_value_t *value, uint32_t count, js_ref_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto reference = env->allocations->references.alloc(env->isolate, js_to_local(value), count);

  if (reference->count == 0) reference->set_weak();

  *result = reference;

  return 0;
}

extern "C" int
js_delete_reference(js_env_t *env, js_ref_t *reference) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->allocations->references.free(reference);

  return 0;
}

extern "C" int
js_reference_ref(js_env_t *env, js_ref_t *reference, uint32_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  reference->count++;

  if (reference->count == 1) reference->clear_weak();

  if (result) *result = reference->count;

  return 0;
}

extern "C" int
js_reference_unref(js_env_t *env, js_ref_t *reference, uint32_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  if (reference->count > 0) {
    reference->count--;

    if (reference->count == 0) reference->set_weak();
  }

  if (result) *result = reference->count;

  return 0;
}

extern "C" int
js_get_reference_value(js_env_t *env, js_ref_t *reference, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  if (reference->value.IsEmpty()) {
    *result = nullptr;
  } else {
    *result = js_from_local(reference->value.Get(env->isolate));
  }

  return 0;
}

extern "C" int
js_define_class(js_env_t *env, const char *name, size_t len, js_function_cb constructor, void *data, js_property_descriptor_t const properties[], size_t properties_len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto callback = env->allocations->callbacks.alloc(env, constructor, data);

  auto tpl = callback->to_function_template(env->isolate);

  if (name) {
    auto string = js_to_string_utf8(env, name, len, true);

    if (string.IsEmpty()) {
      callback->destroy();

      return js__error(env);
    }

    tpl->SetClassName(string.ToLocalChecked());
  }

  std::vector<js_property_descriptor_t> static_properties;

  for (size_t i = 0; i < properties_len; i++) {
    const js_property_descriptor_t *property = &properties[i];

    if ((property->attributes & js_static) != 0) {
      static_properties.push_back(*property);
      continue;
    }

    auto attributes = PropertyAttribute::None;

    if ((property->attributes & js_writable) == 0 && property->getter == nullptr && property->setter == nullptr) {
      attributes = static_cast<PropertyAttribute>(attributes | PropertyAttribute::ReadOnly);
    }

    if ((property->attributes & js_enumerable) == 0) {
      attributes = static_cast<PropertyAttribute>(attributes | PropertyAttribute::DontEnum);
    }

    if ((property->attributes & js_configurable) == 0) {
      attributes = static_cast<PropertyAttribute>(attributes | PropertyAttribute::DontDelete);
    }

    auto name = js_to_local<Name>(property->name);

    if (property->getter || property->setter) {
      Local<FunctionTemplate> getter;
      Local<FunctionTemplate> setter;

      if (property->getter) {
        auto callback = env->allocations->callbacks.alloc(env, property->getter, property->data);

        getter = callback->to_function_template(env->isolate);
      }

      if (property->setter) {
        auto callback = env->allocations->callbacks.alloc(env, property->setter, property->data);

        setter = callback->to_function_template(env->isolate);
      }

      tpl->PrototypeTemplate()->SetAccessorProperty(name, getter, setter, attributes);
    } else if (property->method) {
      auto callback = env->allocations->callbacks.alloc(env, property->method, property->data);

      auto method = callback->to_function_template(env->isolate, Signature::New(env->isolate, tpl));

      tpl->PrototypeTemplate()->Set(name, method, attributes);
    } else {
      auto value = js_to_local(property->value);

      tpl->PrototypeTemplate()->Set(name, value, attributes);
    }
  }

  auto function = env->try_catch<Function>(
    [&] {
      return tpl->GetFunction(context);
    }
  );

  if (function.IsEmpty()) return js__error(env);

  *result = js_from_local(function.ToLocalChecked());

  return js_define_properties(env, *result, static_properties.data(), static_properties.size());
}

extern "C" int
js_define_properties(js_env_t *env, js_value_t *object, js_property_descriptor_t const properties[], size_t properties_len) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  if (properties_len == 0) return 0;

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  for (size_t i = 0; i < properties_len; i++) {
    const js_property_descriptor_t *property = &properties[i];

    auto name = js_to_local<Name>(property->name);

    auto success = Nothing<bool>();

    if (property->getter || property->setter) {
      Local<Function> getter;
      Local<Function> setter;

      if (property->getter) {
        auto callback = env->allocations->callbacks.alloc(env, property->getter, property->data);

        getter = callback->to_function(env->isolate, context).ToLocalChecked();
      }

      if (property->setter) {
        auto callback = env->allocations->callbacks.alloc(env, property->setter, property->data);

        setter = callback->to_function(env->isolate, context).ToLocalChecked();
      }

      auto descriptor = PropertyDescriptor(getter, setter);

      descriptor.set_enumerable((property->attributes & js_enumerable) != 0);
      descriptor.set_configurable((property->attributes & js_configurable) != 0);

      success = env->call_into_javascript<bool>(
        [&] {
          return local->DefineProperty(context, name, descriptor);
        }
      );
    } else if (property->method) {
      auto callback = env->allocations->callbacks.alloc(env, property->method, property->data);

      auto method = callback->to_function(env->isolate, context).ToLocalChecked();

      auto descriptor = PropertyDescriptor(method, (property->attributes & js_writable) != 0);

      descriptor.set_enumerable((property->attributes & js_enumerable) != 0);
      descriptor.set_configurable((property->attributes & js_configurable) != 0);

      success = env->call_into_javascript<bool>(
        [&] {
          return local->DefineProperty(context, name, descriptor);
        }
      );
    } else {
      auto value = js_to_local(property->value);

      if (
        (property->attributes & js_writable) &&
        (property->attributes & js_enumerable) &&
        (property->attributes & js_configurable)
      ) {
        success = env->call_into_javascript<bool>(
          [&] {
            return local->CreateDataProperty(context, name, value);
          }
        );
      } else {
        auto descriptor = PropertyDescriptor(value, (property->attributes & js_writable) != 0);

        descriptor.set_enumerable((property->attributes & js_enumerable) != 0);
        descriptor.set_configurable((property->attributes & js_configurable) != 0);

        success = env->call_into_javascript<bool>(
          [&] {
            return local->DefineProperty(context, name, descriptor);
          }
        );
      }
    }

    if (success.IsNothing()) return js__error(env);
  }

  return 0;
}

extern "C" int
js_wrap(js_env_t *env, js_value_t *object, void *data, js_finalize_cb finalize_cb, void *finalize_hint, js_ref_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto context = env->current_context();

  auto key = env->wrapper.Get(env->isolate);

  auto local = js_to_local<Object>(object);

  auto has = env->try_catch<bool>(
    [&] {
      return local->HasPrivate(context, key);
    }
  );

  if (has.IsNothing()) return js__error(env);

  if (has.ToChecked()) {
    err = js_throw_errorf(env, NULL, "Object is already wrapped");
    assert(err == 0);

    return js__error(env);
  }

  auto finalizer = env->allocations->finalizers.alloc(env, data, finalize_cb, finalize_hint);

  finalizer->index = env->bindings.finalizers.add(finalizer);

  auto token = Integer::NewFromUnsigned(env->isolate, finalizer->index);

  auto success = env->try_catch<bool>(
    [&] {
      return local->SetPrivate(context, key, token);
    }
  );

  if (success.IsNothing()) {
    finalizer->destroy();

    return js__error(env);
  }

  finalizer->attach_to(env->isolate, local);

  if (result) return js_create_reference(env, object, 0, result);

  return 0;
}

extern "C" int
js_unwrap(js_env_t *env, js_value_t *object, void **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto context = env->current_context();

  auto key = env->wrapper.Get(env->isolate);

  auto local = js_to_local<Object>(object);

  auto token = env->try_catch<Value>(
    [&] {
      return local->GetPrivate(context, key);
    }
  );

  if (token.IsEmpty()) return js__error(env);

  auto value = token.ToLocalChecked();

  if (!value->IsUint32()) {
    err = js_throw_type_errorf(env, NULL, "Object is not wrapped");
    assert(err == 0);

    return js__error(env);
  }

  auto index = value.As<Uint32>()->Value();

  auto &entries = env->bindings.finalizers.entries;

  auto finalizer = index < entries.size() ? entries[index] : nullptr;

  if (finalizer == NULL) {
    err = js_throw_type_errorf(env, NULL, "Object is not wrapped");
    assert(err == 0);

    return js__error(env);
  }


  *result = finalizer->data;

  return 0;
}

extern "C" int
js_remove_wrap(js_env_t *env, js_value_t *object, void **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto context = env->current_context();

  auto key = env->wrapper.Get(env->isolate);

  auto local = js_to_local<Object>(object);

  auto token = env->try_catch<Value>(
    [&] {
      return local->GetPrivate(context, key);
    }
  );

  if (token.IsEmpty()) return js__error(env);

  auto value = token.ToLocalChecked();

  if (!value->IsUint32()) {
    err = js_throw_type_errorf(env, NULL, "Object is not wrapped");
    assert(err == 0);

    return js__error(env);
  }

  auto index = value.As<Uint32>()->Value();

  auto &entries = env->bindings.finalizers.entries;

  auto finalizer = index < entries.size() ? entries[index] : nullptr;

  if (finalizer == NULL) {
    err = js_throw_type_errorf(env, NULL, "Object is not wrapped");
    assert(err == 0);

    return js__error(env);
  }

  local->DeletePrivate(context, key).Check();

  finalizer->detach();

  if (result) *result = finalizer->data;

  finalizer->destroy();

  return 0;
}

extern "C" int
js_create_delegate(js_env_t *env, const js_delegate_callbacks_t *callbacks, void *data, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto delegate = env->allocations->delegates.alloc(env, *callbacks, data, finalize_cb, finalize_hint);

  auto tpl = delegate->to_object_template(env->isolate);

  auto object = tpl->NewInstance(context);

  if (object.IsEmpty()) return js__error(env);

  auto local = object.ToLocalChecked();

  local->SetAlignedPointerInInternalField(0, delegate, js_delegate_type_tag);

  delegate->attach_to(env->isolate, local);

  *result = js_from_local(local);

  return 0;
}

extern "C" int
js_add_finalizer(js_env_t *env, js_value_t *object, void *data, js_finalize_cb finalize_cb, void *finalize_hint, js_ref_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Object>(object);

  auto finalizer = env->allocations->finalizers.alloc(env, data, finalize_cb, finalize_hint);

  finalizer->attach_to(env->isolate, local);

  if (result) return js_create_reference(env, object, 0, result);

  return 0;
}

extern "C" int
js_add_type_tag(js_env_t *env, js_value_t *object, const js_type_tag_t *tag) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto context = env->current_context();

  auto key = env->tag.Get(env->isolate);

  auto local = js_to_local<Object>(object);

  auto has = env->try_catch<bool>(
    [&] {
      return local->HasPrivate(context, key);
    }
  );

  if (has.IsNothing()) return js__error(env);

  if (has.ToChecked()) {
    err = js_throw_errorf(env, NULL, "Object is already type tagged");
    assert(err == 0);

    return js__error(env);
  }

  auto value = BigInt::NewFromWords(context, 0, 2, reinterpret_cast<const uint64_t *>(tag)).ToLocalChecked();

  auto success = env->try_catch<bool>(
    [&] {
      return local->SetPrivate(context, key, value);
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (!success.ToChecked()) {
    err = js_throw_errorf(env, NULL, "Could not add type tag to object");
    assert(err == 0);

    return js__error(env);
  }

  return 0;
}

extern "C" int
js_check_type_tag(js_env_t *env, js_value_t *object, const js_type_tag_t *tag, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto key = env->tag.Get(env->isolate);

  auto local = js_to_local<Object>(object);

  auto value = env->try_catch<Value>(
    [&] {
      return local->GetPrivate(context, key);
    }
  );

  if (value.IsEmpty()) return js__error(env);

  *result = false;

  if (value.ToLocalChecked()->IsBigInt()) {
    js_type_tag_t existing;

    int sign, size = 2;

    value.ToLocalChecked().As<BigInt>()->ToWordsArray(&sign, &size, reinterpret_cast<uint64_t *>(&existing));

    if (sign != 0) return 0;

    if (size == 2) {
      *result = (existing.lower == tag->lower && existing.upper == tag->upper);
    } else if (size == 1) {
      *result = (existing.lower == tag->lower && 0 == tag->upper);
    } else if (size == 0) {
      *result = (0 == tag->lower && 0 == tag->upper);
    }
  }

  return 0;
}

extern "C" int
js_create_int32(js_env_t *env, int32_t value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto integer = Integer::New(env->isolate, value);

  *result = js_from_local(integer);

  return 0;
}

extern "C" int
js_create_uint32(js_env_t *env, uint32_t value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto integer = Integer::NewFromUnsigned(env->isolate, value);

  *result = js_from_local(integer);

  return 0;
}

extern "C" int
js_create_int64(js_env_t *env, int64_t value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto number = Number::New(env->isolate, static_cast<double>(value));

  *result = js_from_local(number);

  return 0;
}

extern "C" int
js_create_double(js_env_t *env, double value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto number = Number::New(env->isolate, value);

  *result = js_from_local(number);

  return 0;
}

extern "C" int
js_create_bigint_int64(js_env_t *env, int64_t value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto bigint = BigInt::New(env->isolate, value);

  *result = js_from_local(bigint);

  return 0;
}

extern "C" int
js_create_bigint_uint64(js_env_t *env, uint64_t value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto bigint = BigInt::NewFromUnsigned(env->isolate, value);

  *result = js_from_local(bigint);

  return 0;
}

extern "C" int
js_create_bigint_words(js_env_t *env, int sign, const uint64_t *words, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (len > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid words length");
    assert(err == 0);

    return js__error(env);
  }

  auto context = env->context.Get(env->isolate);

  auto bigint = BigInt::NewFromWords(context, sign, static_cast<int>(len), words);

  if (bigint.IsEmpty()) return js__error(env);

  *result = js_from_local(bigint.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_string_utf8(js_env_t *env, const utf8_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, str, len);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_string_utf16le(js_env_t *env, const utf16_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf16le(env, str, len);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_string_latin1(js_env_t *env, const latin1_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_latin1(env, str, len);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_external_string_utf8(js_env_t *env, utf8_t *str, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result, bool *copied) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  if (copied) *copied = true;

  auto string = js_to_string_utf8(env, str, len);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  if (finalize_cb) finalize_cb(env, str, finalize_hint);

  return 0;
}

namespace {

template <typename T, typename F>
static inline int
js__create_external_string(js_env_t *env, js_external_strings_s<T> &strings, void *str, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result, bool *copied, F create) {
  // The engine would dispose of the resource of an empty string right away.
  if (len == 0) {
    if (copied) *copied = false;

    *result = js_from_local(String::Empty(env->isolate));

    if (finalize_cb) finalize_cb(env, str, finalize_hint);

    return 0;
  }

  auto resource = strings.resources.alloc(env, str, len, finalize_cb, finalize_hint);

  auto string = create(resource);

  if (string.IsEmpty()) {
    resource->finalize();

    strings.resources.free(resource);

    return js__error(env);
  }

  if (copied) *copied = false;

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

} // namespace

extern "C" int
js_create_external_string_utf16le(js_env_t *env, utf16_t *str, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result, bool *copied) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  return js__create_external_string(env, env->allocations->external_strings_utf16le, str, len, finalize_cb, finalize_hint, result, copied, [env](js_external_string_utf16le_t *resource) {
    return String::NewExternalTwoByte(env->isolate, resource);
  });
}

extern "C" int
js_create_external_string_latin1(js_env_t *env, latin1_t *str, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result, bool *copied) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  return js__create_external_string(env, env->allocations->external_strings_latin1, str, len, finalize_cb, finalize_hint, result, copied, [env](js_external_string_latin1_t *resource) {
    return String::NewExternalOneByte(env->isolate, resource);
  });
}

extern "C" int
js_create_property_key_utf8(js_env_t *env, const utf8_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, str, len, true);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_property_key_utf16le(js_env_t *env, const utf16_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf16le(env, str, len, true);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_property_key_latin1(js_env_t *env, const latin1_t *str, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_latin1(env, str, len, true);

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_symbol(js_env_t *env, js_value_t *description, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  Local<Symbol> symbol;

  if (description == nullptr) {
    symbol = Symbol::New(env->isolate);
  } else {
    symbol = Symbol::New(env->isolate, js_to_local<String>(description));
  }

  *result = js_from_local(symbol);

  return 0;
}

extern "C" int
js_symbol_for(js_env_t *env, const char *description, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto string = js_to_string_utf8(env, description, len, true);

  if (string.IsEmpty()) return js__error(env);

  auto symbol = Symbol::For(env->isolate, string.ToLocalChecked());

  *result = js_from_local(symbol);

  return 0;
}

extern "C" int
js_create_object(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto object = Object::New(env->isolate);

  *result = js_from_local(object);

  return 0;
}

extern "C" int
js_create_object_with_prototype(js_env_t *env, js_value_t *prototype, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto object = Object::New(env->isolate, js_to_local(prototype), nullptr, nullptr, 0);

  *result = js_from_local(object);

  return 0;
}

extern "C" int
js_create_object_with_properties(js_env_t *env, js_value_t *prototype, js_value_t *const property_names[], js_value_t *const property_values[], size_t property_count, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto names = reinterpret_cast<Local<Name> *>(const_cast<js_value_t **>(property_names));
  auto values = reinterpret_cast<Local<Value> *>(const_cast<js_value_t **>(property_values));

  auto object = Object::New(env->isolate, js_to_local(prototype), names, values, property_count);

  *result = js_from_local(object);

  return 0;
}

extern "C" int
js_create_function(js_env_t *env, const char *name, size_t len, js_function_cb cb, void *data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto callback = env->allocations->callbacks.alloc(env, cb, data);

  auto function = env->try_catch<Function>(
    [&] {
      return callback->to_function(env->isolate, context);
    }
  );

  if (function.IsEmpty()) {
    callback->destroy();

    return js__error(env);
  }

  auto local = function.ToLocalChecked();

  if (name) {
    auto string = js_to_string_utf8(env, name, len, true);

    if (string.IsEmpty()) return js__error(env);

    local->SetName(string.ToLocalChecked());
  }

  *result = js_from_local(local);

  return 0;
}

extern "C" int
js_compile_function(js_env_t *env, const char *name, size_t name_len, const char *file, size_t file_len, js_value_t *const args[], size_t args_len, int offset, js_value_t *source, js_value_t **result) {
  return js_compile_function_with_code_cache(env, name, name_len, file, file_len, args, args_len, offset, source, nullptr, 0, nullptr, result);
}

extern "C" int
js_compile_function_with_code_cache(js_env_t *env, const char *name, size_t name_len, const char *file, size_t file_len, js_value_t *const args[], size_t args_len, int offset, js_value_t *source, const void *cached_data, size_t cached_data_len, bool *cache_rejected, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto string = js_to_string_utf8(env, file, file_len, true);

  if (string.IsEmpty()) return js__error(env);

  // Mint a unique identifier for the function and stamp it into the
  // host-defined options so it can be recovered as the referrer of any dynamic
  // import(). The identifier is embedder state, not part of any code cache, so
  // it is minted afresh on every load whether or not the compile is served from
  // a cache. So is the handler slot beside it, which starts empty either way
  // and must be registered again for every load.

  auto id = Symbol::New(env->isolate, string.ToLocalChecked());

  auto host_defined_options = PrimitiveArray::New(env->isolate, js_host_defined_options_len);

  host_defined_options->Set(env->isolate, js_host_defined_option_id, id);

  auto origin = ScriptOrigin(
    string.ToLocalChecked(),
    offset,
    0,
    false,
    -1,
    Local<Value>(),
    false,
    false,
    false,
    host_defined_options
  );

  // If the caller supplied a code cache, hand it to the engine as a consume
  // hint. Ownership of the `CachedData` wrapper transfers to the `Source`, but
  // the underlying buffer stays owned by the caller (`BufferNotOwned`).

  ScriptCompiler::CachedData *cached = nullptr;

  if (cached_data) {
    cached = new ScriptCompiler::CachedData(
      static_cast<const uint8_t *>(cached_data),
      static_cast<int>(cached_data_len),
      ScriptCompiler::CachedData::BufferNotOwned
    );
  }

  auto compiler_source = ScriptCompiler::Source(js_to_local<String>(source), origin, cached);

  auto options = cached
                   ? ScriptCompiler::kConsumeCodeCache
                   : ScriptCompiler::kNoCompileOptions;

  auto function = env->try_catch<Function>(
    [&] {
      return ScriptCompiler::CompileFunction(
        context,
        &compiler_source,
        args_len,
        const_cast<Local<String> *>(reinterpret_cast<const Local<String> *>(args)),
        0,
        nullptr,
        options
      );
    }
  );

  // The engine rejects some argument lists, such as a name that is not an
  // identifier, without throwing, so supply an error of our own rather than
  // report a failure that nothing can be recovered from.

  if (function.IsEmpty()) {
    if (!env->is_exception_pending()) {
      err = js_throw_error(env, NULL, "Could not compile function");
      assert(err == 0);
    }

    return js__error(env);
  }

  // A code cache is a hint, never correctness: on any mismatch the engine
  // silently recompiles from source, so report the rejection but do not fail.

  if (cache_rejected) {
    auto data = compiler_source.GetCachedData();

    *cache_rejected = data == nullptr ? false : data->rejected;
  }

  auto local = function.ToLocalChecked();

  if (name) {
    auto string = js_to_string_utf8(env, name, name_len, true);

    if (string.IsEmpty()) return js__error(env);

    local->SetName(string.ToLocalChecked());
  }

  *result = js_from_local(local);

  return 0;
}

extern "C" int
js_create_function_code_cache(js_env_t *env, js_value_t *function, const void **data, size_t *len, js_code_cache_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Function>(function);

  // The cache holds compiled bytecode only; the function's identifier is
  // embedder state and is not serialized.

  auto cached = ScriptCompiler::CreateCodeCacheForFunction(local);

  if (cached == nullptr) {
    err = js_throw_error(env, NULL, "Failed to create code cache");
    assert(err == 0);

    return js__error(env);
  }

  return js__create_code_cache(cached, data, len, result);
}

extern "C" int
js_create_function_with_source(js_env_t *env, const char *name, size_t name_len, const char *file, size_t file_len, js_value_t *const args[], size_t args_len, int offset, js_value_t *source, js_value_t **result) {
  return js_compile_function(env, name, name_len, file, file_len, args, args_len, offset, source, result);
}

namespace {

template <js_type_position_t position>
static inline std::optional<CTypeInfo>
js_to_native_type(int type, std::optional<CFunctionInfo::Int64Representation> &integer_representation) {
  using Type = CTypeInfo::Type;

  if (type == js_int64 || type == js_uint64) {
    if (integer_representation == CFunctionInfo::Int64Representation::kBigInt) {
      goto unsupported;
    }

    integer_representation = CFunctionInfo::Int64Representation::kNumber;
  } else if (type == js_bigint64 || type == js_biguint64) {
    if (integer_representation == CFunctionInfo::Int64Representation::kNumber) {
      goto unsupported;
    }

    integer_representation = CFunctionInfo::Int64Representation::kBigInt;
  }

  switch (type) {
  case js_undefined:
    return CTypeInfo(Type::kVoid);
  case js_null:
    goto handle;
  case js_boolean:
    return CTypeInfo(Type::kBool);
  case js_number:
    goto handle;
  case js_int8:
    goto unsupported;
  case js_uint8:
    goto unsupported;
  case js_int16:
    goto unsupported;
  case js_uint16:
    goto unsupported;
  case js_int32:
    return CTypeInfo(Type::kInt32);
  case js_uint32:
    return CTypeInfo(Type::kUint32);
  case js_int64:
    return CTypeInfo(Type::kInt64);
  case js_uint64:
    return CTypeInfo(Type::kUint64);
  case js_float16:
    goto unsupported;
  case js_float32:
    return CTypeInfo(Type::kFloat32);
  case js_float64:
    return CTypeInfo(Type::kFloat64);
  case js_bigint64:
    return CTypeInfo(Type::kInt64);
  case js_biguint64:
    return CTypeInfo(Type::kUint64);
  case js_string:
    goto handle;
  case js_symbol:
    goto handle;
  case js_object:
    goto handle;
  case js_function:
    goto handle;
  case js_external:
    return CTypeInfo(Type::kPointer);
  case js_bigint:
    goto handle;
  default:
  unsupported:
    return std::nullopt;
  handle:
    // Handles are not currently supported in return position
    if constexpr (position == js_return_type) goto unsupported;

    return CTypeInfo(Type::kV8Value);
  }
}

} // namespace

extern "C" int
js_create_typed_function(js_env_t *env, const char *name, size_t len, js_function_cb cb, const js_callback_signature_t *signature, const void *address, void *data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  if (signature->version != 0) return js_create_function(env, name, len, cb, data, result);

  auto context = env->current_context();

  auto integer_representation = std::optional<CFunctionInfo::Int64Representation>();

  auto result_info = js_to_native_type<js_return_type>(signature->result, integer_representation);

  if (!result_info.has_value()) {
    return js_create_function(env, name, len, cb, data, result);
  }

  auto args_info = std::vector<CTypeInfo>();

  for (size_t i = 0, n = signature->args_len; i < n; i++) {
    auto arg_info = js_to_native_type<js_argument_type>(signature->args[i], integer_representation);

    if (!arg_info.has_value()) {
      return js_create_function(env, name, len, cb, data, result);
    }

    args_info.push_back(std::move(arg_info.value()));
  }

  args_info.emplace_back(CTypeInfo::kCallbackOptionsType);

  auto callback = env->allocations->typed_callbacks.alloc(
    env,
    cb,
    data,
    std::move(result_info.value()),
    std::move(args_info),
    address,
    integer_representation.value_or(CFunctionInfo::Int64Representation::kNumber)
  );

  auto function = env->try_catch<Function>(
    [&] {
      return callback->to_function_template(env->isolate)->GetFunction(context);
    }
  );

  if (function.IsEmpty()) {
    callback->destroy();

    return js__error(env);
  }

  auto local = function.ToLocalChecked();

  if (name) {
    auto string = js_to_string_utf8(env, name, len, true);

    if (string.IsEmpty()) {
      callback->destroy();

      return js__error(env);
    }

    local->SetName(string.ToLocalChecked());
  }

  callback->hold_weakly(env->isolate, local);

  *result = js_from_local(local);

  return 0;
}

extern "C" int
js_get_function_id(js_env_t *env, js_value_t *function, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  // Recover the identifier stamped into the host-defined options at compile
  // time. Functions not compiled with `js_compile_function()` carry no options
  // of their own and are attributed to the environment's default identifier.

  auto local = js_to_local<Function>(function);

  auto data = local->GetScriptOrigin().GetHostDefinedOptions();

  Local<Symbol> id;

  if (!data.IsEmpty()) {
    auto options = data.As<PrimitiveArray>();

    if (options->Length() >= 1) {
      auto value = options->Get(env->isolate, 0);

      if (value->IsSymbol()) id = value.As<Symbol>();
    }
  }

  if (id.IsEmpty()) id = env->default_module_identifier();

  *result = js_from_local(id);

  return 0;
}

extern "C" int
js_on_function_dynamic_import(js_env_t *env, js_value_t *function, js_dynamic_import_cb cb, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Function>(function);

  auto host_defined_options = local->GetScriptOrigin().GetHostDefinedOptions();

  // Only a function compiled with `js_compile_function()` carries options of
  // its own, and so has anywhere to record a handler.

  auto options = host_defined_options.IsEmpty()
                   ? Local<PrimitiveArray>()
                   : host_defined_options.As<PrimitiveArray>();

  if (options.IsEmpty() || options->Length() < js_host_defined_options_len) {
    err = js_throw_error(env, NULL, "Cannot register a dynamic import handler for a function without source");
    assert(err == 0);

    return js__error(env);
  }

  return js__on_dynamic_import(env, options, cb, data);
}

extern "C" int
js_create_array(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto array = Array::New(env->isolate);

  *result = js_from_local(array);

  return 0;
}

extern "C" int
js_create_array_with_length(js_env_t *env, size_t len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (len > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid array length");
    assert(err == 0);

    return js__error(env);
  }

  auto array = Array::New(env->isolate, static_cast<int>(len));

  *result = js_from_local(array);

  return 0;
}

extern "C" int
js_create_array_with_elements(js_env_t *env, js_value_t *const elements[], size_t element_count, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto values = reinterpret_cast<Local<Value> *>(const_cast<js_value_t **>(elements));

  auto array = Array::New(env->isolate, values, element_count);

  *result = js_from_local(array);

  return 0;
}

extern "C" int
js_create_external(js_env_t *env, void *data, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto external = External::New(env->isolate, data, js_external_type_tag);

  if (finalize_cb) {
    auto finalizer = env->allocations->finalizers.alloc(env, data, finalize_cb, finalize_hint);

    finalizer->attach_to(env->isolate, external);
  }

  *result = js_from_local(external);

  return 0;
}

extern "C" int
js_create_date(js_env_t *env, double time, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto date = Date::New(context, time);

  if (date.IsEmpty()) return js__error(env);

  *result = js_from_local(date.ToLocalChecked());

  return 0;
}

namespace {

template <Local<Value> Error(Local<String> message, Local<Value> options)>
static inline int
js_create_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  // Allow continuing even with a pending exception

  auto context = env->current_context();

  auto error = Error(js_to_local<String>(message), {}).As<Object>();

  if (code) {
    // Defined rather than set, so no setter on the prototype chain runs.
    error->CreateDataProperty(context, js_to_string_utf8_literal(env, "code", true), js_to_local(code)).Check();
  }

  *result = js_from_local(error);

  return 0;
}

} // namespace

extern "C" int
js_create_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  js_env_scope_t env_scope(env);

  return js_create_error<Exception::Error>(env, code, message, result);
}

extern "C" int
js_create_type_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  js_env_scope_t env_scope(env);

  return js_create_error<Exception::TypeError>(env, code, message, result);
}

extern "C" int
js_create_range_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  js_env_scope_t env_scope(env);

  return js_create_error<Exception::RangeError>(env, code, message, result);
}

extern "C" int
js_create_syntax_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  js_env_scope_t env_scope(env);

  return js_create_error<Exception::SyntaxError>(env, code, message, result);
}

extern "C" int
js_create_reference_error(js_env_t *env, js_value_t *code, js_value_t *message, js_value_t **result) {
  js_env_scope_t env_scope(env);

  return js_create_error<Exception::ReferenceError>(env, code, message, result);
}

extern "C" int
js_get_error_location(js_env_t *env, js_value_t *error, js_error_location_t *result) {
  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto message = Exception::CreateMessage(env->isolate, js_to_local(error));

  result->name = js_from_local(message->GetScriptResourceName());
  result->source = js_from_local(message->GetSource(context).FromMaybe(Undefined(env->isolate)));
  result->line = message->GetLineNumber(context).FromJust();
  result->column_start = message->GetStartColumn(context).FromJust();
  result->column_end = message->GetEndColumn(context).FromJust();

  return 0;
}

extern "C" int
js_create_promise(js_env_t *env, js_deferred_t **deferred, js_value_t **promise) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  Local<Promise::Resolver> resolver;

  if (!Promise::Resolver::New(context).ToLocal(&resolver)) return js__error(env);

  *deferred = env->allocations->deferreds.alloc(env->isolate, resolver);

  *promise = js_from_local(resolver->GetPromise());

  return 0;
}

namespace {

template <bool resolved>
static inline int
js_conclude_deferred(js_env_t *env, js_deferred_t *deferred, js_value_t *resolution) {
  auto context = env->current_context();

  auto resolver = deferred->resolver.Get(env->isolate);

  auto local = js_to_local(resolution);

  // Resolving with a thenable reads its `then` property, which may run
  // JavaScript.
  auto success = env->try_catch<bool>(
    [&] {
      return resolved ? resolver->Resolve(context, local) : resolver->Reject(context, local);
    }
  );

  env->allocations->deferreds.free(deferred);

  if (success.IsNothing()) return js__error(env);

  if (env->depth == 0) env->run_microtasks();

  return 0;
}

} // namespace

extern "C" int
js_resolve_deferred(js_env_t *env, js_deferred_t *deferred, js_value_t *resolution) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  return js_conclude_deferred<true>(env, deferred, resolution);
}

extern "C" int
js_reject_deferred(js_env_t *env, js_deferred_t *deferred, js_value_t *resolution) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  return js_conclude_deferred<false>(env, deferred, resolution);
}

extern "C" int
js_get_promise_state(js_env_t *env, js_value_t *promise, js_promise_state_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Promise>(promise);

  switch (local->State()) {
  case Promise::PromiseState::kPending:
    *result = js_promise_pending;
    break;
  case Promise::PromiseState::kFulfilled:
    *result = js_promise_fulfilled;
    break;
  case Promise::PromiseState::kRejected:
    *result = js_promise_rejected;
    break;
  }

  return 0;
}

extern "C" int
js_get_promise_result(js_env_t *env, js_value_t *promise, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Promise>(promise);

  assert(local->State() != Promise::PromiseState::kPending);

  *result = js_from_local(local->Result());

  return 0;
}

extern "C" int
js_create_arraybuffer(js_env_t *env, size_t len, void **data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto local = ArrayBuffer::MaybeNew(env->isolate, len);

  if (local.IsEmpty()) {
    err = js_throw_range_error(env, NULL, "Array buffer allocation failed");
    assert(err == 0);

    return js__error(env);
  }

  auto arraybuffer = local.ToLocalChecked();

  if (data) *data = arraybuffer->Data();

  *result = js_from_local(arraybuffer);

  return 0;
}

extern "C" int
js_create_arraybuffer_with_backing_store(js_env_t *env, js_arraybuffer_backing_store_t *backing_store, void **data, size_t *len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto arraybuffer = ArrayBuffer::New(env->isolate, backing_store->backing_store);

  if (data) *data = arraybuffer->Data();

  if (len) *len = arraybuffer->ByteLength();

  *result = js_from_local(arraybuffer);

  return 0;
}

extern "C" int
js_create_unsafe_arraybuffer(js_env_t *env, size_t len, void **data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto local = ArrayBuffer::MaybeNew(env->isolate, len, BackingStoreInitializationMode::kUninitialized);

  if (local.IsEmpty()) {
    err = js_throw_range_error(env, NULL, "Array buffer allocation failed");
    assert(err == 0);

    return js__error(env);
  }

  auto arraybuffer = local.ToLocalChecked();

  if (data) *data = arraybuffer->Data();

  *result = js_from_local(arraybuffer);

  return 0;
}

namespace {

static void
js_finalize_external_arraybuffer(void *data, size_t len, void *deleter_data) {
  if (deleter_data == nullptr) return;

  auto deleter = reinterpret_cast<js_deleter_t *>(deleter_data);

  deleter->finalize_cb(nullptr, deleter->data, deleter->finalize_hint);

  delete deleter;
}

} // namespace

extern "C" int
js_create_external_arraybuffer(js_env_t *env, void *data, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  assert(data != nullptr || len == 0);

  js_env_scope_t env_scope(env);

  js_deleter_t *deleter = nullptr;

  // V8 ignores the backing store deleter when the data is null, so finalize
  // immediately as there is nothing for the ArrayBuffer to keep alive.
  if (finalize_cb) {
    if (data) deleter = new js_deleter_t(data, finalize_cb, finalize_hint);
    else finalize_cb(nullptr, data, finalize_hint);
  }

  auto store = ArrayBuffer::NewBackingStore(
    data,
    len,
    js_finalize_external_arraybuffer,
    deleter
  );

  auto arraybuffer = ArrayBuffer::New(env->isolate, std::move(store));

  *result = js_from_local(arraybuffer);

  return 0;
}

extern "C" int
js_detach_arraybuffer(js_env_t *env, js_value_t *arraybuffer) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<ArrayBuffer>(arraybuffer);

  assert(local->IsDetachable());

  local->Detach(Local<Value>()).Check();

  return 0;
}

extern "C" int
js_get_arraybuffer_backing_store(js_env_t *env, js_value_t *arraybuffer, js_arraybuffer_backing_store_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<ArrayBuffer>(arraybuffer);

  *result = new js_arraybuffer_backing_store_t(local->GetBackingStore());

  return 0;
}

extern "C" int
js_create_sharedarraybuffer(js_env_t *env, size_t len, void **data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto local = SharedArrayBuffer::MaybeNew(env->isolate, len);

  if (local.IsEmpty()) {
    err = js_throw_range_error(env, NULL, "Array buffer allocation failed");
    assert(err == 0);

    return js__error(env);
  }

  auto sharedarraybuffer = local.ToLocalChecked();

  if (data) *data = sharedarraybuffer->Data();

  *result = js_from_local(sharedarraybuffer);

  return 0;
}

extern "C" int
js_create_sharedarraybuffer_with_backing_store(js_env_t *env, js_arraybuffer_backing_store_t *backing_store, void **data, size_t *len, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto sharedarraybuffer = SharedArrayBuffer::New(env->isolate, backing_store->backing_store);

  if (data) *data = sharedarraybuffer->Data();

  if (len) *len = sharedarraybuffer->ByteLength();

  *result = js_from_local(sharedarraybuffer);

  return 0;
}

extern "C" int
js_create_unsafe_sharedarraybuffer(js_env_t *env, size_t len, void **data, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  auto local = SharedArrayBuffer::MaybeNew(env->isolate, len, BackingStoreInitializationMode::kUninitialized);

  if (local.IsEmpty()) {
    err = js_throw_range_error(env, NULL, "Array buffer allocation failed");
    assert(err == 0);

    return js__error(env);
  }

  auto sharedarraybuffer = local.ToLocalChecked();

  if (data) *data = sharedarraybuffer->Data();

  *result = js_from_local(sharedarraybuffer);

  return 0;
}

namespace {

static void
js_finalize_external_sharedarraybuffer(void *data, size_t len, void *deleter_data) {
  if (deleter_data == nullptr) return;

  auto deleter = reinterpret_cast<js_deleter_t *>(deleter_data);

  deleter->finalize_cb(nullptr, deleter->data, deleter->finalize_hint);

  delete deleter;
}

} // namespace

extern "C" int
js_create_external_sharedarraybuffer(js_env_t *env, void *data, size_t len, js_finalize_cb finalize_cb, void *finalize_hint, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  assert(data != nullptr || len == 0);

  js_env_scope_t env_scope(env);

  js_deleter_t *deleter = nullptr;

  // V8 ignores the backing store deleter when the data is null, so finalize
  // immediately as there is nothing for the SharedArrayBuffer to keep alive.
  if (finalize_cb) {
    if (data) deleter = new js_deleter_t(data, finalize_cb, finalize_hint);
    else finalize_cb(nullptr, data, finalize_hint);
  }

  auto store = SharedArrayBuffer::NewBackingStore(
    data,
    len,
    js_finalize_external_sharedarraybuffer,
    deleter
  );

  auto sharedarraybuffer = SharedArrayBuffer::New(env->isolate, std::move(store));

  *result = js_from_local(sharedarraybuffer);

  return 0;
}

extern "C" int
js_get_sharedarraybuffer_backing_store(js_env_t *env, js_value_t *sharedarraybuffer, js_arraybuffer_backing_store_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<SharedArrayBuffer>(sharedarraybuffer);

  *result = new js_arraybuffer_backing_store_t(local->GetBackingStore());

  return 0;
}

extern "C" int
js_release_arraybuffer_backing_store(js_env_t *env, js_arraybuffer_backing_store_t *backing_store) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  delete backing_store;

  return 0;
}

namespace {

template <typename T>
static inline Local<TypedArray>
js_create_typedarray(js_typedarray_type_t type, T arraybuffer, size_t offset, size_t len) {
  switch (type) {
  case js_int8array:
    return Int8Array::New(arraybuffer, offset, len);
  case js_uint8array:
    return Uint8Array::New(arraybuffer, offset, len);
  case js_uint8clampedarray:
    return Uint8ClampedArray::New(arraybuffer, offset, len);
  case js_int16array:
    return Int16Array::New(arraybuffer, offset, len);
  case js_uint16array:
    return Uint16Array::New(arraybuffer, offset, len);
  case js_int32array:
    return Int32Array::New(arraybuffer, offset, len);
  case js_uint32array:
    return Uint32Array::New(arraybuffer, offset, len);
  case js_float16array:
    return Float16Array::New(arraybuffer, offset, len);
  case js_float32array:
    return Float32Array::New(arraybuffer, offset, len);
  case js_float64array:
    return Float64Array::New(arraybuffer, offset, len);
  case js_bigint64array:
    return BigInt64Array::New(arraybuffer, offset, len);
  case js_biguint64array:
    return BigUint64Array::New(arraybuffer, offset, len);
  }
}

} // namespace

extern "C" int
js_create_typedarray(js_env_t *env, js_typedarray_type_t type, size_t len, js_value_t *arraybuffer, size_t offset, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto local = js_to_local(arraybuffer);

  Local<TypedArray> typedarray;

  if (local->IsArrayBuffer()) {
    typedarray = js_create_typedarray(type, local.As<ArrayBuffer>(), offset, len);
  } else {
    typedarray = js_create_typedarray(type, local.As<SharedArrayBuffer>(), offset, len);
  }

  *result = js_from_local(typedarray);

  return 0;
}

namespace {

template <typename T>
static inline Local<DataView>
js_create_dataview(Local<T> arraybuffer, size_t offset, size_t len) {
  return DataView::New(arraybuffer, offset, len);
}

} // namespace

extern "C" int
js_create_dataview(js_env_t *env, size_t len, js_value_t *arraybuffer, size_t offset, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto local = js_to_local(arraybuffer);

  Local<DataView> dataview;

  if (local->IsArrayBuffer()) {
    dataview = js_create_dataview(local.As<ArrayBuffer>(), offset, len);
  } else {
    dataview = js_create_dataview(local.As<SharedArrayBuffer>(), offset, len);
  }

  *result = js_from_local(dataview);

  return 0;
}

extern "C" int
js_coerce_to_boolean(js_env_t *env, js_value_t *value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(value);

  *result = js_from_local(local->ToBoolean(env->isolate));

  return 0;
}

extern "C" int
js_coerce_to_number(js_env_t *env, js_value_t *value, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local(value);

  auto number = env->call_into_javascript<Number>(
    [&] {
      return local->ToNumber(context);
    }
  );

  if (number.IsEmpty()) return js__error(env);

  *result = js_from_local(number.ToLocalChecked());

  return 0;
}

extern "C" int
js_coerce_to_string(js_env_t *env, js_value_t *value, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local(value);

  auto string = env->call_into_javascript<String>(
    [&] {
      return local->ToString(context);
    }
  );

  if (string.IsEmpty()) return js__error(env);

  *result = js_from_local(string.ToLocalChecked());

  return 0;
}

extern "C" int
js_coerce_to_object(js_env_t *env, js_value_t *value, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local(value);

  auto object = env->try_catch<Object>(
    [&] {
      return local->ToObject(context);
    }
  );

  if (object.IsEmpty()) return js__error(env);

  *result = js_from_local(object.ToLocalChecked());

  return 0;
}

extern "C" int
js_typeof(js_env_t *env, js_value_t *value, js_value_type_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(value);

  if (local->IsNumber()) {
    *result = js_number;
  } else if (local->IsBigInt()) {
    *result = js_bigint;
  } else if (local->IsString()) {
    *result = js_string;
  } else if (local->IsFunction()) {
    *result = js_function;
  } else if (local->IsExternal()) {
    *result = js_external;
  } else if (local->IsObject()) {
    *result = js_object;
  } else if (local->IsBoolean()) {
    *result = js_boolean;
  } else if (local->IsUndefined()) {
    *result = js_undefined;
  } else if (local->IsSymbol()) {
    *result = js_symbol;
  } else if (local->IsNull()) {
    *result = js_null;
  } else {
    *result = js_undefined;
  }

  return 0;
}

extern "C" int
js_instanceof(js_env_t *env, js_value_t *object, js_value_t *constructor, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto success = env->call_into_javascript<bool>(
    [&] {
      return js_to_local(object)->InstanceOf(context, js_to_local<Function>(constructor));
    }
  );

  if (success.IsNothing()) return js__error(env);

  *result = success.ToChecked();

  return 0;
}

extern "C" int
js_is_undefined(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUndefined();

  return 0;
}

extern "C" int
js_is_null(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsNull();

  return 0;
}

extern "C" int
js_is_boolean(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBoolean();

  return 0;
}

extern "C" int
js_is_boolean_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBooleanObject();

  return 0;
}

extern "C" int
js_is_number(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsNumber();

  return 0;
}

extern "C" int
js_is_number_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsNumberObject();

  return 0;
}

extern "C" int
js_is_int32(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsInt32();

  return 0;
}

extern "C" int
js_is_uint32(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUint32();

  return 0;
}

extern "C" int
js_is_string(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsString();

  return 0;
}

extern "C" int
js_is_string_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsStringObject();

  return 0;
}

extern "C" int
js_is_symbol(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsSymbol();

  return 0;
}

extern "C" int
js_is_symbol_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsSymbolObject();

  return 0;
}

extern "C" int
js_is_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsObject();

  return 0;
}

extern "C" int
js_is_function(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsFunction();

  return 0;
}

extern "C" int
js_is_async_function(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsAsyncFunction();

  return 0;
}

extern "C" int
js_is_generator_function(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsGeneratorFunction();

  return 0;
}

extern "C" int
js_is_generator(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsGeneratorObject();

  return 0;
}

extern "C" int
js_is_arguments(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsArgumentsObject();

  return 0;
}

extern "C" int
js_is_array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsArray();

  return 0;
}

extern "C" int
js_is_external(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsExternal();

  return 0;
}

extern "C" int
js_is_wrapped(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto key = env->wrapper.Get(env->isolate);

  auto local = js_to_local(value);

  *result = local->IsObject() && local.As<Object>()->HasPrivate(context, key).FromMaybe(false);

  return 0;
}

extern "C" int
js_is_delegate(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto key = env->delegate.Get(env->isolate);

  auto local = js_to_local(value);

  *result = local->IsObject() && local.As<Object>()->HasPrivate(context, key).FromMaybe(false);

  return 0;
}

extern "C" int
js_is_bigint(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBigInt();

  return 0;
}

extern "C" int
js_is_bigint_object(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBigIntObject();

  return 0;
}

extern "C" int
js_is_date(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsDate();

  return 0;
}

extern "C" int
js_is_regexp(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsRegExp();

  return 0;
}

extern "C" int
js_is_error(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsNativeError();

  return 0;
}

extern "C" int
js_is_promise(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsPromise();

  return 0;
}

extern "C" int
js_is_proxy(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsProxy();

  return 0;
}

extern "C" int
js_is_map(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsMap();

  return 0;
}

extern "C" int
js_is_map_iterator(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsMapIterator();

  return 0;
}

extern "C" int
js_is_set(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsSet();

  return 0;
}

extern "C" int
js_is_set_iterator(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsSetIterator();

  return 0;
}

extern "C" int
js_is_weak_map(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsWeakMap();

  return 0;
}

extern "C" int
js_is_weak_set(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsWeakSet();

  return 0;
}

extern "C" int
js_is_weak_ref(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsWeakRef();

  return 0;
}

extern "C" int
js_is_arraybuffer(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsArrayBuffer();

  return 0;
}

extern "C" int
js_is_detached_arraybuffer(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(value);

  *result = local->IsArrayBuffer() && local.As<ArrayBuffer>()->WasDetached();

  return 0;
}

extern "C" int
js_is_detachable_arraybuffer(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(value);

  *result = local->IsArrayBuffer() && local.As<ArrayBuffer>()->IsDetachable();

  return 0;
}

extern "C" int
js_is_sharedarraybuffer(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsSharedArrayBuffer();

  return 0;
}

extern "C" int
js_is_typedarray(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsTypedArray();

  return 0;
}

extern "C" int
js_is_int8array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsInt8Array();

  return 0;
}

extern "C" int
js_is_uint8array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUint8Array();

  return 0;
}

extern "C" int
js_is_uint8clampedarray(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUint8ClampedArray();

  return 0;
}

extern "C" int
js_is_int16array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsInt16Array();

  return 0;
}

extern "C" int
js_is_uint16array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUint16Array();

  return 0;
}

extern "C" int
js_is_int32array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsInt32Array();

  return 0;
}

extern "C" int
js_is_uint32array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsUint32Array();

  return 0;
}

extern "C" int
js_is_float16array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsFloat16Array();

  return 0;
}

extern "C" int
js_is_float32array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsFloat32Array();

  return 0;
}

extern "C" int
js_is_float64array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsFloat64Array();

  return 0;
}

extern "C" int
js_is_bigint64array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBigInt64Array();

  return 0;
}

extern "C" int
js_is_biguint64array(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsBigUint64Array();

  return 0;
}

extern "C" int
js_is_dataview(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsDataView();

  return 0;
}

extern "C" int
js_is_module_namespace(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(value)->IsModuleNamespaceObject();

  return 0;
}

extern "C" int
js_get_object_type(js_env_t *env, js_value_t *value, js_object_type_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local(value);

  if (local->IsArray()) {
    *result = js_array;
  } else if (local->IsArgumentsObject()) {
    *result = js_arguments;
  } else if (local->IsDate()) {
    *result = js_date;
  } else if (local->IsRegExp()) {
    *result = js_regexp;
  } else if (local->IsNativeError()) {
    *result = js_error;
  } else if (local->IsPromise()) {
    *result = js_promise;
  } else if (local->IsProxy()) {
    *result = js_proxy;
  } else if (local->IsGeneratorObject()) {
    *result = js_generator;
  } else if (local->IsMap()) {
    *result = js_map;
  } else if (local->IsSet()) {
    *result = js_set;
  } else if (local->IsMapIterator()) {
    *result = js_map_iterator;
  } else if (local->IsSetIterator()) {
    *result = js_set_iterator;
  } else if (local->IsWeakMap()) {
    *result = js_weak_map;
  } else if (local->IsWeakSet()) {
    *result = js_weak_set;
  } else if (local->IsWeakRef()) {
    *result = js_weak_ref;
  } else if (local->IsArrayBuffer()) {
    *result = js_arraybuffer;
  } else if (local->IsSharedArrayBuffer()) {
    *result = js_sharedarraybuffer;
  } else if (local->IsTypedArray()) {
    *result = js_typedarray;
  } else if (local->IsDataView()) {
    *result = js_dataview;
  } else if (local->IsModuleNamespaceObject()) {
    *result = js_module_namespace;
  } else if (local->IsBooleanObject()) {
    *result = js_boolean_object;
  } else if (local->IsNumberObject()) {
    *result = js_number_object;
  } else if (local->IsStringObject()) {
    *result = js_string_object;
  } else if (local->IsSymbolObject()) {
    *result = js_symbol_object;
  } else if (local->IsBigIntObject()) {
    *result = js_bigint_object;
  } else if (local->IsExternal()) {
    *result = static_cast<js_object_type_t>(js_external);
  } else {
    *result = static_cast<js_object_type_t>(js_object);
  }

  return 0;
}

extern "C" int
js_strict_equals(js_env_t *env, js_value_t *a, js_value_t *b, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_to_local(a)->StrictEquals(js_to_local(b));

  return 0;
}

extern "C" int
js_get_continuation_snapshot(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(env->get_continuation_snapshot());

  return 0;
}

namespace {

// Snapshots are objects with a null prototype that hold a flat array of
// alternating keys and values under a private symbol. JavaScript can hold a
// snapshot and pass it back, but can neither read nor change its entries, and
// cannot make an object that passes for one.

static inline Local<Object>
js__create_continuation_snapshot(js_env_t *env, Local<Array> entries) {
  auto isolate = env->isolate;

  auto snapshot = Object::New(isolate, Null(isolate), nullptr, nullptr, 0);

  auto set = snapshot->SetPrivate(env->current_context(), env->continuation.Get(isolate), entries);
  assert(set.FromMaybe(false));

  return snapshot;
}

static inline bool
js__get_continuation_entries(js_env_t *env, Local<Value> snapshot, Local<Array> &result) {
  if (!snapshot->IsObject()) return false;

  Local<Value> entries;
  if (!snapshot.As<Object>()->GetPrivate(env->current_context(), env->continuation.Get(env->isolate)).ToLocal(&entries)) return false;

  if (!entries->IsArray()) return false;

  result = entries.As<Array>();

  return true;
}

} // namespace

static inline js_continuation_scope_t *
js__open_continuation_scope(js_env_t *env, Local<Value> snapshot) {
  auto scope = env->allocations->continuation_scopes.push(env->get_continuation_snapshot());

  env->set_continuation_snapshot(snapshot);

  return scope;
}

extern "C" int
js_open_continuation_scope(js_env_t *env, js_value_t *snapshot, js_continuation_scope_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  Local<Value> local;

  if (snapshot) {
    local = js_to_local(snapshot);

    Local<Array> entries;

    if (!local->IsUndefined() && !js__get_continuation_entries(env, local, entries)) {
      if (!env->is_exception_pending()) {
        int err = js_throw_type_error(env, NULL, "Value is not a continuation snapshot");
        assert(err == 0);
      }

      return js__error(env);
    }
  }

  *result = js__open_continuation_scope(env, local);

  return 0;
}

extern "C" int
js_close_continuation_scope(js_env_t *env, js_continuation_scope_t *scope) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  assert(scope == env->allocations->continuation_scopes.top());

  env->set_continuation_snapshot(scope->previous);

  env->allocations->continuation_scopes.pop();

  return 0;
}

namespace {

// Snapshot entries are only read with `Array::Iterate()` and built with
// `Array::New()`, as neither runs
// JavaScript and so both are safe while an exception is pending. Elements
// passed to the iteration callback die with its handle scope, so those that
// must outlive it are escaped or held in globals.

struct js_continuation_lookup_s {
  Local<Value> key;
  EscapableHandleScope *scope;
  bool match;
  Local<Value> value;
};

struct js_continuation_copy_s {
  Isolate *isolate;
  Local<Value> key;
  bool match;
  bool found;
  std::vector<Global<Value>> entries;
};

static Array::CallbackResult
js__lookup_continuation_variable(uint32_t i, Local<Value> element, void *data) {
  auto lookup = reinterpret_cast<js_continuation_lookup_s *>(data);

  if (i % 2 == 0) {
    lookup->match = element == lookup->key;

    return Array::CallbackResult::kContinue;
  }

  if (!lookup->match) return Array::CallbackResult::kContinue;

  lookup->value = lookup->scope->Escape(element);

  return Array::CallbackResult::kBreak;
}

static Array::CallbackResult
js__copy_continuation_variable(uint32_t i, Local<Value> element, void *data) {
  auto copy = reinterpret_cast<js_continuation_copy_s *>(data);

  if (i % 2 == 0) {
    copy->match = element == copy->key;

    if (copy->match) copy->found = true;
  }

  if (!copy->match) copy->entries.emplace_back(copy->isolate, element);

  return Array::CallbackResult::kContinue;
}

static inline void
js__iterate_continuation_snapshot(js_env_t *env, Array::IterationCallback callback, void *data) {
  Local<Array> entries;
  if (!js__get_continuation_entries(env, env->get_continuation_snapshot(), entries)) return;

  auto iterated = entries->Iterate(env->current_context(), callback, data);
  assert(iterated.IsJust());
}

} // namespace

extern "C" int
js_get_continuation_variable(js_env_t *env, js_value_t *variable, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  Local<Value> value;

  {
    auto scope = EscapableHandleScope(env->isolate);

    js_continuation_lookup_s lookup = {js_to_local<Symbol>(variable), &scope};

    js__iterate_continuation_snapshot(env, js__lookup_continuation_variable, &lookup);

    value = lookup.value;
  }

  if (value.IsEmpty()) value = Undefined(env->isolate);

  *result = js_from_local(value);

  return 0;
}

extern "C" int
js_open_continuation_variable_scope(js_env_t *env, js_value_t *variable, js_value_t *value, js_continuation_scope_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto key = js_to_local<Symbol>(variable);

  auto local = js_to_local(value);

  js_continuation_copy_s copy = {env->isolate, key};

  js__iterate_continuation_snapshot(env, js__copy_continuation_variable, &copy);

  if (local->IsUndefined() && !copy.found) {
    *result = js__open_continuation_scope(env, env->get_continuation_snapshot());

    return 0;
  }

  std::vector<Local<Value>> entries;

  entries.reserve(copy.entries.size() + 2);

  for (auto &entry : copy.entries) entries.push_back(entry.Get(env->isolate));

  if (!local->IsUndefined()) {
    entries.push_back(key);
    entries.push_back(local);
  }

  Local<Value> snapshot;

  if (!entries.empty()) {
    snapshot = js__create_continuation_snapshot(env, Array::New(env->isolate, entries.data(), entries.size()));
  }

  *result = js__open_continuation_scope(env, snapshot);

  return 0;
}

extern "C" int
js_get_global(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(env->current_context()->Global());

  return 0;
}

extern "C" int
js_get_object_global(js_env_t *env, js_value_t *object, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Object>(object);

  Local<Context> context;

  if (local->GetCreationContext(env->isolate).ToLocal(&context)) {
    *result = js_from_local(context->Global());
  } else {
    *result = js_from_local(Null(env->isolate));
  }

  return 0;
}

extern "C" int
js_get_undefined(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(Undefined(env->isolate));

  return 0;
}

extern "C" int
js_get_null(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = js_from_local(Null(env->isolate));

  return 0;
}

extern "C" int
js_get_boolean(js_env_t *env, bool value, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  if (value) {
    *result = js_from_local(True(env->isolate));
  } else {
    *result = js_from_local(False(env->isolate));
  }

  return 0;
}

extern "C" int
js_get_value_bool(js_env_t *env, js_value_t *value, bool *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Boolean>(value);

  *result = local->Value();

  return 0;
}

extern "C" int
js_get_value_int32(js_env_t *env, js_value_t *value, int32_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Int32>(value);

  *result = local->Value();

  return 0;
}

extern "C" int
js_get_value_uint32(js_env_t *env, js_value_t *value, uint32_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Uint32>(value);

  *result = local->Value();

  return 0;
}

extern "C" int
js_get_value_int64(js_env_t *env, js_value_t *value, int64_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Number>(value);

  auto number = local->Value();

  if (!std::isfinite(number)) {
    *result = 0;
  } else if (number <= static_cast<double>(INT64_MIN)) {
    *result = INT64_MIN;
  } else if (number >= static_cast<double>(INT64_MAX)) {
    *result = INT64_MAX;
  } else {
    *result = static_cast<int64_t>(number);
  }

  return 0;
}

extern "C" int
js_get_value_double(js_env_t *env, js_value_t *value, double *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Number>(value);

  *result = local->Value();

  return 0;
}

extern "C" int
js_get_value_bigint_int64(js_env_t *env, js_value_t *value, int64_t *result, bool *lossless) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<BigInt>(value);

  auto n = local->Int64Value(lossless);

  *result = n;

  return 0;
}

extern "C" int
js_get_value_bigint_uint64(js_env_t *env, js_value_t *value, uint64_t *result, bool *lossless) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<BigInt>(value);

  auto n = local->Uint64Value(lossless);

  *result = n;

  return 0;
}

extern "C" int
js_get_value_bigint_words(js_env_t *env, js_value_t *value, int *sign, uint64_t *words, size_t len, size_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<BigInt>(value);

  if (sign == nullptr && words == nullptr) {
    *result = size_t(local->WordCount());
  } else if (len != 0) {
    auto count = len > INT_MAX ? INT_MAX : static_cast<int>(len);

    local->ToWordsArray(sign, &count, words);

    if (result) *result = size_t(count);
  } else if (result) *result = 0;

  return 0;
}

extern "C" int
js_get_value_string_utf8(js_env_t *env, js_value_t *value, utf8_t *str, size_t len, size_t *result) {
  // Allow continuing even with a pending exception

  // V8 might flatten the string, which requires a handle scope.
  js_env_scope_t env_scope(env, {.handle_scope = true});

  auto local = js_to_local<String>(value);

  if (str == nullptr) {
    *result = local->Utf8LengthV2(env->isolate);
  } else if (len != 0) {
    auto written = local->WriteUtf8V2(
      env->isolate,
      reinterpret_cast<char *>(str),
      len,
      String::WriteFlags::kReplaceInvalidUtf8
    );

    if (written < len) str[written] = '\0';

    if (result) *result = written;
  } else if (result) *result = 0;

  return 0;
}

extern "C" int
js_get_value_string_utf16le(js_env_t *env, js_value_t *value, utf16_t *str, size_t len, size_t *result) {
  // Allow continuing even with a pending exception

  // V8 might flatten the string, which requires a handle scope.
  js_env_scope_t env_scope(env, {.handle_scope = true});

  auto local = js_to_local<String>(value);

  if (str == nullptr) {
    *result = size_t(local->Length());
  } else if (len != 0) {
    auto written = std::min(len, size_t(local->Length()));

    local->WriteV2(
      env->isolate,
      0,
      uint32_t(written),
      str,
      String::WriteFlags::kNone
    );

    if (written < len) str[written] = u'\0';

    if (result) *result = written;
  } else if (result) *result = 0;

  return 0;
}

extern "C" int
js_get_value_string_latin1(js_env_t *env, js_value_t *value, latin1_t *str, size_t len, size_t *result) {
  // Allow continuing even with a pending exception

  // V8 might flatten the string, which requires a handle scope.
  js_env_scope_t env_scope(env, {.handle_scope = true});

  auto local = js_to_local<String>(value);

  if (str == nullptr) {
    *result = size_t(local->Length());
  } else if (len != 0) {
    auto written = std::min(len, size_t(local->Length()));

    local->WriteOneByteV2(
      env->isolate,
      0,
      uint32_t(written),
      str,
      String::WriteFlags::kNone
    );

    if (written < len) str[written] = '\0';

    if (result) *result = written;
  } else if (result) *result = 0;

  return 0;
}

extern "C" int
js_get_value_external(js_env_t *env, js_value_t *value, void **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<External>(value);

  *result = local->Value(js_external_type_tag);

  return 0;
}

extern "C" int
js_get_value_date(js_env_t *env, js_value_t *value, double *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Date>(value);

  *result = local->ValueOf();

  return 0;
}

extern "C" int
js_get_array_length(js_env_t *env, js_value_t *array, uint32_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Array>(array);

  *result = local->Length();

  return 0;
}

extern "C" int
js_get_array_elements(js_env_t *env, js_value_t *array, js_value_t **elements, size_t len, size_t offset, uint32_t *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Array>(array);

  uint32_t written = 0;

  auto success = env->call_into_javascript<bool>(
    [&] {
      for (uint32_t i = 0, n = uint32_t(len), j = uint32_t(offset), m = local->Length(); i < n && j < m; i++, j++) {
        auto value = local->Get(context, j);

        if (value.IsEmpty()) return false;

        elements[i] = js_from_local(value.ToLocalChecked());

        written++;
      }

      return true;
    }
  );

  if (!success) return js__error(env);

  if (result) *result = written;

  return 0;
}

extern "C" int
js_set_array_elements(js_env_t *env, js_value_t *array, js_value_t *const elements[], size_t len, size_t offset) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Array>(array);

  auto success = env->call_into_javascript<bool>(
    [&] {
      for (uint32_t i = 0, n = uint32_t(len), j = uint32_t(offset); i < n; i++, j++) {
        auto value = local->Set(context, j, js_to_local(elements[i]));

        if (value.IsNothing()) return false;
      }

      return true;
    }
  );

  if (!success) return js__error(env);

  return 0;
}

extern "C" int
js_get_prototype(js_env_t *env, js_value_t *object, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<Object>(object);

  *result = js_from_local(local->GetPrototype());

  return 0;
}

extern "C" int
js_set_prototype(js_env_t *env, js_value_t *object, js_value_t *prototype) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->SetPrototype(context, js_to_local(prototype));
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_seal(js_env_t *env, js_value_t *object) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->SetIntegrityLevel(context, IntegrityLevel::kSealed);
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_freeze(js_env_t *env, js_value_t *object) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->SetIntegrityLevel(context, IntegrityLevel::kFrozen);
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_get_property_names(js_env_t *env, js_value_t *object, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto mode = KeyCollectionMode::kIncludePrototypes;

  auto property_filter = static_cast<PropertyFilter>(
    PropertyFilter::ONLY_ENUMERABLE |
    PropertyFilter::SKIP_SYMBOLS
  );

  auto index_filter = IndexFilter::kIncludeIndices;

  auto key_conversion = KeyConversionMode::kConvertToString;

  auto names = env->call_into_javascript<Array>(
    [&] {
      return local->GetPropertyNames(
        context,
        mode,
        property_filter,
        index_filter,
        key_conversion
      );
    }
  );

  if (names.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(names.ToLocalChecked());

  return 0;
}

namespace {

static inline KeyCollectionMode
js_to_key_collection_mode(js_key_collection_mode_t mode) {
  switch (mode) {
  case js_key_include_prototypes:
  default:
    return KeyCollectionMode::kIncludePrototypes;
  case js_key_own_only:
    return KeyCollectionMode::kOwnOnly;
  }
}

static inline KeyConversionMode
js_to_key_conversion_mode(js_key_conversion_mode_t mode) {
  switch (mode) {
  case js_key_convert_to_string:
  default:
    return KeyConversionMode::kConvertToString;
  case js_key_keep_numbers:
    return KeyConversionMode::kKeepNumbers;
  }
}

static inline PropertyFilter
js_to_property_filter(js_property_filter_t filter) {
  PropertyFilter result = PropertyFilter::ALL_PROPERTIES;

  if (filter & js_property_only_writable) {
    result = static_cast<PropertyFilter>(result | PropertyFilter::ONLY_WRITABLE);
  }

  if (filter & js_property_only_enumerable) {
    result = static_cast<PropertyFilter>(result | PropertyFilter::ONLY_ENUMERABLE);
  }

  if (filter & js_property_only_configurable) {
    result = static_cast<PropertyFilter>(result | PropertyFilter::ONLY_CONFIGURABLE);
  }

  if (filter & js_property_skip_strings) {
    result = static_cast<PropertyFilter>(result | PropertyFilter::SKIP_STRINGS);
  }

  if (filter & js_property_skip_symbols) {
    result = static_cast<PropertyFilter>(result | PropertyFilter::SKIP_SYMBOLS);
  }

  return result;
}

static inline IndexFilter
js_to_index_filter(js_index_filter_t filter) {
  switch (filter) {
  case js_index_include_indices:
  default:
    return IndexFilter::kIncludeIndices;
  case js_index_skip_indices:
    return IndexFilter::kSkipIndices;
  }
}

} // namespace

extern "C" int
js_get_filtered_property_names(js_env_t *env, js_value_t *object, js_key_collection_mode_t mode, js_property_filter_t property_filter, js_index_filter_t index_filter, js_key_conversion_mode_t key_conversion, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto names = env->call_into_javascript<Array>(
    [&] {
      return local->GetPropertyNames(
        context,
        js_to_key_collection_mode(mode),
        js_to_property_filter(property_filter),
        js_to_index_filter(index_filter),
        js_to_key_conversion_mode(key_conversion)
      );
    }
  );

  if (names.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(names.ToLocalChecked());

  return 0;
}

extern "C" int
js_get_property(js_env_t *env, js_value_t *object, js_value_t *key, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto value = env->call_into_javascript<Value>(
    [&] {
      return local->Get(context, js_to_local(key));
    }
  );

  if (value.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(value.ToLocalChecked());

  return 0;
}

extern "C" int
js_has_property(js_env_t *env, js_value_t *object, js_value_t *key, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Has(context, js_to_local(key));
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (result) *result = success.ToChecked();

  return 0;
}

extern "C" int
js_has_own_property(js_env_t *env, js_value_t *object, js_value_t *key, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->HasOwnProperty(context, js_to_local<Name>(key));
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (result) *result = success.ToChecked();

  return 0;
}

extern "C" int
js_set_property(js_env_t *env, js_value_t *object, js_value_t *key, js_value_t *value) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Set(context, js_to_local(key), js_to_local(value));
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_delete_property(js_env_t *env, js_value_t *object, js_value_t *key, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Delete(context, js_to_local(key));
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (result) *result = success.ToChecked();

  return 0;
}

extern "C" int
js_get_named_property(js_env_t *env, js_value_t *object, const char *name, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto key = js_to_string_utf8(env, name, -1, true);

  if (key.IsEmpty()) return js__error(env);

  auto value = env->call_into_javascript<Value>(
    [&] {
      return local->Get(context, key.ToLocalChecked());
    }
  );

  if (value.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(value.ToLocalChecked());

  return 0;
}

extern "C" int
js_has_named_property(js_env_t *env, js_value_t *object, const char *name, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto key = js_to_string_utf8(env, name, -1, true);

  if (key.IsEmpty()) return js__error(env);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Has(context, key.ToLocalChecked());
    }
  );

  if (success.IsNothing()) return js__error(env);

  *result = success.ToChecked();

  return 0;
}

extern "C" int
js_set_named_property(js_env_t *env, js_value_t *object, const char *name, js_value_t *value) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto key = js_to_string_utf8(env, name, -1, true);

  if (key.IsEmpty()) return js__error(env);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Set(context, key.ToLocalChecked(), js_to_local(value));
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_delete_named_property(js_env_t *env, js_value_t *object, const char *name, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto key = js_to_string_utf8(env, name, -1, true);

  if (key.IsEmpty()) return js__error(env);

  auto value = env->call_into_javascript<bool>(
    [&] {
      return local->Delete(context, key.ToLocalChecked());
    }
  );

  if (value.IsNothing()) return js__error(env);

  if (result) *result = value.ToChecked();

  return 0;
}

extern "C" int
js_get_element(js_env_t *env, js_value_t *object, uint32_t index, js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto value = env->call_into_javascript<Value>(
    [&] {
      return local->Get(context, index);
    }
  );

  if (value.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(value.ToLocalChecked());

  return 0;
}

extern "C" int
js_has_element(js_env_t *env, js_value_t *object, uint32_t index, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Has(context, index);
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (result) *result = success.ToChecked();

  return 0;
}

extern "C" int
js_set_element(js_env_t *env, js_value_t *object, uint32_t index, js_value_t *value) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Set(context, index, js_to_local(value));
    }
  );

  if (success.IsNothing()) return js__error(env);

  return 0;
}

extern "C" int
js_delete_element(js_env_t *env, js_value_t *object, uint32_t index, bool *result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto local = js_to_local<Object>(object);

  auto success = env->call_into_javascript<bool>(
    [&] {
      return local->Delete(context, index);
    }
  );

  if (success.IsNothing()) return js__error(env);

  if (result) *result = success.ToChecked();

  return 0;
}

extern "C" int
js_get_string_view(js_env_t *env, js_value_t *string, js_string_encoding_t *encoding, const void **data, size_t *len, js_string_view_t **result) {
  // Allow continuing even with a pending exception

  // V8 might flatten the string, which requires a handle scope.
  js_env_scope_t env_scope(env, {.handle_scope = true});

  auto view = env->allocations->string_views.alloc(env->isolate, js_to_local<String>(string));

  if (encoding) *encoding = view->encoding;

  if (data) *data = view->data;

  if (len) *len = view->len;

  *result = view;

  return 0;
}

extern "C" int
js_release_string_view(js_env_t *env, js_string_view_t *view) {
  // Allow continuing even with a pending exception

  env->allocations->string_views.free(view);

  return 0;
}

extern "C" int
js_get_callback_info(js_env_t *env, const js_callback_info_t *info, size_t *argc, js_value_t *argv[], js_value_t **receiver, void **data) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto args = reinterpret_cast<const FunctionCallbackInfo<Value> *>(info);

  auto const n = args->Length();

  if (argv) {
    auto i = 0;
    auto const m = *argc;

    for (; i < n && i < m; i++) {
      argv[i] = js_from_local(args->operator[](i));
    }

    if (i < m) {
      auto undefined = js_from_local(Undefined(env->isolate));

      for (; i < m; i++) {
        argv[i] = undefined;
      }
    }
  }

  if (argc) *argc = size_t(n);

  if (receiver) *receiver = js_from_local(args->This());

  if (data) {
    *data = env->bindings.functions.entries[size_t(args->DataV2().As<Integer>()->Value())]->data;
  }

  return 0;
}

extern "C" int
js_get_typed_callback_info(const js_typed_callback_info_t *info, js_env_t **env, void **data) {
  // Allow continuing even with a pending exception

  auto args = reinterpret_cast<const FastApiCallbackOptions *>(info);

  auto callback_env = js_env_t::from(args->isolate);

  if (env) *env = callback_env;

  if (data) {
    *data = callback_env->bindings.functions.entries[size_t(args->DataV2().As<Integer>()->Value())]->data;
  }

  return 0;
}

extern "C" int
js_get_new_target(js_env_t *env, const js_callback_info_t *info, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto args = reinterpret_cast<const FunctionCallbackInfo<Value> *>(info);

  *result = js_from_local(args->NewTarget());

  return 0;
}

extern "C" int
js_get_arraybuffer_info(js_env_t *env, js_value_t *arraybuffer, void **data, size_t *len) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<ArrayBuffer>(arraybuffer);

  if (data) *data = local->Data();

  if (len) *len = local->ByteLength();

  return 0;
}

extern "C" int
js_get_sharedarraybuffer_info(js_env_t *env, js_value_t *arraybuffer, void **data, size_t *len) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<SharedArrayBuffer>(arraybuffer);

  if (data) *data = local->Data();

  if (len) *len = local->ByteLength();

  return 0;
}

namespace {

static inline void
js_get_arraybufferview_info(js_env_t *env, Local<ArrayBufferView> view, void **data, js_value_t **arraybuffer, size_t *offset) {
  if (arraybuffer) {
    auto buffer = view->GetBuffer();

    if (data) *data = static_cast<uint8_t *>(buffer->Data()) + view->ByteOffset();

    *arraybuffer = js_from_local(buffer);
  } else if (data) {
    if (view->HasBuffer()) {
      auto span = view->GetContents(MemorySpan<uint8_t>());

      *data = span.data();
    } else {
      auto scope = HandleScope(env->isolate);

      auto buffer = view->GetBuffer();

      *data = static_cast<uint8_t *>(buffer->Data()) + view->ByteOffset();
    }
  }

  if (offset) *offset = view->ByteOffset();
}

} // namespace

extern "C" int
js_get_typedarray_info(js_env_t *env, js_value_t *typedarray, js_typedarray_type_t *type, void **data, size_t *len, js_value_t **arraybuffer, size_t *offset) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<TypedArray>(typedarray);

  if (type) {
    if (local->IsInt8Array()) {
      *type = js_int8array;
    } else if (local->IsUint8Array()) {
      *type = js_uint8array;
    } else if (local->IsUint8ClampedArray()) {
      *type = js_uint8clampedarray;
    } else if (local->IsInt16Array()) {
      *type = js_int16array;
    } else if (local->IsUint16Array()) {
      *type = js_uint16array;
    } else if (local->IsInt32Array()) {
      *type = js_int32array;
    } else if (local->IsUint32Array()) {
      *type = js_uint32array;
    } else if (local->IsFloat16Array()) {
      *type = js_float16array;
    } else if (local->IsFloat32Array()) {
      *type = js_float32array;
    } else if (local->IsFloat64Array()) {
      *type = js_float64array;
    } else if (local->IsBigInt64Array()) {
      *type = js_bigint64array;
    } else if (local->IsBigUint64Array()) {
      *type = js_biguint64array;
    }
  }

  if (len) *len = local->Length();

  js_get_arraybufferview_info(env, local, data, arraybuffer, offset);

  return 0;
}

extern "C" int
js_get_dataview_info(js_env_t *env, js_value_t *dataview, void **data, size_t *len, js_value_t **arraybuffer, size_t *offset) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  auto local = js_to_local<DataView>(dataview);

  if (len) *len = local->ByteLength();

  js_get_arraybufferview_info(env, local, data, arraybuffer, offset);

  return 0;
}

extern "C" int
js_call_function(js_env_t *env, js_value_t *receiver, js_value_t *function, size_t argc, js_value_t *const argv[], js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (argc > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid arguments length");
    assert(err == 0);

    return js__error(env);
  }

  auto context = env->current_context();

  auto local = env->call_into_javascript<Value>(
    [&] {
      return js_to_local<Function>(function)
        ->Call(
          context,
          js_to_local(receiver),
          static_cast<int>(argc),
          reinterpret_cast<Local<Value> *>(const_cast<js_value_t **>(argv))
        );
    }
  );

  if (local.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_call_function_with_checkpoint(js_env_t *env, js_value_t *receiver, js_value_t *function, size_t argc, js_value_t *const argv[], js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (argc > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid arguments length");
    assert(err == 0);

    return js__error(env);
  }

  auto context = env->current_context();

  auto local = env->call_into_javascript<Value>(
    [&] {
      return js_to_local<Function>(function)
        ->Call(
          context,
          js_to_local(receiver),
          static_cast<int>(argc),
          reinterpret_cast<Local<Value> *>(const_cast<js_value_t **>(argv))
        );
    },
    true /* always_checkpoint */
  );

  if (local.IsEmpty()) return js__error(env);

  if (result) *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_queue_microtask(js_env_t *env, js_value_t *function) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  env->isolate->EnqueueMicrotask(js_to_local<Function>(function));

  if (env->depth == 0) env->run_microtasks();

  return 0;
}

extern "C" int
js_queue_microtask_with_callback(js_env_t *env, js_task_cb cb, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto task = env->allocations->microtasks.alloc(env, cb, data);

  env->isolate->EnqueueMicrotask(js_microtask_t::on_run, task);

  if (env->depth == 0) env->run_microtasks();

  return 0;
}

extern "C" int
js_new_instance(js_env_t *env, js_value_t *constructor, size_t argc, js_value_t *const argv[], js_value_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (argc > INT_MAX) {
    err = js_throw_range_error(env, NULL, "Invalid arguments length");
    assert(err == 0);

    return js__error(env);
  }

  auto context = env->current_context();

  auto local = env->call_into_javascript<Object>(
    [&] {
      return js_to_local<Function>(constructor)
        ->NewInstance(
          context,
          static_cast<int>(argc),
          reinterpret_cast<Local<Value> *>(const_cast<js_value_t **>(argv))
        );
    }
  );

  if (local.IsEmpty()) return js__error(env);

  *result = js_from_local(local.ToLocalChecked());

  return 0;
}

extern "C" int
js_create_threadsafe_function(js_env_t *env, js_value_t *function, size_t queue_limit, size_t initial_thread_count, js_finalize_cb finalize_cb, void *finalize_hint, void *context, js_threadsafe_function_cb cb, js_threadsafe_function_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  if (function == nullptr && cb == nullptr) {
    err = js_throw_error(env, NULL, "Either a function or a callback must be provided");
    assert(err == 0);

    return js__error(env);
  };

  if (initial_thread_count == 0) {
    err = js_throw_error(env, NULL, "Initial thread count must be greater than 0");
    assert(err == 0);

    return js__error(env);
  }

  if (env->closing) {
    err = js_throw_error(env, NULL, "Environment is being destroyed");
    assert(err == 0);

    return js__error(env);
  }

  auto threadsafe_function = new js_threadsafe_function_t(env, queue_limit, initial_thread_count, cb, context, finalize_cb, finalize_hint);

  env->threadsafe_functions.insert(threadsafe_function);

  if (function) {
    threadsafe_function->function.Reset(env->isolate, js_to_local(function));
  }

  *result = threadsafe_function;

  return 0;
}

extern "C" int
js_get_threadsafe_function_context(js_threadsafe_function_t *function, void **result) {
  // Allow continuing even with a pending exception

  *result = function->context;

  return 0;
}

extern "C" int
js_call_threadsafe_function(js_threadsafe_function_t *function, void *data, js_threadsafe_function_call_mode_t mode) {
  // Allow continuing even with a pending exception

  return function->push(data, mode);
}

extern "C" int
js_acquire_threadsafe_function(js_threadsafe_function_t *function) {
  // Allow continuing even with a pending exception

  return function->acquire();
}

extern "C" int
js_release_threadsafe_function(js_threadsafe_function_t *function, js_threadsafe_function_release_mode_t mode) {
  // Allow continuing even with a pending exception

  return function->release(mode);
}

extern "C" int
js_ref_threadsafe_function(js_env_t *env, js_threadsafe_function_t *function) {
  // Allow continuing even with a pending exception

  function->ref();

  return 0;
}

extern "C" int
js_unref_threadsafe_function(js_env_t *env, js_threadsafe_function_t *function) {
  // Allow continuing even with a pending exception

  function->unref();

  return 0;
}

extern "C" int
js_add_teardown_callback(js_env_t *env, js_teardown_cb callback, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  auto status = env->add_teardown_callback(callback, data);

  switch (status) {
  case js_teardown_queue_t::status::already_registered:
    err = js_throw_error(env, NULL, "Teardown callback has already been registered");
    assert(err == 0);

    return js__error(env);

  case js_teardown_queue_t::status::drained:
    err = js_throw_error(env, NULL, "Teardown queue has already drained");
    assert(err == 0);

    return js__error(env);

  default:
    assert(status == js_teardown_queue_s::status::success);

    return 0;
  }
}

extern "C" int
js_remove_teardown_callback(js_env_t *env, js_teardown_cb callback, void *data) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  auto status = env->remove_teardown_callback(callback, data);

  switch (status) {
  case js_teardown_queue_t::status::not_registered:
    err = js_throw_error(env, NULL, "Teardown callback has not been registered");
    assert(err == 0);

    return js__error(env);

  default:
    assert(status == js_teardown_queue_s::status::success);

    return 0;
  }

  return 0;
}

namespace {

static void
js_call_deferred_teardown(void *data) {
  auto handle = reinterpret_cast<js_deferred_teardown_t *>(data);

  handle->cb(handle, handle->data);
}

} // namespace

extern "C" int
js_add_deferred_teardown_callback(js_env_t *env, js_deferred_teardown_cb callback, void *data, js_deferred_teardown_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  if (env->deferred_teardowns.contains({callback, data})) {
    err = js_throw_error(env, NULL, "Teardown callback has already been registered");
    assert(err == 0);

    return js__error(env);
  }

  auto handle = env->allocations->deferred_teardowns.alloc(env, callback, data);

  auto status = env->add_teardown_callback(js_call_deferred_teardown, handle);

  switch (status) {
  case js_teardown_queue_t::status::drained:
    env->allocations->deferred_teardowns.free(handle);

    err = js_throw_error(env, NULL, "Teardown queue has already drained");
    assert(err == 0);

    return js__error(env);

  default:
    assert(status == js_teardown_queue_s::status::success);

    env->deferred_teardowns.emplace(callback, data);

    if (result) *result = handle;

    return 0;
  }
}

extern "C" int
js_finish_deferred_teardown_callback(js_deferred_teardown_t *handle) {
  // Allow continuing even with a pending exception

  auto status = handle->env->remove_teardown_callback(js_call_deferred_teardown, handle);

  assert(status == js_teardown_queue_s::status::success);

  handle->env->deferred_teardowns.erase({handle->cb, handle->data});

  handle->env->allocations->deferred_teardowns.free(handle);

  return 0;
}

extern "C" int
js_throw(js_env_t *env, js_value_t *error) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto local = js_to_local(error);

  // A garbage collection while throwing may run finalizers, which would take a
  // record made before V8 holds the exception for a stale one.
  env->isolate->ThrowException(local);

  env->record_exception(local, env->depth > 0);

  return 0;
}

namespace {

template <Local<Value> Error(Local<String> message, Local<Value> options)>
static inline int
js_throw_error(js_env_t *env, const char *code, const char *message) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  auto context = env->current_context();

  auto string = js_to_string_utf8(env, message, -1, true);

  if (string.IsEmpty()) return js__error(env);

  auto error = Error(string.ToLocalChecked(), {}).As<Object>();

  if (code) {
    auto string = js_to_string_utf8(env, code, -1, true);

    if (string.IsEmpty()) return js__error(env);

    // Defined rather than set, so no setter on the prototype chain runs.
    error->CreateDataProperty(context, js_to_string_utf8_literal(env, "code", true), string.ToLocalChecked()).Check();
  }

  return js_throw(env, js_from_local(error));
}

template <Local<Value> Error(Local<String> message, Local<Value> options)>
static inline int
js_throw_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  if (env->is_exception_pending()) return js__error(env);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"

  va_list args_copy;
  va_copy(args_copy, args);

  auto size = vsnprintf(nullptr, 0, message, args_copy);

  va_end(args_copy);

  size += 1 /* NULL */;

  auto formatted = std::vector<char>(size_t(size));

  va_copy(args_copy, args);

  vsnprintf(formatted.data(), size_t(size), message, args_copy);

  va_end(args_copy);

#pragma clang diagnostic pop

  return js_throw_error<Error>(env, code, formatted.data());
}

} // namespace

extern "C" int
js_throw_error(js_env_t *env, const char *code, const char *message) {
  return js_throw_error<Exception::Error>(env, code, message);
}

extern "C" int
js_throw_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  return js_throw_verrorf<Exception::Error>(env, code, message, args);
}

extern "C" int
js_throw_errorf(js_env_t *env, const char *code, const char *message, ...) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  va_list args;
  va_start(args, message);

  err = js_throw_verrorf<Exception::Error>(env, code, message, args);

  va_end(args);

  return err;
}

extern "C" int
js_throw_type_error(js_env_t *env, const char *code, const char *message) {
  return js_throw_error<Exception::TypeError>(env, code, message);
}

extern "C" int
js_throw_type_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  return js_throw_verrorf<Exception::TypeError>(env, code, message, args);
}

extern "C" int
js_throw_type_errorf(js_env_t *env, const char *code, const char *message, ...) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  va_list args;
  va_start(args, message);

  err = js_throw_verrorf<Exception::TypeError>(env, code, message, args);

  va_end(args);

  return err;
}

extern "C" int
js_throw_range_error(js_env_t *env, const char *code, const char *message) {
  return js_throw_error<Exception::RangeError>(env, code, message);
}

extern "C" int
js_throw_range_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  return js_throw_verrorf<Exception::RangeError>(env, code, message, args);
}

extern "C" int
js_throw_range_errorf(js_env_t *env, const char *code, const char *message, ...) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  va_list args;
  va_start(args, message);

  err = js_throw_verrorf<Exception::RangeError>(env, code, message, args);

  va_end(args);

  return err;
}

extern "C" int
js_throw_syntax_error(js_env_t *env, const char *code, const char *message) {
  return js_throw_error<Exception::SyntaxError>(env, code, message);
}

extern "C" int
js_throw_syntax_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  return js_throw_verrorf<Exception::SyntaxError>(env, code, message, args);
}

extern "C" int
js_throw_syntax_errorf(js_env_t *env, const char *code, const char *message, ...) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  va_list args;
  va_start(args, message);

  err = js_throw_verrorf<Exception::SyntaxError>(env, code, message, args);

  va_end(args);

  return err;
}

extern "C" int
js_throw_reference_error(js_env_t *env, const char *code, const char *message) {
  return js_throw_error<Exception::ReferenceError>(env, code, message);
}

extern "C" int
js_throw_reference_verrorf(js_env_t *env, const char *code, const char *message, va_list args) {
  return js_throw_verrorf<Exception::ReferenceError>(env, code, message, args);
}

extern "C" int
js_throw_reference_errorf(js_env_t *env, const char *code, const char *message, ...) {
  if (env->is_exception_pending()) return js__error(env);

  int err;

  va_list args;
  va_start(args, message);

  err = js_throw_verrorf<Exception::ReferenceError>(env, code, message, args);

  va_end(args);

  return err;
}

extern "C" int
js_is_exception_pending(js_env_t *env, bool *result) {
  // Allow continuing even with a pending exception

  *result = env->is_exception_pending();

  return 0;
}

extern "C" int
js_get_and_clear_last_exception(js_env_t *env, js_value_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->discard_caught_exception();

  if (env->exception.IsEmpty()) return js_get_undefined(env, result);

  *result = js_from_local(env->exception.Get(env->isolate));

  env->exception.Reset();

  // The callback's TryCatch also holds the exception, which would otherwise
  // leave V8 with an exception pending for the rest of the callback.
  auto try_catch = env->callback_try_catch;

  if (try_catch && try_catch->HasCaught()) try_catch->Reset();

  return 0;
}

extern "C" int
js_fatal_exception(js_env_t *env, js_value_t *error) {
  // Allow continuing even with a pending exception

  if (env->callbacks.uncaught_exception == nullptr) return 0;

  js_env_scope_t env_scope(env);

  env->uncaught_exception(js_to_local(error));

  return 0;
}

extern "C" int
js_terminate_execution(js_env_t *env) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->isolate->TerminateExecution();

  return 0;
}

extern "C" int
js_adjust_external_memory(js_env_t *env, int64_t change_in_bytes, int64_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->memory.Update(env->isolate, change_in_bytes);

  if (result) *result = ExternalMemoryAccounter::GetTotalAmountOfExternalAllocatedMemoryForTesting(env->isolate);

  return 0;
}

extern "C" int
js_request_garbage_collection(js_env_t *env) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  if (env->platform->options.expose_garbage_collection) {
    env->isolate->RequestGarbageCollectionForTesting(Isolate::GarbageCollectionType::kFullGarbageCollection);
  }

  return 0;
}

namespace {

static inline std::optional<js_garbage_collection_type_t>
js_to_garbage_collection_type(GCType type) {
  switch (type) {
  case GCType::kGCTypeScavenge:
    return js_garbage_collection_type_generational;
  case GCType::kGCTypeMarkSweepCompact:
    return js_garbage_collection_type_mark_compact;
  default:
    return std::nullopt;
  }
}

static void
js_garbage_collection_tracking_prologue(Isolate *isolate, GCType type, GCCallbackFlags flags, void *data) {
  auto t = js_to_garbage_collection_type(type);

  auto tracking = static_cast<js_garbage_collection_tracking_t *>(data);

  tracking->options.start(t.value(), tracking->data);
}

static void
js_garbage_collection_tracking_epilogue(Isolate *isolate, GCType type, GCCallbackFlags flags, void *data) {
  auto t = js_to_garbage_collection_type(type);

  auto tracking = static_cast<js_garbage_collection_tracking_t *>(data);

  tracking->options.end(t.value(), tracking->data);
}

} // namespace

extern "C" int
js_enable_garbage_collection_tracking(js_env_t *env, const js_garbage_collection_tracking_options_t *options, void *data, js_garbage_collection_tracking_t **result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  *result = env->allocations->garbage_collection_tracking.alloc(env, *options, data);

  return 0;
}

extern "C" int
js_disable_garbage_collection_tracking(js_env_t *env, js_garbage_collection_tracking_t *tracking) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  env->allocations->garbage_collection_tracking.free(tracking);

  return 0;
}

extern "C" int
js_get_heap_statistics(js_env_t *env, js_heap_statistics_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  HeapStatistics heap_statistics;

  env->isolate->GetHeapStatistics(&heap_statistics);

  result->total_heap_size = heap_statistics.total_heap_size();
  result->used_heap_size = heap_statistics.used_heap_size();

  if (result->version >= 1) {
    result->external_memory = heap_statistics.external_memory();
  }

  return 0;
}

extern "C" int
js_get_heap_space_statistics(js_env_t *env, js_heap_space_statistics_t statistics[], size_t len, size_t offset, size_t *result) {
  // Allow continuing even with a pending exception

  js_env_scope_t env_scope(env);

  if (statistics == nullptr) {
    *result = env->isolate->NumberOfHeapSpaces();
  } else if (len != 0) {
    HeapSpaceStatistics heap_space_statistics;

    size_t written = 0;

    for (size_t i = 0, n = env->isolate->NumberOfHeapSpaces(), j = offset; i < len && j < n; i++, j++) {
      env->isolate->GetHeapSpaceStatistics(&heap_space_statistics, j);

      statistics[i] = {
        .version = 0,

        .space_name = heap_space_statistics.space_name(),
        .space_size = heap_space_statistics.space_size(),
        .space_used_size = heap_space_statistics.space_used_size(),
        .space_available_size = heap_space_statistics.space_available_size()
      };

      written++;
    }

    if (result) *result = written;
  } else if (result) *result = 0;

  return 0;
}

extern "C" int
js_create_inspector(js_env_t *env, js_inspector_t **result) {
  if (env->is_exception_pending()) return js__error(env);

  js_env_scope_t env_scope(env);

  int err;

  // The engine inspector installs functions into the context that cannot be
  // serialized, even once it has been destroyed.
  if (env->snapshot.creator) {
    err = js_throw_error(env, NULL, "Inspectors are not supported in environments created for snapshotting");
    assert(err == 0);

    return js__error(env);
  }

  *result = env->allocations->inspectors.alloc(env);

  return 0;
}

extern "C" int
js_destroy_inspector(js_env_t *env, js_inspector_t *inspector) {
  js_env_scope_t env_scope(env);

  env->allocations->inspectors.free(inspector);

  return 0;
}

extern "C" int
js_on_inspector_response(js_env_t *env, js_inspector_t *inspector, js_inspector_message_cb cb, void *data) {
  inspector->channel.cb = cb;
  inspector->channel.data = data;

  return 0;
}

extern "C" int
js_on_inspector_paused(js_env_t *env, js_inspector_t *inspector, js_inspector_paused_cb cb, void *data) {
  inspector->cb = cb;
  inspector->data = data;

  return 0;
}

extern "C" int
js_connect_inspector(js_env_t *env, js_inspector_t *inspector) {
  js_env_scope_t env_scope(env);

  inspector->connect();

  return 0;
}

extern "C" int
js_send_inspector_request(js_env_t *env, js_inspector_t *inspector, const char *message, size_t len) {
  js_env_scope_t env_scope(env);

  inspector->send(message, len);

  return 0;
}

extern "C" int
js_attach_context_to_inspector(js_env_t *env, js_inspector_t *inspector, js_context_t *context, const char *name, size_t len) {
  js_env_scope_t env_scope(env);

  if (name && len == size_t(-1)) len = strlen(name);

  inspector->attach(context->context.Get(env->isolate), name ? StringView(reinterpret_cast<const uint8_t *>(name), len) : StringView());

  return 0;
}

extern "C" int
js_detach_context_from_inspector(js_env_t *env, js_inspector_t *inspector, js_context_t *context) {
  js_env_scope_t env_scope(env);

  inspector->detach(context->context.Get(env->isolate));

  return 0;
}
