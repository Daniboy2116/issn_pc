// SPDX-License-Identifier: GPL-2.0-or-later
// port: wait/wake on a 32-bit atomic. On Windows libc++'s std::atomic::wait/notify_one went
// through its generic contention table: the GPU command thread spent a quarter of its time
// blocked inside notify_one (ISSN_SAMPLE in inFAMOUS Second Son's combat). There they are
// WaitOnAddress/WakeByAddressSingle; elsewhere the standard ones (futex on Linux).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#ifndef _WIN32
#include <thread>
#endif

namespace IssnFutex {
#ifdef _WIN32
void Wait(std::atomic<std::uint32_t>& word, std::uint32_t old);
void WaitAddress(const volatile void* addr, std::uint32_t old, std::uint32_t timeout_ms);
void WakeOne(std::atomic<std::uint32_t>& word);
void WakeAll(std::atomic<std::uint32_t>& word);
void WakeAllAddress(void* addr);
void RaiseTimerResolution();
#else
inline void RaiseTimerResolution() {}
inline void Wait(std::atomic<std::uint32_t>& word, std::uint32_t old) {
    word.wait(old, std::memory_order_seq_cst);
}
inline void WaitAddress(const volatile void* addr, std::uint32_t old, std::uint32_t timeout_ms) {
    (void)addr;
    (void)old;
    (void)timeout_ms;
    std::this_thread::yield();
}
inline void WakeOne(std::atomic<std::uint32_t>& word) {
    word.notify_one();
}
inline void WakeAll(std::atomic<std::uint32_t>& word) {
    word.notify_all();
}
inline void WakeAllAddress(void* addr) {
    (void)addr;
}
#endif

// SHADPS4_ASC_LABEL_WAIT=1: set when guest 0x1695e0 is hooked; single waiter slot holding the
// guest label address being slept on (0 when no waiter is parked).
inline std::atomic<bool> g_asc_label_wait_enabled{false};
inline std::atomic<std::uint64_t> g_asc_label_wait_slot{0};

inline void WakeAscLabelWaiter(std::uint64_t written_addr, std::size_t size) {
    if (!g_asc_label_wait_enabled.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const std::uint64_t addr = g_asc_label_wait_slot.load(std::memory_order_relaxed);
    if (addr != 0 && size != 0 && written_addr < addr + sizeof(std::uint32_t) &&
        written_addr + size > addr) [[unlikely]] {
        WakeAllAddress(reinterpret_cast<void*>(addr));
    }
}
} // namespace IssnFutex
