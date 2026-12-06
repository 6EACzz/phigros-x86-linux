// Small integer-handle table shared by the platform hostcall families.
//
// Hostcalls speak in int32 handles because that is what fits in one arm64
// argument register and what the guest side (AAudioStream*, SLObjectItf, ...)
// can store.  A handle is opaque to the guest: it is never a pointer, so a
// guest cannot forge one into host memory.  Handle 0 is reserved (invalid),
// handles are positive, and lookups on closed/forged handles return nullptr.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace phx::platform {

template <typename T>
class HandleTable {
 public:
  // Returns a new positive handle, or -ENOMEM (=-12) when the counter wraps.
  int32_t Add(std::unique_ptr<T> object) {
    std::lock_guard<std::mutex> lock(mu_);
    for (;;) {
      if (next_ <= 0) return -12;
      int32_t h = next_++;
      if (objects_.emplace(h, std::move(object)).second) return h;
      // Extremely unlikely: wrapped into a live handle.  Keep walking.
    }
  }

  T* Get(int32_t handle) {
    if (handle <= 0) return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = objects_.find(handle);
    return it == objects_.end() ? nullptr : it->second.get();
  }

  // Removes and returns ownership; empty unique_ptr when the handle is unknown.
  std::unique_ptr<T> Remove(int32_t handle) {
    if (handle <= 0) return nullptr;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = objects_.find(handle);
    if (it == objects_.end()) return nullptr;
    std::unique_ptr<T> out = std::move(it->second);
    objects_.erase(it);
    return out;
  }

  size_t size() {
    std::lock_guard<std::mutex> lock(mu_);
    return objects_.size();
  }

  // Drops every entry (used by shutdown paths / tests).
  void Clear() {
    std::lock_guard<std::mutex> lock(mu_);
    objects_.clear();
  }

 private:
  std::mutex mu_;
  std::unordered_map<int32_t, std::unique_ptr<T>> objects_;
  int32_t next_ = 1;
};

}  // namespace phx::platform
