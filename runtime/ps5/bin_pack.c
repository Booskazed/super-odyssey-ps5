// PS5: the compiled shader libraries in one file (nvn/vulkan/exec.c, pipeline binaries), not a file each.
// A library is ~6 KB, and making its file - open, write, close, rename - took 10 to 16 ms here (14.42, 2026-12-29);
// the whole game has tens of thousands, which would have been minutes of that alone, and a folder that size is slow to
// look in.
//
// cache/pbin/pack.bin: a header - magic, the pack's id, the driver's key the libraries were made with - then records,
// each a head (magic, size, name, check) and its data, padded to 8 bytes. It is only added to; a name added again takes
// the earlier one's place. The index is in memory: read from pack.idx, which knows the file up to some length, and from
// the records after that. A record cut short - the console lost power - ends the file there, and the next one is written
// over it; one whose data doesn't match its check is as if it weren't there: compiled again, and added again.
// SPDX-License-Identifier: GPL-3.0-or-later
#include "bin_pack.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../platform.h"
#include "../rt.h"

#define PACK_PATH "cache/pbin/pack.bin"
#define INDEX_PATH "cache/pbin/pack.idx"
#define PACK_MAGIC 0x31304b4341504250ull   // "PBPACK01"
#define INDEX_MAGIC 0x3130584449504250ull  // "PBPIDX01"
#define REC_MAGIC 0x4342494cu              // "LIBC"
#define REC_MOST (16u << 20)
#define SLOT_BITS 18
#define SLOTS (1u << SLOT_BITS)            // (filled to three quarters at most: ~196,000 libraries)

typedef struct { uint64_t magic, id; uint32_t key_size, reserved; uint8_t key[40]; } PackHead;  // 64 bytes
typedef struct { uint32_t magic, size; uint64_t name, check; } PackRec;                         // 24 bytes
typedef struct { uint64_t name, off, check; uint32_t size, reserved; } PackSlot;                // (size 0: dropped)
typedef struct { uint64_t magic, id, covered, check; uint32_t count, reserved; } IndexHead;

static pthread_mutex_t slot_lock = PTHREAD_MUTEX_INITIALIZER;   // the index and the tail: held for a lookup only
static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;  // the file's end (taken before slot_lock)
static PackSlot *slots;
static unsigned used, kept;
static int pack_fd = -1;
static uint64_t pack_id, pack_end;  // (pack_end: what is in the file)
#define TAIL_MOST (1u << 20)
static uint8_t *tail;    // records that go to pack_end, not written yet
static size_t tail_n, tail_cap;

static uint64_t check_of(uint64_t name, const uint8_t *d, size_t n) {
    uint64_t h = name ^ 0xcbf29ce484222325ull ^ (uint64_t)n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, d + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ d[i]) * 0x100000001b3ull;
    return h;
}

static PackSlot *slot_of(uint64_t name) {  // (slot_lock) its slot or the free one for it; NULL: no room
    uint32_t s = (uint32_t)((name * 0x9E3779B97F4A7C15ull) >> (64 - SLOT_BITS));
    for (uint32_t i = 0; i < SLOTS; i++, s = (s + 1) & (SLOTS - 1))
        if (!slots[s].name || slots[s].name == name) return &slots[s];
    return NULL;
}
static bool slot_put(uint64_t name, uint64_t off, uint32_t size, uint64_t check) {  // (slot_lock; false: no room)
    PackSlot *s = name ? slot_of(name) : NULL;
    if (!s || (!s->name && used >= SLOTS / 4 * 3)) return false;
    if (!s->name) used++;
    if (!s->size) kept++;
    *s = (PackSlot){.name = name, .off = off, .check = check, .size = size};
    return true;
}

static void index_read(uint64_t file_size) {  // (opening) the records pack.idx knows; pack_end: how far that goes
    FILE *f = fopen(INDEX_PATH, "rb");
    if (!f) return;
    IndexHead h;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == INDEX_MAGIC && h.id == pack_id && h.covered <= file_size &&
        h.covered >= sizeof(PackHead) && h.count && h.count <= SLOTS) {
        PackSlot *all = malloc((size_t)h.count * sizeof *all);
        if (all && fread(all, sizeof *all, h.count, f) == h.count &&
            check_of(h.covered, (const uint8_t *)all, (size_t)h.count * sizeof *all) == h.check) {
            for (uint32_t i = 0; i < h.count; i++)
                if (all[i].size && all[i].off + all[i].size <= h.covered) slot_put(all[i].name, all[i].off, all[i].size, all[i].check);
            pack_end = h.covered;
        }
        free(all);
    }
    fclose(f);
}

