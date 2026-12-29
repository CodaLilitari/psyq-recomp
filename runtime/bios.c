/* psyq-recomp runtime: the BIOS, answered natively.
 *
 * Programs call the BIOS through its three function tables: jump to 0xA0, 0xB0 or 0xC0 with the
 * function number in t1 (psx-spx, "BIOS Function Summary"). There is no BIOS image here; each
 * function a game uses is written from psx-spx's description, and every call is traced with its
 * arguments and result. A function not written yet stops the run and says which one it was.
 *
 * Kernel state (events, the heap, interrupt chains) is kept natively. Interrupts are handled the
 * way psx-spx describes the BIOS's exception handler: the functions queued with SysEnqIntRP run,
 * priority 0 first, then the custom exit set with SetCustomExitFromException is taken like a
 * longjmp, and ReturnFromException goes back to the interrupted code. Of the BIOS's own interrupt
 * handlers, the root counters' is here (it acknowledges timer and vblank interrupts and delivers
 * their events), and the memory card side of its pad and card handler, for empty card slots: card
 * commands time out at the next vblank. The BIOS's own pad reading is not here; games that read the
 * pads themselves go through the controller port model (sio0.c).
 */
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "devices.h"

/* ---- names, for the trace ------------------------------------------------------------------- */
typedef struct bios_name { char table; uint8_t number; const char *name; } bios_name;

static const bios_name names[] = {
    {'A', 0x00, "FileOpen"}, {'A', 0x01, "FileSeek"}, {'A', 0x02, "FileRead"}, {'A', 0x03, "FileWrite"},
    {'A', 0x04, "FileClose"}, {'A', 0x06, "exit"}, {'A', 0x08, "FileGetc"}, {'A', 0x09, "FilePutc"},
    {'A', 0x0E, "abs"}, {'A', 0x10, "atoi"},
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
    {'A', 0x72, "CdRemove"}, {'A', 0x9F, "SetMem"}, {'A', 0xA0, "WarmBoot"}, {'A', 0xA1, "SystemErrorBootOrDiskFailure"},
    {'A', 0xAB, "_card_info"}, {'A', 0xAC, "_card_load"}, {'A', 0xAD, "set_card_auto_format"},
    {'A', 0xAF, "card_write_test"},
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
    {'B', 0x36, "FileClose"}, {'B', 0x38, "exit"}, {'B', 0x3A, "FileGetc"}, {'B', 0x3B, "FilePutc"},
    {'B', 0x3D, "std_out_putchar"}, {'B', 0x3F, "std_out_puts"},
    {'B', 0x40, "chdir"}, {'B', 0x41, "FormatDevice"}, {'B', 0x42, "firstfile"}, {'B', 0x43, "nextfile"},
    {'B', 0x44, "FileRename"}, {'B', 0x45, "FileDelete"}, {'B', 0x46, "FileUndelete"}, {'B', 0x47, "AddDevice"},
    {'B', 0x4A, "InitCard"}, {'B', 0x4B, "StartCard"}, {'B', 0x4C, "StopCard"},
    {'B', 0x4E, "write_card_sector"}, {'B', 0x4F, "read_card_sector"}, {'B', 0x50, "allow_new_card"},
    {'B', 0x51, "Krom2RawAdd"},
    {'B', 0x54, "GetLastError"}, {'B', 0x55, "GetLastFileError"}, {'B', 0x56, "GetC0Table"}, {'B', 0x57, "GetB0Table"},
    {'B', 0x59, "testdevice"},
    {'B', 0x5B, "ChangeClearPad"}, {'B', 0x5C, "_card_status"}, {'B', 0x5D, "_card_wait"},
    {'C', 0x00, "EnqueueTimerAndVblankIrqs"}, {'C', 0x01, "EnqueueSyscallHandler"}, {'C', 0x02, "SysEnqIntRP"},
    {'C', 0x03, "SysDeqIntRP"}, {'C', 0x07, "InstallExceptionHandlers"}, {'C', 0x08, "SysInitMemory"},
    {'C', 0x0A, "ChangeClearRCnt"}, {'C', 0x1A, "set_card_find_mode"}, {'C', 0x1D, "get_card_find_mode"},
};

static const char *bios_function_name(char table, uint32_t number) {
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].table == table && names[i].number == number) return names[i].name;
    return "?";
}

/* ---- call counts --------------------------------------------------------------------------- */
static uint64_t call_counts[3][256];

static uint64_t interrupts_taken;

void psx_bios_report(FILE *out) {
    fprintf(out, "interrupts taken: %llu\n", (unsigned long long)interrupts_taken);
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

static uint32_t read32(uint32_t address) { uint32_t v; psx_guest_read(address, &v, 4); return v; }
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
enum { EV_MODE_CALLBACK = 0x1000, EV_MODE_FLAG = 0x2000 };   /* EvMdINTR: call func; EvMdNOINTR: mark ready */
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

int psx_bios_event_open(uint32_t cls) {
    for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++)
        if (events[i].status != EV_FREE && events[i].cls == cls) return 1;
    return 0;
}

/* ---- interrupt chains (C(02h) SysEnqIntRP, C(03h) SysDeqIntRP) ------------------------------- */
static uint32_t chains[4][16];
static unsigned chain_used[4];
static uint32_t custom_exit;
static uint32_t clear_pad = 1, clear_rcnt[4] = {1, 1, 1, 1};
static uint32_t rand_state = 1;
uint32_t psx_bios_random(void) { return rand_state; }
static uint32_t pad_buffers[4];
static int pad_started;
static uint32_t outdated_pad_dest;

