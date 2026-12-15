#pragma once

#include <stdint.h>

// A 64-bit value stored as two 32-bit atomic halves.
//
// 64-bit atomics compile to WebAssembly i64.atomic.* opcodes, which the V8 in
// Tizen 5.5 (Chromium 69) does not implement on 32-bit ARM: the renderer
// crashes while compiling the module. Each half here is accessed with 32-bit
// atomics only. A load may observe halves from two different stores, so every
// user must detect concurrent writers with its own sequence counter (seqlock)
// and retry or discard the value.
typedef struct _SPLIT_ATOMIC_U64 {
    uint32_t lo;
    uint32_t hi;
} SPLIT_ATOMIC_U64;

static inline void splitAtomicStoreU64(SPLIT_ATOMIC_U64* value, uint64_t newValue) {
    __atomic_store_n(&value->lo, (uint32_t)newValue, __ATOMIC_SEQ_CST);
    __atomic_store_n(&value->hi, (uint32_t)(newValue >> 32), __ATOMIC_SEQ_CST);
}

static inline uint64_t splitAtomicLoadU64(SPLIT_ATOMIC_U64* value) {
    uint32_t lo = __atomic_load_n(&value->lo, __ATOMIC_SEQ_CST);
    uint32_t hi = __atomic_load_n(&value->hi, __ATOMIC_SEQ_CST);
    return ((uint64_t)hi << 32) | lo;
}