static void records_read(uint64_t file_size) {  // (opening) the records from pack_end on
    const size_t cap = 4u << 20;
    uint8_t *buf = pack_end < file_size ? malloc(cap) : NULL;
    uint64_t base = 0, have = 0;
    PackRec r;
    while (buf && pack_end + sizeof r <= file_size) {
        if (pack_end < base || pack_end + sizeof r > base + have) {
            ssize_t n = pread(pack_fd, buf, cap, (off_t)pack_end);
            if (n < (ssize_t)sizeof r) break;
            base = pack_end;
            have = (uint64_t)n;
        }
        memcpy(&r, buf + (pack_end - base), sizeof r);
        if (r.magic != REC_MAGIC || !r.size || r.size > REC_MOST || pack_end + sizeof r + r.size > file_size) break;
        slot_put(r.name, pack_end + sizeof r, r.size, r.check);
        pack_end += sizeof r + (((uint64_t)r.size + 7) & ~7ull);
    }
    free(buf);
}

bool ps5_binpack_open(const void *key, uint32_t key_size, bool *empty) {
    *empty = false;
    PackHead want = {.magic = PACK_MAGIC, .key_size = key_size}, have;
    if (key_size > sizeof want.key) return false;
    memcpy(want.key, key, key_size);
    uint64_t t0 = plat_now_ns();
    unsigned late = 0;  // (found in the records, not in the index)
    pthread_mutex_lock(&write_lock);
    pthread_mutex_lock(&slot_lock);
    if (pack_fd < 0 && (slots = calloc(SLOTS, sizeof *slots)) != NULL) {
        int fd = open(PACK_PATH, O_RDWR | O_CREAT, 0644);
        struct stat st;
        uint64_t size = fd >= 0 && stat(PACK_PATH, &st) == 0 ? (uint64_t)st.st_size : 0;
        bool whole = fd >= 0 && size >= sizeof have && pread(fd, &have, sizeof have, 0) == (ssize_t)sizeof have;
        want.id = whole ? have.id : 0;
        if (whole && !memcmp(&want, &have, sizeof want)) {
            pack_fd = fd;
            pack_id = have.id;
            pack_end = sizeof have;
            index_read(size);
            unsigned indexed = kept;
            records_read(size);
            late = kept - indexed;
            LOG("[pbin] pack: %u saved libraries (%u after its index), %.0f MB, read in %.0f ms\n", kept, late,
                size / 1048576.0, (plat_now_ns() - t0) / 1e6);
        } else if (fd >= 0) {  // (none yet, or another driver's: from the start)
            bool other = whole && have.magic == PACK_MAGIC;
            *empty = true;
            close(fd);
            remove(INDEX_PATH);
            remove(PACK_PATH);
            fd = open(PACK_PATH, O_RDWR | O_CREAT, 0644);
            want.id = plat_now_ns() | 1;
            if (fd >= 0 && pwrite(fd, &want, sizeof want, 0) == (ssize_t)sizeof want) {
                pack_fd = fd;
                pack_id = want.id;
                pack_end = sizeof want;
            } else if (fd >= 0) close(fd);
            LOG("[pbin] pack: %s%s\n", other ? "made by another driver, " : "", pack_fd >= 0 ? "started" : "can't be written");
        }
    }
    bool ok = pack_fd >= 0;
    pthread_mutex_unlock(&slot_lock);
    pthread_mutex_unlock(&write_lock);
    if (late > 1000) ps5_binpack_index_save();  // (the records themselves are read at every start until then)
    return ok;
}

// its slot; *waiting (NULL: not wanted): its data, when it isn't in the file yet
static bool slot_get(uint64_t name, PackSlot *out, uint8_t **waiting) {
    bool ok = false;
    pthread_mutex_lock(&slot_lock);
    if (pack_fd >= 0 && name) {
        const PackSlot *s = slot_of(name);
        if (s && s->name && s->size) *out = *s, ok = true;
        if (ok && waiting && s->off >= pack_end && s->off - pack_end + s->size <= tail_n && (*waiting = malloc(s->size)))
            memcpy(*waiting, tail + (s->off - pack_end), s->size);
    }
    pthread_mutex_unlock(&slot_lock);
    return ok;
}
bool ps5_binpack_has(uint64_t name) { PackSlot s; return slot_get(name, &s, NULL); }