/* OutdatedPadInitAndStart / OutdatedPadGetButtons (psx-spx): active-low 16-bit button state per slot. */
static uint32_t outdated_pad_word(void) {
    uint32_t p1 = (uint16_t)~psx_pad_buttons[0];
    uint32_t p2 = (uint16_t)~psx_pad_buttons[1];
    return p1 | (p2 << 16);
}

/* Fill BIOS InitPad/StartPad buffers (psx-spx, "BIOS Pad Functions") and OutdatedPad dest on VBlank. */
static void bios_pad_refresh(void) {
    if (outdated_pad_dest) write32(outdated_pad_dest, outdated_pad_word());
    if (!pad_started) return;
    if (pad_buffers[0] && pad_buffers[1] >= 4) {
        uint16_t b = (uint16_t)~psx_pad_buttons[0];
        uint8_t pkt[4] = {0x00u, 0x41u, (uint8_t)(b & 0xFFu), (uint8_t)(b >> 8)};
        psx_guest_write(pad_buffers[0], pkt, 4);
    }
    if (pad_buffers[2] && pad_buffers[3] >= 4) {
        if (psx_pad_connected[1] || psx_pad_buttons[1]) {
            uint16_t b = (uint16_t)~psx_pad_buttons[1];
            uint8_t pkt[4] = {0x00u, 0x41u, (uint8_t)(b & 0xFFu), (uint8_t)(b >> 8)};
            psx_guest_write(pad_buffers[2], pkt, 4);
        } else {
            uint8_t pkt[4] = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
            psx_guest_write(pad_buffers[2], pkt, 4);
        }
    }
}

/* ---- memory cards (psx-spx, "BIOS Memory Card Functions", "BIOS File Functions" and the event
 * summary). The BIOS works its card commands from its vblank handler once StartCard has run: a
 * command queues a job here, the next vblank does the transfer and delivers the event (spec 0004h
 * done, 0100h timeout when there is no card, 2000h for an unformatted card) on SwCARD (F4000001h)
 * for _card_info/_card_load or HwCARD (F0000011h) for sector reads and writes. Cards themselves
 * are card.c's images, inserted only when a front end opens one; with none, every job times out
 * exactly as before. Synchronous file reads and writes copy at once (the hardware spends frames
 * on them). Asynchronous ones copy at once too, but answer 0 for "started", and at the next vblank
 * deliver the file handle's event (class = fd, spec 0004h) and SwCARD's (nothing left to do), which is
 * the one PSY-Q's libmcrd waits for. */
enum { SW_CARD = 0xF4000001u, HW_CARD = 0xF0000011u, CARD_DONE = 0x0004u, CARD_TIMEOUT = 0x0100u,
       CARD_NEW = 0x2000u };
enum { JOB_EVENT, JOB_READ, JOB_WRITE };
typedef struct { uint32_t cls, spec, buffer; int op; unsigned sector; } card_job;
static int card_started, card_auto_format;
static card_job card_jobs[2];
static uint32_t card_state[2] = {1, 1};  /* _card_status: 01 ready, 02/04/08 busy, 11 timed out */

static void card_queue(unsigned slot, uint32_t cls, int op, unsigned sector, uint32_t buffer) {
    slot &= 1u;
    uint32_t spec;
    if (!psx_card_present(slot)) spec = CARD_TIMEOUT;
    else if (op == JOB_EVENT && !psx_card_formatted(slot)) {
        if (card_auto_format) { psx_card_format(slot); spec = CARD_DONE; }
        else spec = CARD_NEW;
    } else spec = CARD_DONE;
    card_jobs[slot] = (card_job){cls, spec, buffer, op, sector};
    card_state[slot] = cls == (uint32_t)SW_CARD ? 0x08u : (op == JOB_WRITE ? 0x04u : 0x02u);
}

static void card_run_job(psx_cpu *c, unsigned slot, uint32_t pc) {
    card_job job = card_jobs[slot];
    if (!job.cls) return;
    card_jobs[slot].cls = 0;
    if (job.spec == CARD_DONE && job.op != JOB_EVENT) {
        uint8_t sector[128];
        if (job.op == JOB_READ) {
            psx_card_sector_read(slot, job.sector, sector);
            psx_guest_write(job.buffer, sector, sizeof sector);
        } else {
            psx_guest_read(job.buffer, sector, sizeof sector);
            psx_card_sector_write(slot, job.sector, sector);
        }
    }
    card_state[slot] = job.spec == CARD_TIMEOUT ? 0x11u : 0x01u;
    psx_trace_event(pc, "memory card slot %u: event %08x,%04x", slot + 1, job.cls, job.spec);
    c->r[29] = PSX_EXCEPTION_STACK;
    deliver_event(c, job.cls, job.spec, pc);
}

/* ---- files on memory cards (the bu devices) ------------------------------------------------------ */
typedef struct {
    int used, slot, async, async_done;
    psx_card_entry file;
    uint32_t pos, error;
} bufile;
static bufile bu_files[16];
static uint32_t file_last_error;
static struct { int slot, next; char pattern[64]; } file_search;
static int card_find_mode;                              /* 1: firstfile and nextfile find deleted files instead */

/* "bu00:name" / "bu10:name" to a slot and the name after the colon, or -1 for another device. */
static int bu_parse(const char *text, const char **name) {
    if (strncmp(text, "bu00:", 5) == 0) { *name = text + 5; return 0; }
    if (strncmp(text, "bu10:", 5) == 0) { *name = text + 5; return 1; }
    return -1;
}

static bufile *bu_fd(uint32_t fd) {
    return fd < 16 && bu_files[fd].used ? &bu_files[fd] : NULL;
}

