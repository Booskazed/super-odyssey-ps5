// PS5: the compiled shader libraries in one file, cache/pbin/pack.bin (bin_pack.c; nvn/vulkan/exec.c, pipeline binaries)
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// key: what the driver these libraries are made with calls itself. *empty: it starts anew - there was none, or another
// driver's. false: no file could be opened (nothing is kept then)
bool ps5_binpack_open(const void *key, uint32_t key_size, bool *empty);
bool ps5_binpack_has(uint64_t name);
uint8_t *ps5_binpack_get(uint64_t name, size_t *size);  // (malloc'd; NULL: not in it, or damaged)
// (any thread; an earlier one of that name is replaced. later: it may wait in memory for the next ones - up to 1 MB -
// or ps5_binpack_flush: many small ones are one write)
bool ps5_binpack_put(uint64_t name, const void *data, size_t size, bool later);
void ps5_binpack_flush(void);
void ps5_binpack_drop(uint64_t name);
unsigned ps5_binpack_count(void);
void ps5_binpack_index_save(void);

#ifdef __cplusplus
}
#endif
