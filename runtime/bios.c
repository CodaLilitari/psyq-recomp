/* psyq-recomp runtime: the BIOS, answered natively.
 *
 * Programs call the BIOS through its three function tables: jump to 0xA0, 0xB0 or 0xC0 with the
 * function number in t1 (psx-spx, "BIOS Function Summary"). There is no BIOS image here; each
 * function a game uses is written from psx-spx's description, and every call is traced with its
 * arguments and result. A function not written yet stops the run and says which one it was.
 *
 * Kernel state (events, the heap, interrupt chains) is kept natively. Nothing is delivered from
 * devices yet: there are no device models, so no interrupts and no events from hardware.
 */
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

/* ---- names, for the trace ------------------------------------------------------------------- */
typedef struct bios_name { char table; uint8_t number; const char *name; } bios_name;

static const bios_name names[] = {
    {'A', 0x00, "FileOpen"}, {'A', 0x01, "FileSeek"}, {'A', 0x02, "FileRead"}, {'A', 0x03, "FileWrite"},
    {'A', 0x04, "FileClose"}, {'A', 0x06, "exit"}, {'A', 0x0E, "abs"}, {'A', 0x10, "atoi"},
    {'A', 0x13, "SaveState"}, {'A', 0x14, "RestoreState"}, {'A', 0x15, "strcat"}, {'A', 0x16, "strncat"},
    {'A', 0x17, "strcmp"}, {'A', 0x18, "strncmp"}, {'A', 0x19, "strcpy"}, {'A', 0x1A, "strncpy"},
    {'A', 0x1B, "strlen"}, {'A', 0x1C, "index"}, {'A', 0x1D, "rindex"}, {'A', 0x1E, "strchr"},
    {'A', 0x1F, "strrchr"}, {'A', 0x24, "strstr"}, {'A', 0x25, "toupper"}, {'A', 0x26, "tolower"},
    {'A', 0x27, "bcopy"}, {'A', 0x28, "bzero"}, {'A', 0x29, "bcmp"}, {'A', 0x2A, "memcpy"}, {'A', 0x2B, "memset"},
    {'A', 0x2C, "memmove"}, {'A', 0x2D, "memcmp"}, {'A', 0x2E, "memchr"}, {'A', 0x2F, "rand"}, {'A', 0x30, "srand"},
    {'A', 0x31, "qsort"}, {'A', 0x33, "malloc"}, {'A', 0x34, "free"}, {'A', 0x37, "calloc"}, {'A', 0x38, "realloc"},
    {'A', 0x39, "InitHeap"}, {'A', 0x3A, "SystemErrorExit"}, {'A', 0x3C, "std_out_putchar"},
    {'A', 0x3E, "std_out_puts"}, {'A', 0x3F, "printf"}, {'A', 0x41, "LoadExeHeader"}, {'A', 0x42, "LoadExeFile"},
    {'A', 0x43, "DoExecute"}, {'A', 0x44, "FlushCache"}, {'A', 0x46, "GPU_dw"}, {'A', 0x47, "gpu_send_dma"},
    {'A', 0x48, "SendGP1Command"}, {'A', 0x49, "GPU_cw"}, {'A', 0x4A, "GPU_cwp"}, {'A', 0x4D, "GetGPUStatus"},
    {'A', 0x4E, "gpu_sync"}, {'A', 0x51, "LoadAndExecute"}, {'A', 0x70, "_bu_init"}, {'A', 0x71, "CdInit"},
    {'A', 0x72, "CdRemove"}, {'A', 0xA0, "WarmBoot"}, {'A', 0xA1, "SystemErrorBootOrDiskFailure"},
    {'A', 0xAB, "_card_info"}, {'A', 0xAC, "_card_load"},
    {'B', 0x00, "alloc_kernel_memory"}, {'B', 0x01, "free_kernel_memory"}, {'B', 0x02, "init_timer"},
    {'B', 0x03, "get_timer"}, {'B', 0x04, "enable_timer_irq"}, {'B', 0x05, "disable_timer_irq"},
    {'B', 0x06, "restart_timer"}, {'B', 0x07, "DeliverEvent"}, {'B', 0x08, "OpenEvent"}, {'B', 0x09, "CloseEvent"},
    {'B', 0x0A, "WaitEvent"}, {'B', 0x0B, "TestEvent"}, {'B', 0x0C, "EnableEvent"}, {'B', 0x0D, "DisableEvent"},
    {'B', 0x0E, "OpenThread"}, {'B', 0x0F, "CloseThread"}, {'B', 0x10, "ChangeThread"},
    {'B', 0x12, "InitPad"}, {'B', 0x13, "StartPad"}, {'B', 0x14, "StopPad"},
    {'B', 0x15, "OutdatedPadInitAndStart"}, {'B', 0x16, "OutdatedPadGetButtons"},
    {'B', 0x17, "ReturnFromException"}, {'B', 0x18, "SetDefaultExitFromException"},
    {'B', 0x19, "SetCustomExitFromException"}, {'B', 0x20, "UnDeliverEvent"},
    {'B', 0x32, "FileOpen"}, {'B', 0x33, "FileSeek"}, {'B', 0x34, "FileRead"}, {'B', 0x35, "FileWrite"},
    {'B', 0x36, "FileClose"}, {'B', 0x3D, "std_out_putchar"}, {'B', 0x3F, "std_out_puts"},
    {'B', 0x40, "chdir"}, {'B', 0x41, "FormatDevice"}, {'B', 0x42, "firstfile"}, {'B', 0x43, "nextfile"},
    {'B', 0x44, "FileRename"}, {'B', 0x45, "FileDelete"}, {'B', 0x47, "AddDevice"},
    {'B', 0x4A, "InitCard"}, {'B', 0x4B, "StartCard"}, {'B', 0x4C, "StopCard"},
    {'B', 0x4E, "write_card_sector"}, {'B', 0x4F, "read_card_sector"}, {'B', 0x50, "allow_new_card"},
    {'B', 0x54, "GetLastError"}, {'B', 0x56, "GetC0Table"}, {'B', 0x57, "GetB0Table"},
    {'B', 0x5B, "ChangeClearPad"},
    {'C', 0x00, "EnqueueTimerAndVblankIrqs"}, {'C', 0x01, "EnqueueSyscallHandler"}, {'C', 0x02, "SysEnqIntRP"},
    {'C', 0x03, "SysDeqIntRP"}, {'C', 0x07, "InstallExceptionHandlers"}, {'C', 0x08, "SysInitMemory"},
    {'C', 0x0A, "ChangeClearRCnt"},
};