static int32_t bu_open(const char *text, uint32_t mode) {
    const char *name;
    int slot = bu_parse(text, &name);
    if (slot < 0) { file_last_error = 0x13; return -1; }
    if (!psx_card_present((unsigned)slot) || !psx_card_formatted((unsigned)slot)) {
        file_last_error = 0x10;
        return -1;
    }
    if (mode & 0x200u) {                                        /* create, size in blocks above */
        unsigned blocks = mode >> 16;
        int err = blocks ? psx_card_create((unsigned)slot, name, blocks) : 0x10;
        if (err) { file_last_error = (uint32_t)err; return -1; }
    }
    psx_card_entry entry;
    if (!psx_card_lookup((unsigned)slot, name, &entry)) {
        file_last_error = 0x02;
        return -1;
    }
    for (unsigned i = 0; i < 16; i++) {
        if (bu_files[i].used) continue;
        bu_files[i] = (bufile){1, slot, (mode & 0x8000u) != 0, 0, entry, 0, 0};
        return (int32_t)i;
    }
    file_last_error = 0x18;
    return -1;
}

static int32_t bu_transfer(bufile *f, uint32_t guest, uint32_t length, int write) {
    uint8_t buffer[0x2000];
    uint32_t total = 0;
    while (total < length) {
        uint32_t step = length - total > sizeof buffer ? sizeof buffer : length - total;
        uint32_t moved;
        if (write) {
            psx_guest_read(guest + total, buffer, step);
            moved = psx_card_file_write((unsigned)f->slot, &f->file, f->pos, buffer, step);
        } else {
            moved = psx_card_file_read((unsigned)f->slot, &f->file, f->pos, buffer, step);
            psx_guest_write(guest + total, buffer, moved);
        }
        f->pos += moved;
        total += moved;
        if (moved < step) break;
    }
    if (f->async) {
        f->async_done = 1;
        return 0;
    }
    return (int32_t)total;
}

/* The file functions, shared by the A and B tables. Only the bu devices exist here; anything else
 * is an unknown device (error 13h), as a card-less FileOpen was before. */
static int32_t file_open(uint32_t name_at, uint32_t mode, char *detail, size_t detail_size) {
    char text[64];
    psx_guest_string(name_at, text, sizeof text);
    snprintf(detail, detail_size, " \"%s\"", text);
    if (!mode) { file_last_error = 0x10; return -1; }
    return bu_open(text, mode);
}

static int32_t file_seek(uint32_t fd, uint32_t offset, uint32_t seektype) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    int64_t pos;
    if (seektype == 0) pos = (int32_t)offset;
    else if (seektype == 1) pos = (int64_t)f->pos + (int32_t)offset;
    else if (seektype == 2) pos = (int64_t)f->file.size + (int32_t)offset;
    else { f->error = file_last_error = 0x16; return -1; }
    f->pos = pos < 0 ? 0 : (uint32_t)pos;
    return (int32_t)f->pos;
}

static int32_t file_read(uint32_t fd, uint32_t dst, uint32_t length) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    return bu_transfer(f, dst, length, 0);
}

static int32_t file_write(uint32_t fd, uint32_t src, uint32_t length) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    return bu_transfer(f, src, length, 1);
}

static int32_t file_close(uint32_t fd) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    f->used = 0;
    return (int32_t)fd;
}

static int32_t file_getc(uint32_t fd) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    uint8_t ch;
    if (!psx_card_file_read((unsigned)f->slot, &f->file, f->pos, &ch, 1)) return -1;
    f->pos += 1;
    return (int8_t)ch;                                  /* sign-expanded, as on hardware */
}

static int32_t file_putc(uint32_t ch, uint32_t fd) {
    bufile *f = bu_fd(fd);
    if (!f) { file_last_error = 0x09; return -1; }
    uint8_t byte = (uint8_t)ch;
    uint32_t moved = psx_card_file_write((unsigned)f->slot, &f->file, f->pos, &byte, 1);
    f->pos += moved;
    return moved ? 1 : -1;
}

static int bu_fill_direntry(const psx_card_entry *entry, uint32_t at) {
    uint8_t dir[0x28];
    memset(dir, 0, sizeof dir);
    memcpy(dir, entry->name, strlen(entry->name));
    uint32_t v = entry->deleted ? 0xA0u : 0x50u;
    memcpy(dir + 0x14, &v, 4);
    memcpy(dir + 0x18, &entry->size, 4);
    v = (uint32_t)entry->blocks[0] * 64;
    memcpy(dir + 0x20, &v, 4);
    psx_guest_write(at, dir, sizeof dir);
    return 1;
}

/* ---- the function tables in kernel RAM ------------------------------------------------------- */
/* The BIOS keeps its A, B and C tables in RAM (psx-spx: GetB0Table returns 874h, GetC0Table 674h; the
 * A table is at 200h). Some library code reads them, to call an entry directly or to check the BIOS's
 * code before patching it. Here each entry points at a trap address in kernel RAM (8000h + 400h * table
 * + 4 * n): calling it calls the function natively, and reading it finds zeros, so patches that check
 * the BIOS's code first leave it alone. */
enum { A0_TABLE = 0x200, B0_TABLE = 0x874, C0_TABLE = 0x674, TRAPS = 0x8000 };
static const unsigned table_sizes[3] = {0xC0, 0x60, 0x20};

static void trap(psx_cpu *c, uint32_t address, uint32_t pc) {
    uint32_t offset = (address & 0x1FFFFFFFu) - TRAPS;
    psx_bios_call(c, (char)('A' + offset / 0x400), (offset % 0x400) / 4, pc);
}

