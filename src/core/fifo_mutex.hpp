#pragma once
// A mutex that serves lock() calls in arrival order, like the TS `withDb` promise queue.

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace tdb {

/**
 * A ticket lock: each lock() takes the next ticket and waits until that ticket is served. std::mutex is not fair, so a
 * thread that unlocks and locks again at once (ingest() between sources) can keep a waiting upload out for a whole
 * adapter. Meets BasicLockable, so std::lock_guard and std::scoped_lock work with it.
 */
class FifoMutex {
 public:
  /** Waits until every earlier lock() call has unlocked, then holds the lock. */
  void lock() {
    std::unique_lock hold(mu_);
    const uint64_t ticket = next_++;
    turn_.wait(hold, [&] { return serving_ == ticket; });
  }

  /** Hands the lock to the next ticket. Call it only from the thread that holds the lock. */
  void unlock() {
    {
      const std::scoped_lock hold(mu_);
      ++serving_;
    }
    turn_.notify_all();
  }

  /**
   * Counts the lock() calls that hold the lock or wait for it.
   *
   * Returns:
   *   0 when the lock is free, 1 when it is held and nobody waits, and so on.
   */
  [[nodiscard]] uint64_t queue_length() const {
    const std::scoped_lock hold(mu_);
    return next_ - serving_;
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable turn_;
  uint64_t next_ = 0;     // the ticket the next lock() call takes
  uint64_t serving_ = 0;  // the ticket that holds the lock (or may take it now)
};

}  // namespace tdb
