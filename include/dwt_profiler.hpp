#pragma once

#include "stm32f401xe.h"
#include <atomic>
#include <cstdint>

class DwtProfiler {
public:
    static void init() noexcept {
        DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
        DWT->CYCCNT = 0U;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    }

    static inline uint32_t now() noexcept {
        return DWT->CYCCNT;
    }

    static inline void record_isr_cycles(uint32_t cycles) noexcept {
        last_cycles_.store(cycles, std::memory_order_relaxed);
        uint32_t prev_max = max_cycles_.load(std::memory_order_relaxed);
        if (cycles > prev_max) {
            max_cycles_.store(cycles, std::memory_order_relaxed);
        }
    }

    static uint32_t last_cycles() noexcept {
        return last_cycles_.load(std::memory_order_relaxed);
    }

    static uint32_t max_cycles() noexcept {
        return max_cycles_.load(std::memory_order_relaxed);
    }

private:
    static inline std::atomic<uint32_t> last_cycles_{0U};
    static inline std::atomic<uint32_t> max_cycles_{0U};
};