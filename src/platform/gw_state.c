/*
 * gw_state — Retro-Go save states for Cave Story (phase 2).
 *
 * A state is a copy of all the memory the game owns, taken while the game
 * loop is between two things (the firmware's menu only opens from there):
 *
 *   data, bss        the core's variables (the SDK bridge's and this file's
 *                    are kept out by the linker script: they belong to the
 *                    session, not to the game)
 *   RAM_EMU bump     from where the pool started to where it is now
 *   bonus bump       the LUT8 bonus pool, the part handed out
 *   core heap        both regions (nx_heap), whole
 *   DTCM bump        from the mark after dtc_init() to where it is now
 *
 * Loading puts it all back at the same addresses, so a state only fits the
 * program and the session layout that made it. The header says what those
 * were and a state is refused unless every one matches: this build's code,
 * the firmware build (its ABI table: the game keeps pointers to firmware
 * functions and strings), the pack in flash (address, size, contents) and
 * where each region starts. A refused state changes nothing.
 *
 * Nothing of the firmware is written: only the core's image, the bump pools
 * the core was given, and the block of the firmware heap that this session
 * asked for as its second heap region. The firmware's bump pointers are only
 * ever moved forward, by allocating, never set.
 *
 * What a state cannot hold is memory in the firmware's heap. So a state is
 * not taken while any block the game got from there is alive (nx_heap counts
 * them; normally none).
 */
#include "gw_state.h"

#include <stdio.h>
#include <string.h>

#include "gw_firmware_abi.h"
#include "gw_malloc.h"
#include "common.h"
#include "odroid_system.h"
#include "gw_mem.h"
#include "nx_heap.h"
#include "gw_core_bridge.h"

extern uint8_t __RAM_EMU_START__[], __RAM_EMU_END__[], __CORE_INIT_ARRAY_END__[];
extern uint8_t __NX_SAVE_DATA_START__[], __NX_SAVE_DATA_END__[];
extern uint8_t __NX_SAVE_BSS_START__[], __NX_SAVE_BSS_END__[];
extern uint8_t __CORE_ITCM_CODE_END__[];

#define NX_STATE_MAGIC   0x5453584Eu       /* "NXST" */
#define NX_STATE_VERSION 2u
#define ST_SPANS 7
#define ST_IO_SIZE 4096u

typedef struct {
    uint32_t magic, version, header_size;
    uint32_t build_id;              /* this program's code */
    uint32_t abi_id;                /* the firmware build */
    uint32_t pack_base, pack_size, pack_id;
    uint32_t ram_base, ram_top;
    uint32_t bonus_base, bonus_top;
    uint32_t heap1, heap1_size, heap2, heap2_size;
    uint32_t dtc_base, dtc_top;
    uint32_t data_len, bss_len;
    uint32_t ticks;                 /* SDL_GetTicks() when saved */
    uint32_t payload;               /* bytes after the header */
    uint32_t checksum;              /* FNV-1a of the payload */
} nx_state_header_t;

/* Everything here is this session's (section kept out of the states). */
#define NOSAVE __attribute__((section(".bss.nx_nosave")))
static struct {
    const char *off;                /* why states are off, or NULL */
    uint32_t build_id, abi_id;
    uint32_t pack_base, pack_size, pack_id;
    uint32_t ram_base;
    uint32_t dtc_base, dtc_free0, dtc_limit;
    int in_loop;
    int boot_slot;                  /* -1: nothing to resume */
    int loaded;
    uint32_t loaded_ticks;
    int ready;
} g NOSAVE;
static uint8_t g_io[ST_IO_SIZE] NOSAVE __attribute__((aligned(8)));

extern uint32_t SDL_GetTicks(void);