static const char *bios_function_name(char table, uint32_t number) {
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].table == table && names[i].number == number) return names[i].name;
    return "?";
}

/* ---- call counts --------------------------------------------------------------------------- */
static uint64_t call_counts[3][256];

void psx_bios_report(FILE *out) {
    fprintf(out, "BIOS calls:\n");
    for (int t = 0; t < 3; t++)
        for (int n = 0; n < 256; n++)
            if (call_counts[t][n])
                fprintf(out, "  %c(%02X) %-28s %llu\n", "ABC"[t], n, bios_function_name("ABC"[t], (uint32_t)n),
                        (unsigned long long)call_counts[t][n]);
}

/* ---- arguments ------------------------------------------------------------------------------- */
static uint32_t arg(psx_cpu *c, int index) {
    if (index < 4) return c->r[4 + index];
    uint32_t v;
    psx_guest_read(c->r[29] + 4u * (uint32_t)index, &v, 4);
    return v;
}

static void write32(uint32_t address, uint32_t v) { psx_guest_write(address, &v, 4); }
static uint8_t read8(uint32_t address) { uint8_t v; psx_guest_read(address, &v, 1); return v; }
static void write8(uint32_t address, uint8_t v) { psx_guest_write(address, &v, 1); }

/* ---- program output -------------------------------------------------------------------------- */
static char output_line[1024];
static size_t output_used;

static void output_char(uint32_t pc, char ch) {
    if (ch == '\n' || output_used + 1 >= sizeof output_line) {
        output_line[output_used] = 0;
        printf("[game] %s\n", output_line);
        psx_trace_event(pc, "  output: %s", output_line);
        output_used = 0;
        if (ch == '\n') return;
    }
    output_line[output_used++] = ch;
}

static void output_string(uint32_t pc, const char *s) { while (*s) output_char(pc, *s++); }