static void patch_pad_noop(psx_cpu *c, uint32_t address, uint32_t pc) {
    /* PSY-Q libapi's _patch_pad computes B0Table[0x5B] + 0x884 / + 0x894 to toggle the retail
     * BIOS's pad-IRQ flag during StartPAD/StopPAD. Our BIOS pad refresh tracks pad_started natively. */
    (void)c;
    psx_trace_event(pc, "BIOS _patch_pad kernel hook (%08x)", address);
}

static void install_tables(void) {
    static const uint32_t bases[3] = {A0_TABLE, B0_TABLE, C0_TABLE};
    for (unsigned t = 0; t < 3; t++)
        for (unsigned n = 0; n < table_sizes[t]; n++) {
            uint32_t entry = TRAPS + 0x400 * t + 4 * n;
            psx_guest_write(bases[t] + 4 * n, &entry, 4);
            psx_register_native(entry, trap);
        }
    uint32_t pad_base = TRAPS + 0x400u + 4u * 0x5Bu;
    psx_register_native(pad_base + 0x884u, patch_pad_noop);
    psx_register_native(pad_base + 0x894u, patch_pad_noop);
}

/* The kernel's device table (psx-spx, "Device Control Blocks"): ten entries of 50h bytes, found through the
 * pointer and size at 150h and 154h. libapi's firstfile walks it for the device a path names, to patch the
 * entry's own firstfile, and gives up when it is not there: a card then looks empty to the game. The file
 * calls above need no entry, so these carry the documented names, flags and sector sizes, and no functions. */
enum { DEVICES_AT = 0x9000, DEVICE_SIZE = 0x50, DEVICE_COUNT = 10 };

static void install_devices(void) {
    static const struct { const char *name, *title; uint32_t flags, sector_size; } devices[] = {
        {"tty", "CONSOLE", 0x01, 0x01}, {"cdrom", "CD-ROM", 0x14, 0x800}, {"bu", "MEMORY CARD", 0x14, 0x80},
    };
    static const uint8_t empty[DEVICE_SIZE * DEVICE_COUNT];
    uint32_t where[2] = {DEVICES_AT, sizeof empty}, text = DEVICES_AT + sizeof empty;
    psx_guest_write(0x150, where, sizeof where);
    psx_guest_write(DEVICES_AT, empty, sizeof empty);
    for (unsigned i = 0; i < sizeof devices / sizeof devices[0]; i++) {
        uint32_t entry[4] = {text, devices[i].flags, devices[i].sector_size, text + 0x10};
        psx_guest_write(entry[0], devices[i].name, (uint32_t)strlen(devices[i].name) + 1);
        psx_guest_write(entry[3], devices[i].title, (uint32_t)strlen(devices[i].title) + 1);
        psx_guest_write(DEVICES_AT + DEVICE_SIZE * i, entry, sizeof entry);
        text += 0x20;
    }
}

/* ---- interrupts, as the BIOS's exception handler takes them ----------------------------------- */
static int in_exception;
static jmp_buf exception_jump;
static psx_cpu interrupted;

int psx_bios_in_exception(void) { return in_exception; }

static void return_from_exception(psx_cpu *c, uint32_t pc) {
    if (!in_exception) psx_stop(PSX_STOP_ERROR, pc, "ReturnFromException with no exception in progress");
    (void)c;
    longjmp(exception_jump, 1);
}

/* The BIOS's own handler for the root counters (C(00h) EnqueueTimerAndVblankIrqs, psx-spx): for
 * timers 0-2 and the vblank (counter 3) it acknowledges the interrupt unless ChangeClearRCnt said not
 * to, and delivers the counter's event (class F2000000h + n, spec 0002h, EvSpINT). */
static void card_jobs_run(psx_cpu *c, uint32_t pc) {
    for (unsigned slot = 0; slot < 2; slot++) card_run_job(c, slot, pc);
    for (unsigned fd = 0; fd < 16; fd++) {
        if (!bu_files[fd].used || !bu_files[fd].async_done) continue;
        bu_files[fd].async_done = 0;
        c->r[29] = PSX_EXCEPTION_STACK;
        deliver_event(c, fd, CARD_DONE, pc);                    /* the file handle's event class is the fd */
        c->r[29] = PSX_EXCEPTION_STACK;
        deliver_event(c, SW_CARD, CARD_DONE, pc);
    }
}

static void root_counters(psx_cpu *c, uint32_t pc) {
    static const unsigned bits[4] = {IRQ_TIMER0, IRQ_TIMER1, IRQ_TIMER2, IRQ_VBLANK};
    for (unsigned n = 0; n < 4; n++) {
        uint32_t bit = 1u << bits[n];
        if (!(psx_i_stat & psx_i_mask & bit)) continue;
        if (clear_rcnt[n]) psx_i_stat &= ~bit;
        c->r[29] = PSX_EXCEPTION_STACK;
        deliver_event(c, 0xF2000000u + n, 0x0002u, pc);
    }
}