static uint32_t fnv(uint32_t h, const uint8_t *p, uint32_t n)
{
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

static uint32_t fnv_region(uint32_t h, const uint8_t *p, uint32_t n)
{
    while (n) {
        uint32_t k = n > 4096u ? 4096u : n;
        h = fnv(h, p, k);
        p += k;
        n -= k;
        wdog_refresh();
    }
    return h;
}

static uint32_t ram_top_now(void)
{
    return (uint32_t)(uintptr_t)__RAM_EMU_END__ - (uint32_t)ram_get_free_size();
}

static uint32_t dtc_top_now(void)
{
    return g.dtc_base + 8u + (g.dtc_free0 - (uint32_t)dtc_get_free_size());
}

/* Before any other constructor: where the RAM_EMU bump pool starts in this session. */
__attribute__((constructor(101))) static void gw_state_begin(void)
{
    g.ram_base = ram_top_now();
    g.boot_slot = -1;
}

void gw_state_mark_dtc(void)
{
    uint8_t *mark = (uint8_t *)dtc_malloc(8);
    g.dtc_base = (uint32_t)(uintptr_t)mark;
    g.dtc_free0 = (uint32_t)dtc_get_free_size();
    g.dtc_limit = g.dtc_base + 8u + g.dtc_free0;
    if (!mark)
        gw_state_disable("no DTCM mark");
}

void gw_state_set_pack(const uint8_t *base, uint32_t size)
{
    uint32_t h = 2166136261u;
    uint32_t n = size > 8192u ? 8192u : size;
    h = fnv_region(h, base, n);
    if (size > n)
        h = fnv_region(h, base + size - n, n);
    g.pack_base = (uint32_t)(uintptr_t)base;
    g.pack_size = size;
    g.pack_id = h;
}

void gw_state_set_boot(int load_state, int slot)
{
    g.boot_slot = load_state ? slot : -1;
}

void gw_state_disable(const char *why)
{
    if (!g.off)
        g.off = why;
    printf("NXEngine: save states off (%s)\n", why);
}

/* Once, the first time a state is asked for: what identifies this program and firmware. */
static void st_ready(void)
{
    if (g.ready)
        return;
    g.ready = 1;
    uint32_t h = 2166136261u;
    h = fnv_region(h, __RAM_EMU_START__, (uint32_t)(__CORE_INIT_ARRAY_END__ - __RAM_EMU_START__));
    h = fnv_region(h, (const uint8_t *)0x100, (uint32_t)(uintptr_t)__CORE_ITCM_CODE_END__ - 0x100u);
    g.build_id = h;
    const gw_firmware_abi_t *abi = gw_firmware_abi();
    g.abi_id = fnv_region(2166136261u, (const uint8_t *)abi, abi->size);
    if (!g.pack_base)
        gw_state_disable("no pack");
    if (!g.dtc_base)
        gw_state_disable("no DTCM mark");
}

const char *gw_state_off_reason(void)
{
    st_ready();
    if (g.off)
        return g.off;
    if (nx_heap_fw_live() != 0)
        return "game memory in the firmware heap";
    return NULL;
}

void gw_state_in_loop(int on) { g.in_loop = on; }
int gw_state_loop(void) { return g.in_loop; }

static void st_header(nx_state_header_t *h)
{
    gw_mem_regions_t r;
    gw_mem_regions(&r);
    memset(h, 0, sizeof *h);
    h->magic = NX_STATE_MAGIC;
    h->version = NX_STATE_VERSION;
    h->header_size = sizeof *h;
    h->build_id = g.build_id;
    h->abi_id = g.abi_id;
    h->pack_base = g.pack_base;
    h->pack_size = g.pack_size;
    h->pack_id = g.pack_id;
    h->ram_base = g.ram_base;
    h->ram_top = ram_top_now();
    h->bonus_base = (uint32_t)(uintptr_t)r.bonus_base;
    h->bonus_top = (uint32_t)(uintptr_t)r.bonus_top;
    h->heap1 = (uint32_t)(uintptr_t)r.heap1;
    h->heap1_size = (uint32_t)r.heap1_size;
    h->heap2 = (uint32_t)(uintptr_t)r.heap2;
    h->heap2_size = (uint32_t)r.heap2_size;
    h->dtc_base = g.dtc_base;
    h->dtc_top = dtc_top_now();
    h->data_len = (uint32_t)(__NX_SAVE_DATA_END__ - __NX_SAVE_DATA_START__);
    h->bss_len = (uint32_t)(__NX_SAVE_BSS_END__ - __NX_SAVE_BSS_START__);
    h->ticks = SDL_GetTicks();
}

/* The spans of a state, in file order. */
static uint32_t st_spans(const nx_state_header_t *h, uint8_t *at[ST_SPANS], uint32_t len[ST_SPANS])
{
    at[0] = __NX_SAVE_DATA_START__;                  len[0] = h->data_len;
    at[1] = __NX_SAVE_BSS_START__;                   len[1] = h->bss_len;
    at[2] = (uint8_t *)(uintptr_t)h->ram_base;       len[2] = h->ram_top - h->ram_base;
    at[3] = (uint8_t *)(uintptr_t)h->bonus_base;     len[3] = h->bonus_top - h->bonus_base;
    at[4] = (uint8_t *)(uintptr_t)h->heap1;          len[4] = h->heap1_size;
    at[5] = (uint8_t *)(uintptr_t)h->heap2;          len[5] = h->heap2_size;
    at[6] = (uint8_t *)(uintptr_t)h->dtc_base;       len[6] = h->dtc_top - h->dtc_base;
    uint32_t total = 0;
    for (int i = 0; i < ST_SPANS; i++)
        total += len[i];
    return total;
}

/* Files: the firmware's own calls, not the game's wrapped stdio (gw_pack). */
#define F (gw_firmware_abi())

/* Test builds (make MEMLOG=1): what happened to each attempt, in /data/homebrew/cavestory_state.txt */
static void st_log(const char *what, const char *path, const char *result, const nx_state_header_t *h)
{
#ifndef NX_MEMLOG       /* (test builds only: make MEMLOG=1) */
    (void)what; (void)path; (void)result; (void)h;
    return;
#endif
    static int n NOSAVE;
    FILE *f = F->fopen("/data/homebrew/cavestory_state.txt", n++ ? "a" : "w");
    if (!f)
        return;
    char line[256];
    int k = snprintf(line, sizeof line, "%d %s: %s\n  path %s\n  in loop %d, off '%s', firmware blocks %d\n",
                     n, what, result, path ? path : "(null)", g.in_loop, g.off ? g.off : "",
                     nx_heap_fw_live());
    F->fwrite(line, 1, (size_t)k, f);
    if (h) {
        k = snprintf(line, sizeof line,
                     "  build %08x fw %08x pack %08x+%u id %08x\n", (unsigned)h->build_id, (unsigned)h->abi_id,
                     (unsigned)h->pack_base, (unsigned)h->pack_size, (unsigned)h->pack_id);
        F->fwrite(line, 1, (size_t)k, f);
        k = snprintf(line, sizeof line,
                     "  data %u bss %u ram %08x..%08x bonus %08x..%08x dtc %08x..%08x heaps %08x+%u %08x+%u payload %u\n",
                     (unsigned)h->data_len, (unsigned)h->bss_len, (unsigned)h->ram_base, (unsigned)h->ram_top,
                     (unsigned)h->bonus_base, (unsigned)h->bonus_top, (unsigned)h->dtc_base, (unsigned)h->dtc_top,
                     (unsigned)h->heap1, (unsigned)h->heap1_size, (unsigned)h->heap2, (unsigned)h->heap2_size,
                     (unsigned)h->payload);
        F->fwrite(line, 1, (size_t)k, f);
    }
    F->fclose(f);
}

bool gw_state_save(const char *path)
{
    if (!g.in_loop || gw_state_off_reason()) {
        st_log("save", path, !g.in_loop ? "refused: not in the game loop" : gw_state_off_reason(), NULL);
        return false;
    }
    nx_state_header_t h;
    st_header(&h);
    uint8_t *at[ST_SPANS];
    uint32_t len[ST_SPANS];
    h.payload = st_spans(&h, at, len);

    FILE *f = F->fopen(path, "wb");
    if (!f) {
        st_log("save", path, "could not create the file", &h);
        return false;
    }
    bool ok = F->fwrite(&h, 1, sizeof h, f) == sizeof h;
    const char *step = ok ? NULL : "header not written";
    uint32_t written = 0;
    uint32_t sum = 2166136261u;
    for (int i = 0; ok && i < ST_SPANS; i++) {
        for (uint32_t done = 0; ok && done < len[i]; ) {
            uint32_t n = len[i] - done;
            if (n > ST_IO_SIZE)
                n = ST_IO_SIZE;
            memcpy(g_io, at[i] + done, n);
            sum = fnv(sum, g_io, n);
            ok = F->fwrite(g_io, 1, n, f) == n;
            if (ok)
                written += n;
            else if (!step)
                step = "write failed (card full?)";
            done += n;
            wdog_refresh();
        }
    }
    h.checksum = sum;
    if (ok && F->fseek(f, 0, SEEK_SET) != 0) { ok = false; step = "seek failed"; }
    if (ok && F->fwrite(&h, 1, sizeof h, f) != sizeof h) { ok = false; step = "header not rewritten"; }
    if (F->fclose(f) != 0 && ok) { ok = false; step = "close failed"; }
    h.ticks = written;                   /* (log only: bytes that went out) */
    st_log("save", path, ok ? "ok" : step, &h);
    if (!ok)
        F->remove(path);                 /* (a state cut short is no state) */
    printf("NXEngine: state %s, %u bytes%s\n", path, (unsigned)(sizeof h + h.payload), ok ? "" : " (failed)");
    return ok;
}

bool gw_state_load(const char *path)
{
    if (!g.in_loop || gw_state_off_reason()) {
        st_log("load", path, !g.in_loop ? "refused: not in the game loop" : gw_state_off_reason(), NULL);
        return false;
    }
    FILE *f = F->fopen(path, "rb");
    if (!f) {
        st_log("load", path, "no such file", NULL);
        return false;
    }
    nx_state_header_t h, now;
    st_header(&now);
    gw_mem_regions_t r;
    gw_mem_regions(&r);
    bool ok = F->fread(&h, 1, sizeof h, f) == sizeof h
        && h.magic == NX_STATE_MAGIC && h.version == NX_STATE_VERSION && h.header_size == sizeof h
        && h.build_id == now.build_id && h.abi_id == now.abi_id
        && h.pack_base == now.pack_base && h.pack_size == now.pack_size && h.pack_id == now.pack_id
        && h.ram_base == now.ram_base && h.bonus_base == now.bonus_base
        && h.heap1 == now.heap1 && h.heap1_size == now.heap1_size
        && h.heap2 == now.heap2 && h.heap2_size == now.heap2_size
        && h.dtc_base == now.dtc_base
        && h.data_len == now.data_len && h.bss_len == now.bss_len
        && h.ram_top >= h.ram_base && h.ram_top <= (uint32_t)(uintptr_t)__RAM_EMU_END__
        && h.bonus_top >= h.bonus_base && h.bonus_top <= (uint32_t)(uintptr_t)r.bonus_limit
        && h.dtc_top >= h.dtc_base + 8u && h.dtc_top <= g.dtc_limit;
    uint8_t *at[ST_SPANS];
    uint32_t len[ST_SPANS];
    uint32_t total = ok ? st_spans(&h, at, len) : 0;
    ok = ok && total == h.payload;
    if (ok) {
        /* First pass: the whole file is read and checked before a byte of the game changes. */
        uint32_t sum = 2166136261u;
        for (uint32_t done = 0; ok && done < total; ) {
            uint32_t n = total - done;
            if (n > ST_IO_SIZE)
                n = ST_IO_SIZE;
            ok = F->fread(g_io, 1, n, f) == n;
            sum = fnv(sum, g_io, n);
            done += n;
            wdog_refresh();
        }
        ok = ok && sum == h.checksum && F->fseek(f, (long)sizeof h, SEEK_SET) == 0;
    }
    if (ok) {
        /* The state may reach further up the firmware's two bump pools than this session
         * has: ask for that much more (the pools only ever move forward). The other way
         * round needs nothing: what this session allocated past the state's top is simply
         * no longer referred to. */
        if (h.ram_top > now.ram_top) {
            void *p = ram_malloc(h.ram_top - now.ram_top);
            ok = p && (uint32_t)(uintptr_t)p == now.ram_top && ram_top_now() == h.ram_top;
        }
        if (ok && h.dtc_top > now.dtc_top) {
            void *p = dtc_malloc(h.dtc_top - now.dtc_top);
            ok = p && (uint32_t)(uintptr_t)p == now.dtc_top && dtc_top_now() == h.dtc_top;
        }
    }
    if (!ok) {
        F->fclose(f);
        st_log("load", path, "refused: other version, firmware, pack or layout, or damaged", &h);
        st_log("load (this session)", path, "for comparison", &now);
        printf("NXEngine: state %s not loaded (other version, firmware, pack or layout, or damaged)\n", path);
        return false;
    }
    /* Second pass: into place. From here on a read error leaves the game half restored,
     * so it cannot go on: back to Retro-Go. */
    for (int i = 0; ok && i < ST_SPANS; i++) {
        for (uint32_t done = 0; ok && done < len[i]; ) {
            uint32_t n = len[i] - done;
            if (n > ST_IO_SIZE)
                n = ST_IO_SIZE;
            ok = F->fread(g_io, 1, n, f) == n;
            if (ok)
                memcpy(at[i] + done, g_io, n);
            done += n;
            wdog_refresh();
        }
    }
    F->fclose(f);
    if (!ok) {
        printf("NXEngine: state %s: read error while restoring\n", path);
        odroid_system_switch_app(0);
        return false;
    }
    g.loaded = 1;
    g.loaded_ticks = h.ticks;
    st_log("load", path, "ok", &h);
    return true;
}

int gw_state_take_boot_slot(void)
{
    if (g.boot_slot < 0 || !g.in_loop)
        return -1;
    int s = g.boot_slot;
    g.boot_slot = -1;
    return s;
}

bool gw_state_take_loaded(uint32_t *ticks)
{
    if (!g.loaded)
        return false;
    g.loaded = 0;
    *ticks = g.loaded_ticks;
    return true;
}