/* printf with arguments read the way the MIPS ABI passes them: a1..a3, then the stack. */
static int guest_printf(psx_cpu *c, uint32_t pc, int first_arg) {
    char format[1024];
    psx_guest_string(arg(c, first_arg - 1), format, sizeof format);
    int next = first_arg, written = 0;
    for (const char *p = format; *p; p++) {
        if (*p != '%') { output_char(pc, *p); written++; continue; }
        char spec[32];
        size_t n = 0;
        spec[n++] = '%';
        p++;
        while (*p && strchr("-+ #0", *p) && n < 20) spec[n++] = *p++;
        if (*p == '*') { n += (size_t)snprintf(spec + n, sizeof spec - n, "%d", (int32_t)arg(c, next++)); p++; }
        while (*p >= '0' && *p <= '9' && n < 24) spec[n++] = *p++;
        if (*p == '.') {
            spec[n++] = *p++;
            if (*p == '*') { n += (size_t)snprintf(spec + n, sizeof spec - n, "%d", (int32_t)arg(c, next++)); p++; }
            while (*p >= '0' && *p <= '9' && n < 28) spec[n++] = *p++;
        }
        while (*p == 'l' || *p == 'h') p++;
        char conv = *p;
        if (!conv) break;
        char text[512];
        text[0] = 0;
        spec[n++] = conv == 'p' ? 'x' : conv;
        spec[n] = 0;
        switch (conv) {
        case 'd': case 'i': snprintf(text, sizeof text, spec, (int)(int32_t)arg(c, next++)); break;
        case 'u': case 'x': case 'X': case 'o': case 'p': snprintf(text, sizeof text, spec, (unsigned)arg(c, next++)); break;
        case 'c': snprintf(text, sizeof text, spec, (int)(arg(c, next++) & 0xFF)); break;
        case 's': {
            char s[256];
            uint32_t address = arg(c, next++);
            if (address) psx_guest_string(address, s, sizeof s); else strcpy(s, "(null)");
            snprintf(text, sizeof text, spec, s);
            break;
        }
        case '%': strcpy(text, "%"); break;
        default: snprintf(text, sizeof text, "%%%c", conv); break;
        }
        output_string(pc, text);
        written += (int)strlen(text);
    }
    return written;
}

/* ---- the heap (A(33h) malloc, A(34h) free, A(39h) InitHeap) --------------------------------- */
typedef struct block { uint32_t start, size; int used; } block;
static block heap[4096];
static unsigned heap_blocks;

static void heap_init(uint32_t start, uint32_t size) {
    heap_blocks = 1;
    heap[0].start = (start + 3) & ~3u;
    heap[0].size = (size - (heap[0].start - start)) & ~3u;
    heap[0].used = 0;
}

static uint32_t heap_alloc(uint32_t size) {
    size = (size + 3) & ~3u;
    for (unsigned i = 0; i < heap_blocks; i++) {
        if (heap[i].used || heap[i].size < size) continue;
        if (heap[i].size > size && heap_blocks < sizeof heap / sizeof heap[0]) {
            memmove(&heap[i + 2], &heap[i + 1], (heap_blocks - i - 1) * sizeof heap[0]);
            heap[i + 1].start = heap[i].start + size;
            heap[i + 1].size = heap[i].size - size;
            heap[i + 1].used = 0;
            heap[i].size = size;
            heap_blocks++;
        }
        heap[i].used = 1;
        return heap[i].start;
    }
    return 0;
}

static int heap_free(uint32_t address) {
    for (unsigned i = 0; i < heap_blocks; i++) {
        if (heap[i].start != address || !heap[i].used) continue;
        heap[i].used = 0;
        if (i + 1 < heap_blocks && !heap[i + 1].used) {
            heap[i].size += heap[i + 1].size;
            memmove(&heap[i + 1], &heap[i + 2], (heap_blocks - i - 2) * sizeof heap[0]);
            heap_blocks--;
        }
        if (i > 0 && !heap[i - 1].used) {
            heap[i - 1].size += heap[i].size;
            memmove(&heap[i], &heap[i + 1], (heap_blocks - i - 1) * sizeof heap[0]);
            heap_blocks--;
        }
        return 1;
    }
    return 0;
}