void psx_bios_interrupt(psx_cpu *c, uint32_t pc) {
    in_exception = 1;
    interrupts_taken++;
    interrupted = *c;
    uint32_t sr = c->cop0[COP0_SR];
    c->cop0[COP0_EPC] = pc;
    c->cop0[COP0_CAUSE] = (c->cop0[COP0_CAUSE] & ~0x7Cu) | 0x400u;          /* ExcCode 0: interrupt */
    c->cop0[COP0_SR] = (sr & ~0x3Fu) | ((sr << 2) & 0x3Cu);                 /* push KU/IE: interrupts off */
    char names[64] = "";
    uint32_t pending = psx_i_stat & psx_i_mask;
    for (unsigned bit = 0; bit < 11; bit++)
        if (pending & (1u << bit)) snprintf(names + strlen(names), sizeof names - strlen(names), "%s%s",
                                            names[0] ? "+" : "", psx_irq_name(bit));
    psx_trace_event(pc, "interrupt: %s (I_STAT %03x, I_MASK %03x)", names, psx_i_stat, psx_i_mask);
    if (setjmp(exception_jump) == 0) {
        root_counters(c, pc);
        if (pending & (1u << IRQ_VBLANK)) bios_pad_refresh();
        if ((pending & (1u << IRQ_VBLANK)) && card_started) card_jobs_run(c, pc);
        for (unsigned priority = 0; priority < 4; priority++) {
            for (unsigned i = 0; i < chain_used[priority]; i++) {
                uint32_t entry = chains[priority][i];
                uint32_t second = read32(entry + 4), first = read32(entry + 8);
                if (!first) continue;
                c->r[29] = PSX_EXCEPTION_STACK;
                psx_call(c, first, pc);
                if (c->r[2] && second) {
                    c->r[4] = c->r[2];
                    c->r[29] = PSX_EXCEPTION_STACK;
                    psx_call(c, second, pc);
                }
            }
        }
        if (psx_libetc_interrupt(c, pc, pending)) {
            /* the game's callbacks ran natively: its library's handler has nothing left to do */
        } else if (custom_exit) {
            /* Like longjmp to the SaveState buffer: ra, sp, fp, s0-s7, gp, and setjmp returns 1. */
            c->r[31] = read32(custom_exit);
            c->r[29] = read32(custom_exit + 4);
            c->r[30] = read32(custom_exit + 8);
            for (int i = 0; i < 8; i++) c->r[16 + i] = read32(custom_exit + 12 + 4u * (uint32_t)i);
            c->r[28] = read32(custom_exit + 44);
            c->r[2] = 1;
            psx_call(c, c->r[31], pc);
        }
    }
    /* ReturnFromException: the interrupted code's registers and SR back; virtual time and the GTE
     * stay as they are now (the BIOS does not save the GTE either). */
    uint64_t cycles = c->cycles;
    uint32_t gte_data[32], gte_ctrl[32];
    memcpy(gte_data, c->gte_data, sizeof gte_data);
    memcpy(gte_ctrl, c->gte_ctrl, sizeof gte_ctrl);
    *c = interrupted;
    c->cycles = cycles;
    memcpy(c->gte_data, gte_data, sizeof gte_data);
    memcpy(c->gte_ctrl, gte_ctrl, sizeof gte_ctrl);
    in_exception = 0;
    psx_libetc_in_callback = 0;                         /* also when a callback left by ReturnFromException */
    if (psx_i_stat & psx_i_mask) psx_next_event = 0;    /* still pending: taken again at the next check */
}

/* ---- the call ------------------------------------------------------------------------------- */
static void missing(psx_cpu *c, char table, uint32_t number, uint32_t pc) {
    psx_stop(PSX_STOP_MISSING, pc, "BIOS %c(%02Xh) %s(%08x, %08x, %08x, %08x) is not answered yet", table, number,
             bios_function_name(table, number), c->r[4], c->r[5], c->r[6], c->r[7]);
}

#define RET(value) do { c->r[2] = (uint32_t)(value); result = c->r[2]; has_result = 1; } while (0)

static void guest_swap_bytes(uint32_t a, uint32_t b, uint32_t width) {
    if (a == b || width == 0) return;
    uint8_t buf_a[64], buf_b[64];
    for (uint32_t off = 0; off < width; off += sizeof buf_a) {
        uint32_t n = width - off < sizeof buf_a ? width - off : (uint32_t)sizeof buf_a;
        psx_guest_read(a + off, buf_a, n);
        psx_guest_read(b + off, buf_b, n);
        psx_guest_write(a + off, buf_b, n);
        psx_guest_write(b + off, buf_a, n);
    }
}

static int32_t qsort_cmp(psx_cpu *c, uint32_t cmp, uint32_t a, uint32_t b, uint32_t pc) {
    uint32_t saved_ra = c->r[31];
    c->r[4] = a;
    c->r[5] = b;
    psx_call(c, cmp, pc);
    c->r[31] = saved_ra;
    return (int32_t)c->r[2];
}

