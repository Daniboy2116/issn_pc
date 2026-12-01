// SPDX-License-Identifier: GPL-2.0-or-later
#include "issn_futex.h"

#ifdef _WIN32
#include <windows.h>
#include <timeapi.h>
#undef near

namespace IssnFutex {
static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));

void Wait(std::atomic<std::uint32_t>& word, std::uint32_t old) {
    // Returns on a wake, or spuriously: callers re-check their condition.
    WaitOnAddress(reinterpret_cast<volatile void*>(&word), &old, sizeof(old), INFINITE);
}
void WaitAddress(const volatile void* addr, std::uint32_t old, std::uint32_t timeout_ms) {
    WaitOnAddress(const_cast<volatile void*>(addr), &old, sizeof(old), timeout_ms);
}
void WakeOne(std::atomic<std::uint32_t>& word) {
    WakeByAddressSingle(reinterpret_cast<void*>(&word));
}
void WakeAll(std::atomic<std::uint32_t>& word) {
    WakeByAddressAll(reinterpret_cast<void*>(&word));
}
void WakeAllAddress(void* addr) {
    WakeByAddressAll(addr);
}
void RaiseTimerResolution() {
    // A 1 ms WaitOnAddress timeout rounds up to the 15.6 ms default tick otherwise (missed wake).
    timeBeginPeriod(1);
}
} // namespace IssnFutex
#endif