/* ---- events (psx-spx, "BIOS Event Functions") ------------------------------------------------- */
enum { EV_FREE = 0x0000, EV_DISABLED = 0x1000, EV_BUSY = 0x2000, EV_READY = 0x4000 };
enum { EV_MODE_CALLBACK = 0x2000, EV_MODE_FLAG = 0x1000 };
typedef struct event { uint32_t cls, spec, mode, func, status; } event;
static event events[64];

static event *event_for(uint32_t handle) {
    if ((handle & 0xFFFF0000u) != 0xF1000000u) return NULL;
    uint32_t i = handle & 0xFFFF;
    return i < sizeof events / sizeof events[0] && events[i].status != EV_FREE ? &events[i] : NULL;
}

static void deliver_event(psx_cpu *c, uint32_t cls, uint32_t spec, uint32_t pc) {
    for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++) {
        event *e = &events[i];
        if (e->status != EV_BUSY || e->cls != cls || e->spec != spec) continue;
        if (e->mode == EV_MODE_CALLBACK) {
            if (e->func) {
                psx_trace_event(pc, "  event %08x: calling handler %08x", 0xF1000000u | i, e->func);
                psx_call(c, e->func, pc);
            }
        } else {
            e->status = EV_READY;
        }
    }
}

/* ---- interrupt chains (C(02h) SysEnqIntRP, C(03h) SysDeqIntRP) ------------------------------- */
static uint32_t chains[4][16];
static unsigned chain_used[4];
static uint32_t custom_exit;
static uint32_t clear_pad = 1, clear_rcnt[4] = {1, 1, 1, 1};
static uint32_t rand_state = 1;
static uint32_t pad_buffers[4];

/* ---- the call ------------------------------------------------------------------------------- */
static void missing(psx_cpu *c, char table, uint32_t number, uint32_t pc) {
    psx_stop(PSX_STOP_MISSING, pc, "BIOS %c(%02Xh) %s(%08x, %08x, %08x, %08x) is not answered yet", table, number,
             bios_function_name(table, number), c->r[4], c->r[5], c->r[6], c->r[7]);
}

#define RET(value) do { c->r[2] = (uint32_t)(value); result = c->r[2]; has_result = 1; } while (0)