static void guest_qsort(psx_cpu *c, uint32_t base, uint32_t nel, uint32_t width, uint32_t cmp, uint32_t pc) {
    if (nel < 2 || width == 0 || !cmp) return;
    /* In-place heapsort: O(n log n) worst-case, O(1) extra stack, deterministic. */
    for (uint32_t start = nel / 2; start > 0; start--) {
        uint32_t root = start - 1;
        while (root * 2 + 1 < nel) {
            uint32_t child = root * 2 + 1;
            if (child + 1 < nel &&
                qsort_cmp(c, cmp, base + child * width, base + (child + 1) * width, pc) < 0)
                child++;
            if (qsort_cmp(c, cmp, base + root * width, base + child * width, pc) < 0) {
                guest_swap_bytes(base + root * width, base + child * width, width);
                root = child;
            } else {
                break;
            }
        }
    }
    for (uint32_t end = nel - 1; end > 0; end--) {
        guest_swap_bytes(base, base + end * width, width);
        uint32_t root = 0;
        while (root * 2 + 1 < end) {
            uint32_t child = root * 2 + 1;
            if (child + 1 < end &&
                qsort_cmp(c, cmp, base + child * width, base + (child + 1) * width, pc) < 0)
                child++;
            if (qsort_cmp(c, cmp, base + root * width, base + child * width, pc) < 0) {
                guest_swap_bytes(base + root * width, base + child * width, width);
                root = child;
            } else {
                break;
            }
        }
    }
}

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
        case 0x00: RET(file_open(a0, a1, detail, sizeof detail)); break;
        case 0x01: RET(file_seek(a0, a1, a2)); break;
        case 0x02: RET(file_read(a0, a1, a2)); break;
        case 0x03: RET(file_write(a0, a1, a2)); break;
        case 0x04: RET(file_close(a0)); break;
        case 0x06:
            psx_stop(PSX_STOP_EXIT, pc, "BIOS exit(%d)", (int32_t)a0);
            break;
        case 0x08: RET(file_getc(a0)); break;
        case 0x09: RET(file_putc(a0, a1)); break;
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
        case 0x16: { /* strncat */
            uint32_t end = a0 + psx_guest_strlen(a0), i = 0;
            while (i < a2) {
                uint8_t ch = read8(a1 + i);
                if (!ch) break;
                write8(end + i, ch);
                i++;
            }
            write8(end + i, 0);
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
        case 0x1A: { /* strncpy */
            uint32_t i = 0;
            for (; i < a2; i++) {
                uint8_t ch = read8(a1 + i);
                write8(a0 + i, ch);
                if (!ch) break;
            }
            for (; i < a2; i++) write8(a0 + i, 0);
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
        case 0x24: { /* strstr */
            uint32_t n = psx_guest_strlen(a1), found = n == 0 ? a0 : 0;
            for (uint32_t i = 0; !found && read8(a0 + i); i++) {
                uint32_t j = 0;
                while (j < n && read8(a0 + i + j) == read8(a1 + j)) j++;
                if (j == n) found = a0 + i;
            }
            RET(found);
            break;
        }
        case 0x27: { /* bcopy(src, dst, len): overlap-safe */
            if (a1 < a0 || a1 >= a0 + a2) {
                for (uint32_t i = 0; i < a2; i++) write8(a1 + i, read8(a0 + i));
            } else if (a1 > a0) {
                for (uint32_t i = a2; i > 0; i--) write8(a1 + i - 1, read8(a0 + i - 1));
            }
            RET(a1);
            break;
        }
        case 0x28: /* bzero(dst, len) */
            for (uint32_t i = 0; i < a1; i++) write8(a0 + i, 0);
            RET(a0);
            break;
        case 0x29: case 0x2D: { /* bcmp, memcmp(a, b, len) */
            int32_t r = 0;
            for (uint32_t i = 0; i < a2; i++) {
                uint8_t x = read8(a0 + i), y = read8(a1 + i);
                if (x != y) { r = (int32_t)x - (int32_t)y; break; }
            }
            RET(r);
            break;
        }
        case 0x2A: /* memcpy(dst, src, len) */
            for (uint32_t i = 0; i < a2; i++) write8(a0 + i, read8(a1 + i));
            RET(a0);
            break;
        case 0x2B: /* memset(dst, value, len) */
            for (uint32_t i = 0; i < a2; i++) write8(a0 + i, (uint8_t)a1);
            RET(a0);
            break;
        case 0x2C: { /* memmove(dst, src, len) */
            if (a0 < a1 || a0 >= a1 + a2) {
                for (uint32_t i = 0; i < a2; i++) write8(a0 + i, read8(a1 + i));
            } else if (a0 > a1) {
                for (uint32_t i = a2; i > 0; i--) write8(a0 + i - 1, read8(a1 + i - 1));
            }
            RET(a0);
            break;
        }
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
        case 0x31: guest_qsort(c, a0, a1, a2, a3, pc); break;
        case 0x33: RET(heap_alloc(a0)); break;
        case 0x34: if (!heap_free(a0)) snprintf(detail, sizeof detail, " (not a block from malloc)"); break;
        case 0x37: { /* calloc(sizx, sizy) */
            uint64_t total = (uint64_t)a0 * (uint64_t)a1;
            uint32_t ptr = total > 0x00200000u ? 0 : heap_alloc((uint32_t)total);
            if (ptr) for (uint32_t i = 0; i < (uint32_t)total; i++) write8(ptr + i, 0);
            RET(ptr);
            break;
        }
        case 0x39: heap_init(a0, a1); break;  /* InitHeap(addr, size) */
        case 0x3F: RET(guest_printf(c, pc, 1)); break;
        case 0x44: break;                      /* FlushCache: the recompiled program has no instruction cache */
        case 0x49: { /* GPU_cw(cmd): waits for the GPU to take a command, then writes GP0 */
            if (psx_device_disabled_mask() & PSX_DEV_GPU) {
                psx_gpu_gp0(a0);
                RET(1);
                break;
            }
            uint32_t status = psx_read_slow(c, 0x1F801814u, 4, pc);
            if (!(status & (1u << 26)))
                psx_stop(PSX_STOP_WAIT, pc, "BIOS GPU_cw waits for GPUSTAT bit 26 (ready for a command); GPUSTAT=%08x",
                         status);
            psx_write_slow(c, 0x1F801810u, a0, 4, pc);
            RET(1);
            break;
        }
        case 0x51: { /* LoadAndExecute(name, stack_base, stack_off): hand off to another PS-X EXE */
            psx_guest_string(a0, psx_last_run.exec_path, sizeof psx_last_run.exec_path);
            psx_last_run.exec_stack_base = a1;
            psx_last_run.exec_stack_off = a2;
            psx_stop(PSX_STOP_EXEC, pc, "BIOS A(51h) LoadAndExecute(\"%s\", %08x, %08x)",
                     psx_last_run.exec_path, a1, a2);
        }
        case 0x70: break;                      /* _bu_init: the BIOS's own memory card setup; nothing to set up */
        case 0x71: break;                      /* _96_init / BIOS CdInit: disc reads go through our runtime */
        case 0xAB: case 0xAC:                  /* _card_info(port), _card_load(port): answered at the next vblank */
            card_queue((a0 >> 4) & 1u, SW_CARD, JOB_EVENT, 0, 0);
            RET(1);
            break;
        case 0xAD: { int old = card_auto_format; card_auto_format = a0 != 0; RET(old); break; }
        case 0xAF: RET(1); break;              /* card_write_test: no card-changed flag in the model */
        case 0x72: break;                      /* CdRemove: takes the BIOS's CD handlers off the chains; none here */
        case 0x9F: break;                      /* SetMem(megabytes): configures RAM size register; flat 2 MB mirror handles both */
        case 0xA0:
            psx_stop(PSX_STOP_EXIT, pc, "WarmBoot: the program asked to restart the console");
        default:
            missing(c, table, number, pc);
        }
    } else if (table == 'B') {
        switch (number) {
        case 0x02: { /* init_timer(t, reload, flags): the mode from flag bits 4, 0 and 12 (psx-spx) */
            uint32_t mode = 0x48u | ((a2 >> 4) & 1u) | (a2 & 1u ? 0 : 0x100u) | (a2 & 0x1000u ? 0x10u : 0);
            RET(psx_rcnt_init(c, a0, a1, mode));
            break;
        }
        case 0x03: RET(psx_rcnt_get(c, a0)); break;
        case 0x04: RET(psx_rcnt_enable(a0)); break;
        case 0x05: RET(psx_rcnt_disable(a0)); break;
        case 0x06: RET(psx_rcnt_restart(c, a0)); break;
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
            if (e->status == EV_BUSY) {
                /* The BIOS loops here until an interrupt delivers the event: one already raised, or one a
                 * device has still to raise. After ten seconds without it no device will, and the stop below
                 * says which event it was; the general check for a run with nothing new would not. */
                uint64_t limit = c->cycles + 600u * (uint64_t)PSX_CYCLES_PER_FRAME;
                psx_irq_check(c, pc);
                while (e->status == EV_BUSY && c->cycles < limit) {
                    psx_note_progress();
                    psx_wait_event(c, pc);
                }
            }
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
            pad_started = 0;
            RET(2);
            break;
        case 0x13: /* StartPad() */
            pad_started = 1;
            bios_pad_refresh();
            RET(1);
            break;
        case 0x14: /* StopPad() */
            pad_started = 0;
            RET(1);
            break;
        case 0x15: /* OutdatedPadInitAndStart(type, button_dest, unused, unused) */
            outdated_pad_dest = a1;
            if (outdated_pad_dest) write32(outdated_pad_dest, outdated_pad_word());
            RET(2);
            break;
        case 0x16: { /* OutdatedPadGetButtons() */
            uint32_t word = outdated_pad_word();
            if (outdated_pad_dest) write32(outdated_pad_dest, word);
            RET(word);
            break;
        }
        case 0x17: return_from_exception(c, pc); break;
        case 0x18: custom_exit = 0; break;     /* SetDefaultExitFromException */
        case 0x19: custom_exit = a0; break;    /* SetCustomExitFromException(addr) */
        case 0x20: { /* UnDeliverEvent(class, spec) */
            for (unsigned i = 0; i < sizeof events / sizeof events[0]; i++)
                if (events[i].status == EV_READY && events[i].mode == EV_MODE_FLAG && events[i].cls == a0 && events[i].spec == a1)
                    events[i].status = EV_BUSY;
            break;
        }
        case 0x32: RET(file_open(a0, a1, detail, sizeof detail)); break;
        case 0x33: RET(file_seek(a0, a1, a2)); break;
        case 0x34: RET(file_read(a0, a1, a2)); break;
        case 0x35: RET(file_write(a0, a1, a2)); break;
        case 0x36: RET(file_close(a0)); break;
        case 0x38:
            psx_stop(PSX_STOP_EXIT, pc, "BIOS exit(%d)", (int32_t)a0);
            break;
        case 0x3A: RET(file_getc(a0)); break;
        case 0x3B: RET(file_putc(a0, a1)); break;
        case 0x40: { /* chdir(name): cards have no directories; the device name stays in every name */
            char text[64];
            psx_guest_string(a0, text, sizeof text);
            const char *rest;
            RET(bu_parse(text, &rest) >= 0 || strncmp(text, "cdrom:", 6) == 0);
            break;
        }
        case 0x41: { /* FormatDevice(devicename) */
            char text[64];
            psx_guest_string(a0, text, sizeof text);
            const char *rest;
            int slot = bu_parse(text, &rest);
            if (slot < 0) { file_last_error = 0x13; RET(0); break; }
            if (!psx_card_present((unsigned)slot)) { file_last_error = 0x10; RET(0); break; }
            psx_card_format((unsigned)slot);
            for (unsigned i = 0; i < 16; i++)
                if (bu_files[i].used && bu_files[i].slot == slot) bu_files[i].used = 0;
            card_queue((unsigned)slot, HW_CARD, JOB_EVENT, 0, 0);   /* its last sector's event: libmcrd waits for it */
            RET(1);
            break;
        }
        case 0x42: { /* firstfile(filename, direntry) */
            char text[64];
            psx_guest_string(a0, text, sizeof text);
            const char *pattern;
            int slot = bu_parse(text, &pattern);
            psx_card_entry entry;
            int next = 0;
            if (slot >= 0 && psx_card_formatted((unsigned)slot))
                next = psx_card_scan((unsigned)slot, pattern, 1, card_find_mode, &entry);
            if (!next) { RET(0); break; }
            file_search.slot = slot;
            file_search.next = next;
            snprintf(file_search.pattern, sizeof file_search.pattern, "%s", pattern);
            bu_fill_direntry(&entry, a1);
            RET(a1);
            break;
        }
        case 0x43: { /* nextfile(direntry) */
            psx_card_entry entry;
            int next = psx_card_scan((unsigned)file_search.slot, file_search.pattern, file_search.next, card_find_mode, &entry);
            if (!next) { RET(0); break; }
            file_search.next = next;
            bu_fill_direntry(&entry, a0);
            RET(a0);
            break;
        }
        case 0x44: { /* FileRename(old, new) */
            char from_text[64], to_text[64];
            psx_guest_string(a0, from_text, sizeof from_text);
            psx_guest_string(a1, to_text, sizeof to_text);
            const char *from, *to;
            int slot_from = bu_parse(from_text, &from), slot_to = bu_parse(to_text, &to);
            if (slot_from < 0 || slot_to < 0) { file_last_error = 0x13; RET(0); break; }
            if (slot_from != slot_to) { file_last_error = 0x12; RET(0); break; }
            if (!psx_card_formatted((unsigned)slot_from)) { file_last_error = 0x10; RET(0); break; }
            int err = psx_card_rename((unsigned)slot_from, from, to);
            if (err) file_last_error = (uint32_t)err;
            RET(err == 0);
            break;
        }
        case 0x45: case 0x46: { /* FileDelete(name), FileUndelete(name) */
            char text[64];
            psx_guest_string(a0, text, sizeof text);
            const char *name;
            int slot = bu_parse(text, &name);
            if (slot < 0) { file_last_error = 0x13; RET(0); break; }
            if (!psx_card_formatted((unsigned)slot)) { file_last_error = 0x10; RET(0); break; }
            int err = number == 0x45 ? psx_card_delete((unsigned)slot, name)
                                     : psx_card_undelete((unsigned)slot, name);
            if (err) file_last_error = (uint32_t)err;
            RET(err == 0);
            break;
        }
        case 0x3F: { /* std_out_puts */
            char s[512];
            psx_guest_string(a0, s, sizeof s);
            output_string(pc, s);
            output_char(pc, '\n');
            break;
        }
        case 0x4A: card_started = 0; card_jobs[0].cls = card_jobs[1].cls = 0; break;   /* InitCard */
        case 0x4B: card_started = 1; break;    /* StartCard: card commands run at vblank from now on */
        case 0x4C: card_started = 0; break;    /* StopCard */
        case 0x4E: case 0x4F:                  /* write_card_sector, read_card_sector(port, sector, buffer) */
            if (a1 > 0x3FFu) { RET(0); break; }
            card_queue((a0 >> 4) & 1u, HW_CARD, number == 0x4E ? JOB_WRITE : JOB_READ, a1, a2);
            RET(1);
            break;
        case 0x54: RET(file_last_error); break;                 /* GetLastError */
        case 0x55: RET(bu_fd(a0) ? bu_fd(a0)->error : 0xFFFFFFFFu); break;   /* GetLastFileError(fd) */
        case 0x59: { /* testdevice(devicename) */
            char text[64];
            psx_guest_string(a0, text, sizeof text);
            const char *rest;
            RET(bu_parse(text, &rest) >= 0 || strncmp(text, "cdrom:", 6) == 0 ||
                strncmp(text, "tty:", 4) == 0);
            break;
        }
        case 0x5C: RET(card_state[a0 & 1u]); break;   /* _card_status(slot) */
        case 0x5D:                             /* _card_wait(slot): run the pending job out */
            card_run_job(c, a0 & 1u, pc);
            RET(card_state[a0 & 1u]);
            break;
        case 0x50: break;                      /* allow_new_card */
        case 0x51: { /* Krom2RawAdd(shiftjis_code): psx-spx "BIOS Font" (15x15 = 30 B/glyph in BIOS ROM) */
            uint32_t sjis = a0 & 0xFFFFu;
            uint32_t hi = (sjis >> 8) & 0xFFu, lo = sjis & 0xFFu;
            uint32_t addr = 0xFFFFFFFFu;
            if (lo >= 0x40u && lo <= 0xFCu && lo != 0x7Fu) {
                uint32_t col = lo - (lo >= 0x80u ? 0x41u : 0x40u);
                if (sjis >= 0x8140u && sjis <= 0x84BEu) {
                    addr = 0xBFC66000u + ((hi - 0x81u) * 188u + col) * 30u;
                } else if (sjis >= 0x889Fu && sjis <= 0x9872u) {
                    addr = 0xBFC69D68u + ((hi - 0x88u) * 188u + col - 94u) * 30u;
                }
            }
            RET(addr);
            break;
        }
        case 0x56: RET(C0_TABLE); break;       /* GetC0Table */
        case 0x57: RET(B0_TABLE); break;       /* GetB0Table */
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
        case 0x1A: card_find_mode = a0 == 1; break;             /* set_card_find_mode(mode) */
        case 0x1D: RET((uint32_t)card_find_mode); break;        /* get_card_find_mode() */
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
    in_exception = 0;
    interrupts_taken = 0;
    heap_blocks = 0;
    custom_exit = 0;
    memset(pad_buffers, 0, sizeof pad_buffers);
    pad_started = 0;
    outdated_pad_dest = 0;
    rand_state = 1;
    card_started = 0;
    card_auto_format = 0;
    card_jobs[0].cls = card_jobs[1].cls = 0;
    card_state[0] = card_state[1] = 1;
    memset(bu_files, 0, sizeof bu_files);
    file_last_error = 0;
    file_search.next = 0;
    card_find_mode = 0;
    output_used = 0;
    psx_register_native(0xA0, vector);
    psx_register_native(0xB0, vector);
    psx_register_native(0xC0, vector);
    install_tables();
    install_devices();
}
