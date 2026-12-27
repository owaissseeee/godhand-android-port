#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>

namespace ps2x
{
    // Condition variable wrapper that tracks sleeping waiters under the caller's mutex
    // so notify_one/notify_all skip bionic's futex syscall when no thread is blocked.
    // Set PS2X_CV_ALWAYS_NOTIFY=1 to force unconditional wakes for diagnostics.
    class TrackedCv
    {
    public:
        static bool alwaysNotify() noexcept
        {
            static const bool s_always = [] {
                const char *v = std::getenv("PS2X_CV_ALWAYS_NOTIFY");
                return v && v[0] == '1';
            }();
            return s_always;
        }

        template <typename Pred>
        void wait(std::unique_lock<std::mutex> &lock, Pred pred)
        {
            if (pred())
                return;
            WaiterGuard guard(m_waiters);
            m_cv.wait(lock, pred);
        }

        template <typename Rep, typename Period, typename Pred>
        bool wait_for(std::unique_lock<std::mutex> &lock, const std::chrono::duration<Rep, Period> &rel, Pred pred)
        {
            if (pred())
                return true;
            WaiterGuard guard(m_waiters);
            return m_cv.wait_for(lock, rel, pred);
        }

        template <typename Clock, typename Duration, typename Pred>
        bool wait_until(std::unique_lock<std::mutex> &lock, const std::chrono::time_point<Clock, Duration> &abs, Pred pred)
        {
            if (pred())
                return true;
            WaiterGuard guard(m_waiters);
            return m_cv.wait_until(lock, abs, pred);
        }

        void notify_one() noexcept
        {
            if (alwaysNotify() || m_waiters.load(std::memory_order_acquire) != 0u)
                m_cv.notify_one();
        }

        void notify_all() noexcept
        {
            if (alwaysNotify() || m_waiters.load(std::memory_order_acquire) != 0u)
                m_cv.notify_all();
        }

    private:
        struct WaiterGuard
        {
            std::atomic<uint32_t> &count;
            explicit WaiterGuard(std::atomic<uint32_t> &c) noexcept : count(c)
            {
                count.fetch_add(1u, std::memory_order_release);
            }
            ~WaiterGuard() noexcept
            {
                count.fetch_sub(1u, std::memory_order_release);
            }
        };

        std::condition_variable m_cv;
        std::atomic<uint32_t> m_waiters{0u};
    };
} // namespace ps2x