void psx_bios_call(psx_cpu *c, char table, uint32_t number, uint32_t pc) {
    uint32_t a0 = c->r[4], a1 = c->r[5], a2 = c->r[6], a3 = c->r[7];
    uint32_t result = 0;
    int has_result = 0;
    char detail[300];
    detail[0] = 0;
    if (number < 256) call_counts[table - 'A'][number]++;
    const char *name = bios_function_name(table, number);

    if (table == 'A') {
        switch (number) {
        case 0x13: { /* SaveState(buf): setjmp */
            write32(a0 + 0, c->r[31]); write32(a0 + 4, c->r[29]); write32(a0 + 8, c->r[30]);
            for (int i = 0; i < 8; i++) write32(a0 + 12 + 4u * (uint32_t)i, c->r[16 + i]);
            write32(a0 + 44, c->r[28]);
            RET(0);
            break;
        }
        case 0x15: { /* strcat */
            uint32_t end = a0 + psx_guest_strlen(a0), n = psx_guest_strlen(a1);
            for (uint32_t i = 0; i <= n; i++) write8(end + i, read8(a1 + i));
            RET(a0);
            break;
        }
        case 0x17: case 0x18: { /* strcmp, strncmp */
            uint32_t limit = number == 0x18 ? a2 : UINT32_MAX;
            int32_t r = 0;
            for (uint32_t i = 0; i < limit; i++) {
                uint8_t x = read8(a0 + i), y = read8(a1 + i);
                if (x != y) { r = (int32_t)x - (int32_t)y; break; }
                if (!x) break;
            }
            RET(r);
            break;
        }
        case 0x19: { /* strcpy */
            uint32_t n = psx_guest_strlen(a1);
            for (uint32_t i = 0; i <= n; i++) write8(a0 + i, read8(a1 + i));
            RET(a0);
            break;
        }
        case 0x1B: RET(psx_guest_strlen(a0)); break;   /* strlen */
        case 0x1E: { /* strchr */
            uint32_t found = 0;
            for (uint32_t i = 0;; i++) {
                uint8_t x = read8(a0 + i);
                if (x == (uint8_t)a1) { found = a0 + i; break; }
                if (!x) break;
            }
            RET(found);
            break;
        }
        case 0x28: /* bzero(dst, len) */
            for (uint32_t i = 0; i < a1; i++) write8(a0 + i, 0);
            RET(a0);
            break;
        case 0x2A: /* memcpy(dst, src, len) */
            for (uint32_t i = 0; i < a2; i++) write8(a0 + i, read8(a1 + i));
            RET(a0);
            break;
        case 0x2B: /* memset(dst, value, len) */
            for (uint32_t i = 0; i < a2; i++) write8(a0 + i, (uint8_t)a1);
            RET(a0);
            break;
        case 0x2E: { /* memchr(src, value, len) */
            uint32_t found = 0;
            for (uint32_t i = 0; i < a2; i++) if (read8(a0 + i) == (uint8_t)a1) { found = a0 + i; break; }
            RET(found);
            break;
        }
        case 0x2F: /* rand: x = x * 0x41C64E6D + 0x3039, result bits 30..16 (psx-spx) */
            rand_state = rand_state * 0x41C64E6Du + 0x3039u;
            RET((rand_state >> 16) & 0x7FFF);
            break;
        case 0x30: rand_state = a0; break;   /* srand */
        case 0x33: RET(heap_alloc(a0)); break;
        case 0x34: if (!heap_free(a0)) snprintf(detail, sizeof detail, " (not a block from malloc)"); break;
        case 0x39: heap_init(a0, a1); break;  /* InitHeap(addr, size) */
        case 0x3F: RET(guest_printf(c, pc, 1)); break;
        case 0x44: break;                      /* FlushCache: the recompiled program has no instruction cache */
        case 0x49: { /* GPU_cw(cmd): waits for the GPU to take a command, then writes GP0 */
            uint32_t status = psx_read_slow(c, 0x1F801814u, 4, pc);
            if (!(status & (1u << 26)))
                psx_stop(PSX_STOP_WAIT, pc, "BIOS GPU_cw waits for GPUSTAT bit 26 (ready for a command); GPUSTAT=%08x",
                         status);
            psx_write_slow(c, 0x1F801810u, a0, 4, pc);
            RET(1);
            break;
        }
        case 0x70: break;                      /* _bu_init: the BIOS's own memory card setup; nothing to set up */
        case 0x72: break;                      /* CdRemove: takes the BIOS's CD handlers off the chains; none here */
        case 0xA0:
            psx_stop(PSX_STOP_EXIT, pc, "WarmBoot: the program asked to restart the console");
        default:
            missing(c, table, number, pc);
        }
    } else if (table == 'B') {
        switch (number) {
        case 0x07: deliver_event(c, a0, a1, pc); RET(1); break;
        case 0x08: { /* OpenEvent(class, spec, mode, func) */
            uint32_t handle = 0xFFFFFFFFu;
            for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++) {
                if (events[i].status != EV_FREE) continue;
                events[i] = (event){a0, a1, a2, a3, EV_DISABLED};
                handle = 0xF1000000u | i;
                break;
            }
            RET(handle);
            break;
        }
        case 0x09: { event *e = event_for(a0); if (e) e->status = EV_FREE; RET(e != NULL); break; }
        case 0x0A: { /* WaitEvent */
            event *e = event_for(a0);
            if (!e) { RET(0); break; }
            if (e->status == EV_READY) { e->status = EV_BUSY; RET(1); break; }
            if (e->status == EV_BUSY)
                psx_stop(PSX_STOP_WAIT, pc, "WaitEvent(%08x) on class %08x spec %08x: no device delivers it yet", a0, e->cls,
                         e->spec);
            RET(0);
            break;
        }
        case 0x0B: { /* TestEvent */
            event *e = event_for(a0);
            int ready = e && e->status == EV_READY;
            if (ready) e->status = EV_BUSY;
            RET(ready);
            break;
        }
        case 0x0C: { event *e = event_for(a0); if (e) e->status = EV_BUSY; RET(e != NULL); break; }
        case 0x0D: { event *e = event_for(a0); if (e) e->status = EV_DISABLED; RET(e != NULL); break; }
        case 0x12: /* InitPad(buf1, siz1, buf2, siz2) */
            pad_buffers[0] = a0; pad_buffers[1] = a1; pad_buffers[2] = a2; pad_buffers[3] = a3;
            RET(2);
            break;
        case 0x13: case 0x14: RET(1); break;   /* StartPad, StopPad: the BIOS reads pads in its vblank handler */
        case 0x17:
            psx_stop(PSX_STOP_ERROR, pc, "ReturnFromException outside an exception: no interrupts are delivered yet");
        case 0x18: custom_exit = 0; break;     /* SetDefaultExitFromException */
        case 0x19: custom_exit = a0; break;    /* SetCustomExitFromException(addr) */
        case 0x20: { /* UnDeliverEvent(class, spec) */
            for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++)
                if (events[i].status == EV_READY && events[i].mode == EV_MODE_FLAG && events[i].cls == a0 && events[i].spec == a1)
                    events[i].status = EV_BUSY;
            break;
        }
        case 0x32: /* FileOpen(name, mode): no memory card, no BIOS CD file system */
            psx_guest_string(a0, detail + 2, sizeof detail - 2);
            detail[0] = ' '; detail[1] = '"';
            strncat(detail, "\": no device", sizeof detail - strlen(detail) - 1);
            RET(0xFFFFFFFFu);
            break;
        case 0x33: case 0x34: case 0x35: case 0x36: RET(0xFFFFFFFFu); break;
        case 0x3F: { /* std_out_puts */
            char s[512];
            psx_guest_string(a0, s, sizeof s);
            output_string(pc, s);
            output_char(pc, '\n');
            break;
        }
        case 0x41: RET(0); break;              /* FormatDevice: no card */
        case 0x42: case 0x43: RET(0); break;   /* firstfile, nextfile: no files */
        case 0x45: RET(0); break;              /* FileDelete */
        case 0x4A: case 0x4B: case 0x4C: break;   /* InitCard, StartCard, StopCard */
        case 0x50: break;                      /* allow_new_card */
        case 0x5B: { uint32_t old = clear_pad; clear_pad = a0; RET(old); break; }   /* ChangeClearPad */
        default:
            missing(c, table, number, pc);
        }
    } else {
        switch (number) {
        case 0x02: { /* SysEnqIntRP(priority, struct) */
            if (a0 < 4 && chain_used[a0] < 16) chains[a0][chain_used[a0]++] = a1;
            RET(1);
            break;
        }
        case 0x03: { /* SysDeqIntRP(priority, struct) */
            if (a0 < 4)
                for (unsigned i = 0; i < chain_used[a0]; i++)
                    if (chains[a0][i] == a1) {
                        memmove(&chains[a0][i], &chains[a0][i + 1], (chain_used[a0] - i - 1) * sizeof(uint32_t));
                        chain_used[a0]--;
                        break;
                    }
            RET(1);
            break;
        }
        case 0x0A: { /* ChangeClearRCnt(timer, flag) */
            uint32_t old = a0 < 4 ? clear_rcnt[a0] : 0;
            if (a0 < 4) clear_rcnt[a0] = a1;
            RET(old);
            break;
        }
        default:
            missing(c, table, number, pc);
        }
    }
    if (has_result)
        psx_trace_event(pc, "BIOS %c(%02X) %s(%08x, %08x, %08x, %08x) -> %08x%s", table, number, name, a0, a1, a2, a3,
                        result, detail);
    else
        psx_trace_event(pc, "BIOS %c(%02X) %s(%08x, %08x, %08x, %08x)%s", table, number, name, a0, a1, a2, a3, detail);
}

static void vector(psx_cpu *c, uint32_t address, uint32_t pc) {
    char table = (address & 0xFF) == 0xA0 ? 'A' : (address & 0xFF) == 0xB0 ? 'B' : 'C';
    psx_bios_call(c, table, c->r[9], pc);
}

void psx_bios_init(psx_cpu *c) {
    (void)c;
    memset(events, 0, sizeof events);
    memset(chains, 0, sizeof chains);
    memset(chain_used, 0, sizeof chain_used);
    memset(call_counts, 0, sizeof call_counts);
    heap_blocks = 0;
    custom_exit = 0;
    rand_state = 1;
    output_used = 0;
    psx_register_native(0xA0, vector);
    psx_register_native(0xB0, vector);
    psx_register_native(0xC0, vector);
}
