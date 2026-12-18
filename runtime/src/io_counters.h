// Guest file reads in flight, for the console's status screen (plat_xsdk.cpp), which reads them with no lock: when a
// boot stalls it shows whether a read was stuck on the drive.
#pragma once
#include <stdint.h>
#include <time.h>

#include <atomic>

namespace io_counters {
inline std::atomic<uint32_t> reads_in_flight{0};
inline std::atomic<uint32_t> read_started_ms{0};  // the latest read's start (now_ms)
inline std::atomic<uint32_t> reads_done{0};
inline std::atomic<uint64_t> read_bytes{0};

inline uint32_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

// one read, from start to end
struct Read {
    explicit Read() {
        read_started_ms.store(now_ms(), std::memory_order_relaxed);
        reads_in_flight.fetch_add(1, std::memory_order_relaxed);
    }
    ~Read() {
        reads_in_flight.fetch_sub(1, std::memory_order_relaxed);
        reads_done.fetch_add(1, std::memory_order_relaxed);
    }
};
}  // namespace io_counters