uint8_t *ps5_binpack_get(uint64_t name, size_t *size) {
    PackSlot s;
    uint8_t *d = NULL;
    if (!slot_get(name, &s, &d)) return NULL;
    bool have = d != NULL;
    if (!have) d = malloc(s.size);
    if (d && (have || pread(pack_fd, d, s.size, (off_t)s.off) == (ssize_t)s.size) && check_of(name, d, s.size) == s.check) {
        *size = s.size;
        return d;
    }
    free(d);
    static _Atomic int said;
    if (atomic_fetch_add(&said, 1) < 8) LOG("[pbin] pack: %016llx can't be read, made again\n", (unsigned long long)name);
    ps5_binpack_drop(name);
    return NULL;
}

// (write_lock) the tail into the file. A library is found in the tail until it is in the file whole; what can't be
// written stays there (a full disk: tried again with the next one)
static void tail_write(void) {
    if (!tail_n || pack_fd < 0 || pwrite(pack_fd, tail, tail_n, (off_t)pack_end) != (ssize_t)tail_n) return;
    pthread_mutex_lock(&slot_lock);
    pack_end += tail_n;
    tail_n = 0;
    pthread_mutex_unlock(&slot_lock);
}
void ps5_binpack_flush(void) {
    pthread_mutex_lock(&write_lock);
    tail_write();
    pthread_mutex_unlock(&write_lock);
}

bool ps5_binpack_put(uint64_t name, const void *data, size_t size, bool later) {
    if (!name || !size || size > REC_MOST) return false;
    size_t total = sizeof(PackRec) + ((size + 7) & ~(size_t)7);
    PackRec r = {.magic = REC_MAGIC, .size = (uint32_t)size, .name = name, .check = check_of(name, data, size)};
    pthread_mutex_lock(&write_lock);
    if (tail_n + total > 16u * TAIL_MOST) tail_write();
    pthread_mutex_lock(&slot_lock);
    bool ok = pack_fd >= 0 && tail_n + total <= 16u * TAIL_MOST + REC_MOST;
    if (ok && tail_n + total > tail_cap) {
        size_t cap = tail_n + total > TAIL_MOST ? tail_n + total : TAIL_MOST + (TAIL_MOST >> 2);
        uint8_t *more = realloc(tail, cap);
        if ((ok = more != NULL)) tail = more, tail_cap = cap;
    }
    if (ok) {
        uint8_t *b = tail + tail_n;
        memcpy(b, &r, sizeof r);
        memcpy(b + sizeof r, data, size);
        memset(b + sizeof r + size, 0, total - sizeof r - size);
        if ((ok = slot_put(name, pack_end + tail_n + sizeof r, r.size, r.check))) tail_n += total;
    }
    pthread_mutex_unlock(&slot_lock);
    if (!later || tail_n >= TAIL_MOST) tail_write();
    pthread_mutex_unlock(&write_lock);
    return ok;
}

void ps5_binpack_drop(uint64_t name) {
    pthread_mutex_lock(&slot_lock);
    PackSlot *s = pack_fd >= 0 && name ? slot_of(name) : NULL;
    if (s && s->name && s->size) s->size = 0, kept--;
    pthread_mutex_unlock(&slot_lock);
}

unsigned ps5_binpack_count(void) {
    pthread_mutex_lock(&slot_lock);
    unsigned n = kept;
    pthread_mutex_unlock(&slot_lock);
    return n;
}

void ps5_binpack_index_save(void) {
    uint64_t t0 = plat_now_ns();
    pthread_mutex_lock(&write_lock);  // (no record written meanwhile: the index is of the file as it is now)
    tail_write();
    pthread_mutex_lock(&slot_lock);
    IndexHead h = {.magic = INDEX_MAGIC, .id = pack_id, .covered = pack_end};
    PackSlot *all = pack_fd >= 0 && kept ? malloc((size_t)kept * sizeof *all) : NULL;
    for (uint32_t i = 0; all && i < SLOTS && h.count < kept; i++)
        if (slots[i].name && slots[i].size && slots[i].off + slots[i].size <= pack_end) all[h.count++] = slots[i];
    pthread_mutex_unlock(&slot_lock);
    pthread_mutex_unlock(&write_lock);
    if (!all) return;
    size_t bytes = (size_t)h.count * sizeof *all;
    h.check = check_of(h.covered, (const uint8_t *)all, bytes);
    FILE *f = fopen(INDEX_PATH ".tmp", "wb");
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(all, 1, bytes, f) == bytes;
    if (f) ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(INDEX_PATH ".tmp", INDEX_PATH) == 0;
    if (!ok) remove(INDEX_PATH ".tmp");
    free(all);
    LOG("[pbin] pack: %u libraries, %.0f MB, its index %s in %.0f ms\n", h.count, h.covered / 1048576.0,
        ok ? "saved" : "not saved", (plat_now_ns() - t0) / 1e6);
}
