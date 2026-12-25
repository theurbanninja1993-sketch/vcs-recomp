#ifndef PS2_SPINLOCK_H
#define PS2_SPINLOCK_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

// Recursive spinlock for the locks taken on the emulation's hot paths - the GS
// registers, the GIF arbiter, SIF RPC and the IOP call gate. They are taken
// millions of times a second while their critical sections are a handful of
// stores and contention is rare (the renderer and the settings UI mostly), and
// a std::recursive_mutex costs a full pthread lock/unlock every time - which
// showed up as 14% of a sampled profile. An atomic owner plus a depth is
// equivalent for that shape and far cheaper.
class Ps2SpinLock
{
public:
    void lock()
    {
        const uintptr_t self = currentThreadToken();
        if (m_owner.load(std::memory_order_relaxed) == self)
        {
            ++m_depth;
            return;
        }
        // Compare-exchange, not exchange: a waiter that swapped its token in
        // would overwrite the owner's, and an owner that then re-entered would
        // no longer see itself as the owner and wait for its own release.
        uintptr_t expected = 0u;
        while (!m_owner.compare_exchange_weak(expected, self, std::memory_order_acquire, std::memory_order_relaxed))
        {
            while (m_owner.load(std::memory_order_relaxed) != 0u)
                std::this_thread::yield();
            expected = 0u;
        }
        m_depth = 1;
    }

    void unlock()
    {
        if (--m_depth == 0u)
            m_owner.store(0u, std::memory_order_release);
    }

private:
    static uintptr_t currentThreadToken()
    {
        static std::atomic<uintptr_t> s_next{1u};
        static thread_local const uintptr_t s_token = s_next.fetch_add(1u, std::memory_order_relaxed);
        return s_token;
    }

    std::atomic<uintptr_t> m_owner{0u};
    uint32_t m_depth = 0u; // only the owner touches this
};

// A std::mutex (not recursive) for a lock that one thread takes very often and
// others hardly ever: free, it costs two inline instructions. std::mutex is two
// calls into the system library each time, a fifth of the GS frontend's time on
// Windows. Unlike Ps2SpinLock its waiters sleep, as the holder may, too.
class Ps2LightMutex
{
public:
    void lock()
    {
        uint32_t expected = kFree;
        if (!m_state.compare_exchange_strong(expected, kTaken, std::memory_order_acquire, std::memory_order_relaxed)) [[unlikely]]
            wait();
    }

    bool try_lock()
    {
        uint32_t expected = kFree;
        return m_state.compare_exchange_strong(expected, kTaken, std::memory_order_acquire, std::memory_order_relaxed);
    }

    void unlock()
    {
        if (m_state.exchange(kFree, std::memory_order_release) == kAwaited) [[unlikely]]
            wake();
    }

private:
    static constexpr uint32_t kFree = 0u, kTaken = 1u, kAwaited = 2u; // kAwaited: taken, and somebody may sleep

#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    void wait()
    {
        // Under m_sleep from marking the lock to sleeping: wake() cannot come between.
        std::unique_lock<std::mutex> sleep(m_sleep);
        while (m_state.exchange(kAwaited, std::memory_order_acquire) != kFree)
            m_wake.wait(sleep);
    }

#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline, cold))
#endif
    void wake()
    {
        {
            std::lock_guard<std::mutex> sleep(m_sleep);
        }
        m_wake.notify_one(); // it marks the lock again, so its unlock wakes the next
    }

    std::atomic<uint32_t> m_state{kFree};
    std::mutex m_sleep;
    std::condition_variable m_wake;
};

#endif
