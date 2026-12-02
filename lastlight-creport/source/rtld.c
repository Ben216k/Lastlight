// lastlight-creport: creport's crash handling, in an rtld served by kaiHEN's LayeredFS code view from
// sdmc:/kaihen/contents/0400000000000036/exefs/rtld. Loader starts creport here; creport's own main is skipped, since
// returning into it hangs the whole console. It:
//   1. finds the crashed process's ID in creport's launch arguments (at least four, the first the ID in decimal).
//      Loader maps a 0x9000-byte argument region right after the first module's data and BSS, which is this module.
//      It holds u32 allocated size (0x9000), u32 argument size (the command line with its NUL), and the command line
//      at 0x20 (e.g. "216 1 1 1"; Switch 1 has it at 8). Its first bytes are recorded either way, and the rest of
//      creport's memory is searched if it isn't there
//   2. attaches to that process with creport's debug calls and records: the debug events (the process, its threads,
//      the exception), every thread's registers, a frame-pointer backtrace of each thread, the process's memory map,
//      and the stack around the faulting thread's SP
//   3. closes the debug handle and sends what it recorded as lastlight-creport.txt on a report with ErrorCode 2999-0036
//   4. when the fourth argument starts with '1', asks pgl to end the crashed process (TIPC command 1, TerminateProcess,
//      with the process ID) and exits. Closing the debug handle alone leaves the game hung.
// The faulting thread comes first in the record; return addresses have their pointer-authentication bits stripped.
// Each thread's PC, LR and backtrace frames are named from the symbol table of the module they're in, where it has one.
// If it can't find the ID, it records what it searched and exits: the crashed game then stays as it is until it's
// closed from HOME.
//
// Nothing here uses libnx's runtime: no heap, no mutexes, no TLS variables. IPC goes through libnx's inline CMIF
// helpers on handles this file opens and closes itself.
//
// erpt:c (23.0.1):
//   15  SubmitAttachment: in u32 flags (0x10000), name and data as In|MapAlias buffers (the name's size counts its NUL);
//       out the 0x14-byte attachment ID
//   10  CreateReport: in u32 report type, u32 result, u32 flags (1); In|MapAlias buffers: the 0x160-byte context, the
//       context's string data, the attachment IDs
// A context: u32 version (0), u32 field count, u32 category, then up to 20 fields of 0x10 bytes from 0x10 (u32 field
// ID, u32 type, u32 offset into the data, u32 size for strings), the data pointer at 0x150, free and size at 0x158.
// ErrorCode is field 10 (type 4, a string) in category 1.
#include <switch/types.h>
#include <switch/result.h>
#include <switch/kernel/svc.h>
#include <switch/arm/thread_context.h>
#include <switch/sf/service.h>
#include <switch/sf/tipc.h>

// ---- relocation -----------------------------------------------------------------------------------------------------

typedef struct {
    u64 offset, info;
    s64 addend;
} Rela;

// Applies the module's own relative relocations. Nothing else in this module relocates it: it is the rtld.
static void relocate(u8 *base, const u64 *dynamic) {
    const Rela *rela = 0;
    u64 rela_size = 0;
    const u64 *relr = 0;
    u64 relr_size = 0;
    for (const u64 *d = dynamic; d[0]; d += 2) {
        switch (d[0]) {
        case 7: rela = (const Rela *)(base + d[1]); break;  // DT_RELA
        case 8: rela_size = d[1]; break;                     // DT_RELASZ
        case 36: relr = (const u64 *)(base + d[1]); break;   // DT_RELR
        case 35: relr_size = d[1]; break;                    // DT_RELRSZ
        }
    }
    for (u64 i = 0; rela && i < rela_size / sizeof(Rela); i++)
        if ((u32)rela[i].info == 0x403)  // R_AARCH64_RELATIVE
            *(u64 *)(base + rela[i].offset) = (u64)base + rela[i].addend;
    u64 *where = 0;
    for (u64 i = 0; relr && i < relr_size / 8; i++) {
        const u64 entry = relr[i];
        if (!(entry & 1)) {
            where = (u64 *)(base + entry);
            *where++ += (u64)base;
        } else {
            for (u64 bits = entry >> 1, k = 0; bits; bits >>= 1, k++)
                if (bits & 1) where[k] += (u64)base;
            where += 63;
        }
    }
}

// ---- text -----------------------------------------------------------------------------------------------------------

static char g_text[0x40000];
static u32 g_length;

static void put(const char *s) {
    while (*s && g_length < sizeof g_text) g_text[g_length++] = *s++;
}

static void hex(u64 value, int digits) {
    char out[17];
    for (int i = digits - 1; i >= 0; i--, value >>= 4) out[i] = "0123456789abcdef"[value & 15];
    out[digits] = 0;
    put(out);
}

// Hex with no leading zeros.
static void hexShort(u64 value) {
    int digits = 1;
    while (digits < 16 && value >> (4 * digits)) digits++;
    hex(value, digits);
}

static void dec(u64 value) {
    char out[21];
    int i = 20;
    out[i] = 0;
    do out[--i] = '0' + value % 10; while (value /= 10);
    put(out + i);
}

static void bytes(const u8 *p, u32 n) {
    for (u32 i = 0; i < n; i++) {
        if (i && !(i & 31)) put("\n    ");
        hex(p[i], 2);
    }
    put("\n");
}

static void result(const char *what, Result rc) {
    put(what);
    put(" ");
    hex(rc, 8);
    put("\n");
}

// ---- creport's own memory and arguments -----------------------------------------------------------------------------

#define MAX_REGIONS 96

static MemoryInfo g_regions[MAX_REGIONS];
static u32 g_region_count;

static void readOwnMap(void) {
    u64 address = 0;
    for (g_region_count = 0; g_region_count < MAX_REGIONS;) {
        MemoryInfo info = {0};
        u32 page = 0;
        if (R_FAILED(svcQueryMemory(&info, &page, address))) break;
        if (info.type) g_regions[g_region_count++] = info;
        const u64 next = info.addr + info.size;
        if (next <= address) break;
        address = next;
    }
}

static bool isDigit(char c) { return c >= '0' && c <= '9'; }

// A launch command line: printable, at least four space-separated words, the first one to twenty digits. Returns the
// first word's value, or 0.
static bool g_terminate;  // the fourth argument starts with '1': end the crashed process

static u64 parseArguments(const char *s, u32 n) {
    u32 words = 0, digits = 0;
    bool terminate = false;
    u64 id = 0;
    bool in_word = false, first_numeric = true;
    for (u32 i = 0; i < n; i++) {
        const char c = s[i];
        if (c == ' ') {
            in_word = false;
            continue;
        }
        if (c == '"') continue;
        if (!in_word) {
            in_word = true;
            words++;
            if (words == 4) terminate = c == '1';
        }
        if (words == 1) {
            if (!isDigit(c) || ++digits > 20) first_numeric = false;
            else id = id * 10 + (c - '0');
        }
    }
    if (words < 4 || !first_numeric || !digits) return 0;
    g_terminate = terminate;
    return id;
}

// Searches creport's readable memory, outside its code and this module, for NUL-terminated printable strings that
// parse as a launch command line. Records each one found (at most 8) and returns the first one's process ID.
extern const u8 __bss_end__[];

// The argument region after this module's BSS, if the module's last region extends that far.
static u64 fromArgumentRegion(u64 self_end) {
    const u64 region = ((u64)__bss_end__ + 0xfff) & ~0xfffull;
    put("\nargument region at ");
    hex(region, 16);
    if (region + 0x40 > self_end) {
        put(": not mapped\n");
        return 0;
    }
    put(", first bytes:\n    ");
    bytes((const u8 *)region, 0x40);
    const u32 allocated = *(const u32 *)region, size = *(const u32 *)(region + 4);
    if (allocated > self_end - region || size == 0 || size > allocated - 0x20 || size > 0x1000) return 0;
    const char *line = (const char *)(region + 0x20);
    u32 n = 0;
    while (n < size && line[n]) n++;
    put("  command line: \"");
    for (u32 k = 0; k < n; k++) {
        const char one[2] = {line[k] >= 0x20 && line[k] < 0x7f ? line[k] : '?', 0};
        put(one);
    }
    put("\"\n");
    return parseArguments(line, n);
}

static u64 findCrashedProcess(u64 self, u64 self_end) {
    const u64 id = fromArgumentRegion(self_end);
    if (id) return id;
    put("\nlaunch arguments elsewhere:\n");
    u64 found = 0;
    u32 count = 0;
    for (u32 r = 0; r < g_region_count && count < 8; r++) {
        const MemoryInfo *m = &g_regions[r];
        if (m->type == 3 || (m->addr >= self && m->addr < self_end) || !(m->perm & Perm_R) || m->size > 0x400000)
            continue;
        const char *p = (const char *)m->addr;
        u32 start = 0;
        for (u32 i = 0; i < m->size && count < 8; i++) {
            const char c = p[i];
            if (c >= 0x20 && c < 0x7f) continue;
            const u32 n = i - start;
            if (c == 0 && n >= 7 && n < 256) {
                const u64 id = parseArguments(p + start, n);
                if (id) {
                    put("  at ");
                    hex(m->addr + start, 16);
                    put(": \"");
                    for (u32 k = 0; k < n; k++) {
                        const char one[2] = {p[start + k], 0};
                        put(one);
                    }
                    put("\"\n");
                    if (!found) found = id;
                    count++;
                }
            }
            start = i + 1;
        }
    }
    if (!count) put("  none found\n");
    return found;
}

// ---- the crashed process --------------------------------------------------------------------------------------------

#define MAX_THREADS 64
#define MAX_MODULES 32

static u64 g_threads[MAX_THREADS];
static u32 g_thread_count;
static u64 g_fault_thread;
static u64 g_module_start[MAX_MODULES], g_module_end[MAX_MODULES], g_module_code_end[MAX_MODULES];
static u64 g_module_rodata_end[MAX_MODULES];  // the read-only region right after the code, where the build ID ends it
// Where the module itself starts: its code region's start, or a page later when a loader that maps a game's modules
// itself put a header page in front of it, in the same code region (with an NRO header for the module, and code of the
// loader's own: a jump to its handler and svc thunks). The header page's word at 4 points one page past the module's
// own MOD0 offset.
static u64 g_module_base[MAX_MODULES];
static u32 g_module_count;

static void addThread(u64 id) {
    for (u32 i = 0; i < g_thread_count; i++)
        if (g_threads[i] == id) return;
    if (g_thread_count < MAX_THREADS) g_threads[g_thread_count++] = id;
}

// An address without its pointer-authentication bits (a 39-bit address space, as recorded).
static u64 strip(u64 address) { return address & 0x7fffffffffull; }

// The module an address is in, as "m<index>+<offset>", or the address alone.
static void location(u64 address) {
    address = strip(address);
    for (u32 i = 0; i < g_module_count; i++) {
        if (address >= g_module_start[i] && address < g_module_end[i]) {
            put("m");
            dec(i);
            if (address < g_module_base[i]) {
                put(".header+");
                hexShort(address - g_module_start[i]);
            } else {
                put("+");
                hexShort(address - g_module_base[i]);
            }
            return;
        }
    }
    hex(address, 16);
}

// Finds each module's own start (g_module_base): a page into its code region when that page is a header page, whose
// word at 4 is 0x1000 more than the word at 4 of the module behind it, and points at a MOD0.
static void findModuleBases(Handle debug) {
    for (u32 i = 0; i < g_module_count; i++) {
        const u64 start = g_module_start[i];
        g_module_base[i] = start;
        u32 outer[2], inner[2], magic = 0;
        if (g_module_code_end[i] - start <= 0x1000 || R_FAILED(svcReadDebugProcessMemory(outer, debug, start, 8)) ||
            R_FAILED(svcReadDebugProcessMemory(inner, debug, start + 0x1000, 8)))
            continue;
        if (outer[1] != 0x1000 + inner[1] || start + outer[1] + 4 > g_module_end[i] ||
            R_FAILED(svcReadDebugProcessMemory(&magic, debug, start + outer[1], 4)) || magic != 0x30444F4D)
            continue;
        g_module_base[i] = start + 0x1000;
    }
}

static void putExceptionName(u32 type) {
    static const char *const names[] = {
        "undefined instruction", "instruction abort", "data abort", "alignment fault", "debugger attached",
        "breakpoint", "user break", "debugger break", "undefined system call", "memory system error"};
    if (type < sizeof names / sizeof *names) {
        put(" (");
        put(names[type]);
        put(")");
    }
}

static void readEvents(Handle debug) {
    put("\nevents (thread creations left out):\n");
    for (u32 n = 0; n < 512; n++) {
        static u8 raw[0x80];
        for (u32 i = 0; i < sizeof raw; i++) raw[i] = 0;
        if (R_FAILED(svcGetDebugEvent((DebugEventInfo *)raw, debug))) break;
        const DebugEventInfo *e = (const DebugEventInfo *)raw;
        if (e->type == DebugEventType_CreateThread) {
            addThread(e->info.create_thread.thread_id);
            continue;
        }
        put("  type ");
        dec(e->type);
        put(" flags ");
        hex(e->flags, 8);
        put(" thread ");
        hex(e->thread_id, 16);
        if (e->type == DebugEventType_CreateThread) {
            addThread(e->info.create_thread.thread_id);
            continue;
        }
        switch (e->type) {
        case DebugEventType_CreateProcess:
            put(" program ");
            hex(e->info.create_process.program_id, 16);
            put(" process ");
            dec(e->info.create_process.process_id);
            put(" name \"");
            for (int i = 0; i < 12 && e->info.create_process.name[i]; i++) {
                const char one[2] = {e->info.create_process.name[i], 0};
                put(one);
            }
            put("\"");
            break;
        case DebugEventType_CreateThread:
            addThread(e->info.create_thread.thread_id);
            put(" created ");
            hex(e->info.create_thread.thread_id, 16);
            break;
        case DebugEventType_Exception:
            // The first exception on a real thread is the crash; attaching adds a debugger break (type 4, thread 0).
            if (!g_fault_thread && e->thread_id && e->info.exception.type != DebugException_DebuggerBreak)
                g_fault_thread = e->thread_id;
            if (e->thread_id) addThread(e->thread_id);
            put(" exception ");
            dec(e->info.exception.type);
            putExceptionName(e->info.exception.type);
            put(" at ");
            hex((u64)e->info.exception.address, 16);
            if (e->info.exception.type == DebugException_UndefinedSystemCall) {
                // A system call the process isn't allowed: the detail is its number.
                put(" svc 0x");
                hexShort((u32)e->info.exception.specific.raw);
            } else {
                put(" detail ");
                hex(e->info.exception.specific.raw, 16);
            }
            break;
        }
        put("\n    ");
        bytes(raw, 0x40);
    }
}

// One line of the printed map: a run of regions next to each other with the same type and permissions (a game's heap
// is hundreds of regions that differ only in attributes), their attributes ORed, and how many there were.
static struct {
    u64 start, end;
    u32 type, attr, perm, count;
} g_run;

static void flushRun(void) {
    if (!g_run.count) return;
    hex(g_run.start, 16);
    put(" ");
    hex(g_run.end - g_run.start, 10);
    put(" ");
    hex(g_run.type, 2);
    put(" ");
    hex(g_run.attr, 2);
    put(" ");
    hex(g_run.perm, 2);
    if (g_run.count > 1) {
        put(" x");
        dec(g_run.count);
    }
    put("\n");
    g_run.count = 0;
}

static void printRegion(const MemoryInfo *m) {
    if (g_run.count && m->addr == g_run.end && m->type == g_run.type && m->perm == g_run.perm) {
        g_run.end = m->addr + m->size;
        g_run.attr |= m->attr;
        g_run.count++;
        return;
    }
    flushRun();
    g_run.start = m->addr;
    g_run.end = m->addr + m->size;
    g_run.type = m->type;
    g_run.attr = m->attr;
    g_run.perm = m->perm;
    g_run.count = 1;
}

// Walks the crashed process's memory: finds its modules and, with `print`, records the whole map. The walk goes to the
// end of the address space: a game's code can come after hundreds of heap regions.
static void readMemory(Handle debug, bool print) {
    if (print) put("\nmemory (address size type attr perm, xN for joined regions):\n");
    u64 address = 0;
    for (u32 n = 0; n < 0x40000; n++) {
        MemoryInfo m = {0};
        u32 page = 0;
        if (R_FAILED(svcQueryDebugProcessMemory(&m, &page, debug, address))) break;
        if (m.type) {
            // A module is an executable code region (type 3 for system code, 8 for the game's); it ends where the
            // code and data regions that follow it end.
            const bool code = m.type == 3 || m.type == 8, data = m.type == 4 || m.type == 9;
            if (!print && code && (m.perm & Perm_X) && g_module_count < MAX_MODULES) {
                g_module_start[g_module_count] = m.addr;
                g_module_code_end[g_module_count] = m.addr + m.size;
                g_module_end[g_module_count++] = m.addr + m.size;
            } else if (!print && g_module_count && m.addr == g_module_end[g_module_count - 1] && (code || data)) {
                if (m.addr == g_module_code_end[g_module_count - 1] && m.perm == Perm_R)
                    g_module_rodata_end[g_module_count - 1] = m.addr + m.size;
                g_module_end[g_module_count - 1] = m.addr + m.size;
            }
            if (print) printRegion(&m);
        }
        const u64 next = m.addr + m.size;
        if (next <= address) break;
        address = next;
    }
    if (print) flushRun();
}

static void putPrintable(const u8 *p, u32 n) {
    for (u32 k = 0; k < n && p[k]; k++) {
        const char one[2] = {p[k] >= 0x20 && p[k] < 0x7f ? (char)p[k] : '?', 0};
        put(one);
    }
}

// A module name: printable, without spaces, ending in NUL, and ending as Nintendo's (.nss) and other modules' do.
static bool plausibleName(const u8 *p, u32 n) {
    u32 k = 0;
    while (k < n && p[k] > 0x20 && p[k] < 0x7f) k++;
    if (k < 4 || k >= n || p[k] != 0) return false;
    const u8 *e = p + k;
    return (e[-4] == '.' && e[-3] == 'n' && e[-2] == 's' && (e[-1] == 's' || e[-1] == 'o')) ||
           (e[-3] == '.' && e[-2] == 's' && e[-1] == 'o');
}

// The first value of a dynamic tag in a module's dynamic section, or `missing`. The code's second word locates MOD0,
// MOD0 the dynamic section; the entries the tags point at are offsets from the module's start.
static u64 dynamicValue(Handle debug, u32 module, u64 tag, u64 missing) {
    static u64 entries[2 * 64];
    static s32 loaded = -1;
    if (loaded != (s32)module) {
        loaded = -1;
        const u64 start = g_module_base[module], end = g_module_end[module];
        u32 head[2], mod0_words[2];
        if (R_FAILED(svcReadDebugProcessMemory(head, debug, start, sizeof head))) return missing;
        const u64 mod0 = start + head[1];
        if (head[1] < 8 || mod0 + 8 > end || R_FAILED(svcReadDebugProcessMemory(mod0_words, debug, mod0, 8)) ||
            mod0_words[0] != 0x30444F4D)  // "MOD0"
            return missing;
        const u64 dynamic = mod0 + (s32)mod0_words[1];
        if (dynamic < start || dynamic + sizeof entries > end ||
            R_FAILED(svcReadDebugProcessMemory(entries, debug, dynamic, sizeof entries)))
            return missing;
        loaded = module;
    }
    for (u32 i = 0; i < 64 && entries[2 * i]; i++)
        if (entries[2 * i] == tag) return entries[2 * i + 1];
    return missing;
}

// A module's SONAME, from DT_STRTAB and DT_SONAME. Only taken when it reads as a module name.
static bool putSoname(Handle debug, u32 module) {
    const u64 strtab = dynamicValue(debug, module, 5, 0), soname = dynamicValue(debug, module, 14, ~0ull);
    if (!strtab || soname == ~0ull) return false;
    const u64 at = g_module_base[module] + strtab + soname;
    static u8 name[0x40];
    if (at + sizeof name > g_module_end[module] || R_FAILED(svcReadDebugProcessMemory(name, debug, at, sizeof name)) ||
        !plausibleName(name, sizeof name))
        return false;
    put(" ");
    putPrintable(name, sizeof name);
    return true;
}

// The path a module was built as, where its read-only data starts with u32 0, u32 length and the path (Nintendo's
// system modules, and homebrew).
static bool putBuildPath(Handle debug, u64 rodata, u64 end) {
    static u8 head[0x108];
    if (rodata >= end || R_FAILED(svcReadDebugProcessMemory(head, debug, rodata, sizeof head))) return false;
    const u32 zero = *(const u32 *)head, length = *(const u32 *)(head + 4);
    if (zero || !length || length > 0x100) return false;
    put(" ");
    putPrintable(head + 8, length);
    return true;
}

// Looks for a GNU build ID note (name size 4, description size 0x10 to 0x20, type 3, "GNU") in [from, to).
static bool findBuildId(Handle debug, u64 from, u64 to) {
    static u8 page[0x1000 + 0x40];
    for (u64 at = from; at < to; at += 0x1000) {
        const u64 size = to - at < sizeof page ? to - at : sizeof page;
        if (size < 0x24 || R_FAILED(svcReadDebugProcessMemory(page, debug, at, size))) return false;
        for (u32 i = 0; i + 0x10 <= (u32)size && i < 0x1000; i += 4) {
            const u32 *w = (const u32 *)(page + i);
            if (w[0] != 4 || w[1] < 0x10 || w[1] > 0x20 || w[2] != 3 || w[3] != 0x00554E47) continue;  // "GNU\0"
            if (i + 0x10 + w[1] > size) continue;
            put(" build ");
            for (u32 k = 0; k < w[1]; k++) hex(page[i + 0x10 + k], 2);
            return true;
        }
    }
    return false;
}

// A module's GNU build ID. The note usually ends the read-only data, so the last 8 KiB are searched first, then the
// first 4 MiB.
static void putBuildId(Handle debug, u64 rodata, u64 rodata_end, u64 end) {
    if (rodata_end > rodata) {
        const u64 from = rodata_end - rodata > 0x2000 ? rodata_end - 0x2000 : rodata;
        if (findBuildId(debug, from, rodata_end)) return;
    }
    const u64 limit = end - rodata < 0x400000 ? end : rodata + 0x400000;
    findBuildId(debug, rodata, limit);
}

static bool exportsNnMain(Handle debug, u32 module);

// Each module: its range from its own start, its name (SONAME, the build path its read-only data starts with, or "main"
// for the module that exports nnMain: a game's main has no SONAME), its build ID, and the header page in front of it if
// there is one.
static void printModules(Handle debug) {
    put("\nmodules (offsets are from each module's start):\n");
    for (u32 i = 0; i < g_module_count; i++) {
        put("  m");
        dec(i);
        put(" ");
        hex(g_module_base[i], 16);
        put("-");
        hex(g_module_end[i], 16);
        if (g_module_base[i] != g_module_start[i]) {
            put(" [header page ");
            hex(g_module_start[i], 16);
            put("]");
        }
        if (!putSoname(debug, i) && !putBuildPath(debug, g_module_code_end[i], g_module_end[i]) &&
            exportsNnMain(debug, i))
            put(" main");
        putBuildId(debug, g_module_code_end[i], g_module_rodata_end[i], g_module_end[i]);
        put("\n");
    }
}

// ---- symbol names ---------------------------------------------------------------------------------------------------
// Every address the threads print (PC, LR, backtrace frames) is named from its module's dynamic symbol table: the
// function symbol with the highest start at or below it. Games export few functions from main, but sdk exports about
// 23,000 and subsdk modules often hundreds. A frame in a function that isn't exported gets the export before it, marked
// "(past its end)", when it's within 0x1000 bytes of that export's end; further than that the export says nothing about
// where the frame is, and the frame gets no name. Names are left mangled.
// The addresses are gathered first and each module's table read once, in chunks, for all of them.

#define MAX_NAMED 1024

typedef struct {
    u64 offset;  // from the module's own start
    u64 value, size;
    u32 name;
    u32 module;
    bool found;
} Named;

static Named g_named[MAX_NAMED];
static u32 g_named_count;

static s32 moduleOf(u64 address) {
    for (u32 i = 0; i < g_module_count; i++)
        if (address >= g_module_base[i] && address < g_module_end[i]) return i;
    return -1;
}

static Named *named(u64 address) {
    address = strip(address);
    const s32 module = moduleOf(address);
    if (module < 0) return NULL;
    const u64 offset = address - g_module_base[module];
    for (u32 i = 0; i < g_named_count; i++)
        if (g_named[i].module == (u32)module && g_named[i].offset == offset) return &g_named[i];
    return NULL;
}

static void want(u64 address) {
    address = strip(address);
    const s32 module = moduleOf(address);
    if (module < 0 || named(address) || g_named_count == MAX_NAMED) return;
    g_named[g_named_count++] = (Named){.offset = address - g_module_base[module], .module = module};
}

// The number of symbols in a module's table: DT_HASH's chain count, or for DT_GNU_HASH, past the highest bucket's chain
// to the entry that ends it (sdk has only DT_GNU_HASH). 0 if neither reads.
static u32 symbolCount(Handle debug, u32 module) {
    const u64 base = g_module_base[module];
    const u64 hash = dynamicValue(debug, module, 4, 0);  // DT_HASH
    u32 words[4];
    if (hash && R_SUCCEEDED(svcReadDebugProcessMemory(words, debug, base + hash, 8))) return words[1];
    const u64 gnu = dynamicValue(debug, module, 0x6ffffef5, 0);  // DT_GNU_HASH
    if (!gnu || R_FAILED(svcReadDebugProcessMemory(words, debug, base + gnu, sizeof words))) return 0;
    const u32 buckets = words[0], first = words[1];
    const u64 bucket_at = base + gnu + 16 + 8ull * words[2];
    static u32 chunk[256];
    u32 highest = 0;
    for (u32 b = 0; b < buckets; b += 256) {
        const u32 n = buckets - b < 256 ? buckets - b : 256;
        if (R_FAILED(svcReadDebugProcessMemory(chunk, debug, bucket_at + 4ull * b, 4 * n))) return 0;
        for (u32 k = 0; k < n; k++)
            if (chunk[k] > highest) highest = chunk[k];
    }
    if (highest < first) return first;
    const u64 chain_at = bucket_at + 4ull * buckets;
    for (u32 guard = 0; guard < 0x10000; guard++, highest++) {
        u32 link;
        if (R_FAILED(svcReadDebugProcessMemory(&link, debug, chain_at + 4ull * (highest - first), 4))) return 0;
        if (link & 1) return highest + 1;
    }
    return 0;
}

// Whether a module's symbol table has a defined function named nnMain, the game's entry point, which only main exports.
static bool exportsNnMain(Handle debug, u32 module) {
    const u64 symtab = dynamicValue(debug, module, 6, 0), strtab = dynamicValue(debug, module, 5, 0);
    u32 count = symtab && strtab ? symbolCount(debug, module) : 0;
    const u64 base = g_module_base[module], at = base + symtab;
    if (!count || at >= g_module_end[module]) return false;
    if (count > (g_module_end[module] - at) / 24) count = (g_module_end[module] - at) / 24;
    static u8 chunk[24 * 512];
    for (u32 s = 0; s < count; s += 512) {
        const u32 n = count - s < 512 ? count - s : 512;
        if (R_FAILED(svcReadDebugProcessMemory(chunk, debug, at + 24ull * s, 24 * n))) return false;
        for (u32 k = 0; k < n; k++) {
            const u8 *sym = chunk + 24 * k;
            if ((sym[4] & 0xf) != 2 || !*(const u16 *)(sym + 6) || !*(const u64 *)(sym + 8)) continue;
            char name[7];
            if (R_SUCCEEDED(svcReadDebugProcessMemory(name, debug, base + strtab + *(const u32 *)sym, sizeof name)) &&
                name[0] == 'n' && name[1] == 'n' && name[2] == 'M' && name[3] == 'a' && name[4] == 'i' &&
                name[5] == 'n' && name[6] == 0)
                return true;
        }
    }
    return false;
}

// Reads each module's symbol table once and finds, for each address wanted in it, the function symbol with the highest
// start at or below it.
static void resolveNames(Handle debug) {
    for (u32 m = 0; m < g_module_count; m++) {
        bool any = false;
        for (u32 i = 0; i < g_named_count && !any; i++) any = g_named[i].module == m;
        if (!any) continue;
        const u64 symtab = dynamicValue(debug, m, 6, 0);  // DT_SYMTAB
        u32 count = symtab ? symbolCount(debug, m) : 0;
        const u64 at = g_module_base[m] + symtab;
        if (!count || at >= g_module_end[m]) continue;
        if (count > (g_module_end[m] - at) / 24) count = (g_module_end[m] - at) / 24;
        static u8 chunk[24 * 512];
        for (u32 s = 0; s < count; s += 512) {
            const u32 n = count - s < 512 ? count - s : 512;
            if (R_FAILED(svcReadDebugProcessMemory(chunk, debug, at + 24ull * s, 24 * n))) break;
            for (u32 k = 0; k < n; k++) {
                const u8 *sym = chunk + 24 * k;
                const u64 value = *(const u64 *)(sym + 8);
                if ((sym[4] & 0xf) != 2 || !*(const u16 *)(sym + 6) || !value) continue;  // a defined function
                for (u32 i = 0; i < g_named_count; i++) {
                    Named *x = &g_named[i];
                    if (x->module != m || value > x->offset || (x->found && value <= x->value)) continue;
                    x->found = true;
                    x->value = value;
                    x->size = *(const u64 *)(sym + 16);
                    x->name = *(const u32 *)sym;
                }
            }
        }
    }
}

// The name an address was given, after a space: "name+0x58", or with " (past its end)" when the address is past the
// symbol's size.
static void putName(Handle debug, u64 address) {
    const Named *x = named(address);
    if (!x || !x->found || (x->size && x->offset - x->value >= x->size + 0x1000)) return;
    const u64 strtab = dynamicValue(debug, x->module, 5, 0);
    static u8 name[0x100];
    const u64 at = g_module_base[x->module] + strtab + x->name;
    if (!strtab || at >= g_module_end[x->module]) return;
    const u64 room = g_module_end[x->module] - at;
    const u32 n = room < sizeof name ? (u32)room : sizeof name;
    if (R_FAILED(svcReadDebugProcessMemory(name, debug, at, n))) return;
    u32 length = 0;
    while (length < n && name[length]) length++;
    put(" ");
    putPrintable(name, length);
    if (length == n) put("...");
    put("+0x");
    hexShort(x->offset - x->value);
    if (x->size && x->offset >= x->value + x->size) put(" (past its end)");
}

// A PC: its module and offset, then the system call when the PC is on an `svc` instruction (a thread waiting in the
// kernel, or a refused call), or its name. sdk's system call wrappers aren't exported, so a name there would be the
// export before them.
static void pcNamed(Handle debug, u64 pc) {
    u32 insn;
    location(pc);
    if (R_SUCCEEDED(svcReadDebugProcessMemory(&insn, debug, strip(pc) & ~3ull, 4)) && (insn & 0xFFE0001Fu) == 0xD4000001u) {
        put(" svc 0x");
        hexShort((insn >> 5) & 0xFFFF);
    } else {
        putName(debug, pc);
    }
}

// An address as its module and offset, then its name.
static void locationNamed(Handle debug, u64 address) {
    location(address);
    putName(debug, address);
}

// The instructions around an address: 16 before it and 8 from it, the one at the address marked.
static void putInstructions(Handle debug, u64 address) {
    address = strip(address) & ~3ull;
    static u32 code[24];
    if (R_FAILED(svcReadDebugProcessMemory(code, debug, address - 16 * 4, sizeof code))) {
        put("  instructions: unreadable\n");
        return;
    }
    put("  instructions from ");
    location(address - 16 * 4);
    put(":\n   ");
    for (int i = 0; i < 24; i++) {
        put(i == 16 ? " >" : " ");
        hex(code[i], 8);
        if (i % 8 == 7) put(i == 23 ? "\n" : "\n   ");
    }
}

// A frame-pointer backtrace, a frame a line, under `label`. With no label, only notes each return address for naming.
static void backtrace(Handle debug, u64 frame, const char *label) {
    const bool gather = !label;
    if (!gather) put(label);
    frame = strip(frame);
    for (int depth = 0; depth < 48 && frame && !(frame & 7); depth++) {
        u64 pair[2];
        if (R_FAILED(svcReadDebugProcessMemory(pair, debug, frame, sizeof pair))) break;
        if (!strip(pair[1])) break;  // a thread's outermost frame
        if (gather) {
            want(pair[1]);
        } else {
            put("    ");
            locationNamed(debug, pair[1]);
            put("\n");
        }
        const u64 next = strip(pair[0]);
        if (next <= frame) break;
        frame = next;
    }
}

// ---- a loader's system call handler ---------------------------------------------------------------------------------
// A loader with header pages may also send a game's system calls to a handler of its own: each `svc` in the module is
// a branch to a 24-byte thunk in the header page: stp x16, x17, [sp, #-16]!; adr x17, .; b <header + 0x80>;
// .word <svc number>; ldp x16, x17, [sp], #16; b <site + 4>. Header + 0x80 jumps to the handler, whose address is at
// header + 0x88. The handler saves the game's registers in a frame on a stack of its own: x16 (the handler's address)
// at 0x80, x17 (the thunk's address + 4) at 0x88, x29 and x30 at 0xE8 and 0xF0. When the faulting thread is inside the
// handler, its own frames are the loader's; that frame says which svc the game made, from where, and continues the
// game's backtrace from its x29.

#define A64_STP_X16_X17_PRE 0xA9BF47F0u
#define A64_ADR_X17_HERE 0x10000011u

static struct {
    bool found;
    u32 svc;
    u64 site, fp, lr;
} g_handler;

static bool isBranch(u32 insn) { return (insn & 0xFC000000u) == 0x14000000u; }
static u64 branchTarget(u64 at, u32 insn) { return at + (u64)((s64)((s32)(insn << 6) >> 6) * 4); }

// Whether `value` is the address + 4 of a thunk in some module's header page, whose site in the module branches to
// it. Gives the svc number and the site.
static bool handlerThunk(Handle debug, u64 value, u32 *svc, u64 *site) {
    for (u32 i = 0; i < g_module_count; i++) {
        if (value < g_module_start[i] + 0x90 || value >= g_module_base[i]) continue;
        const u64 thunk = value - 4;
        u32 w[6], at_site;
        if (R_FAILED(svcReadDebugProcessMemory(w, debug, thunk, sizeof w)) || w[0] != A64_STP_X16_X17_PRE ||
            w[1] != A64_ADR_X17_HERE || !isBranch(w[5]))
            return false;
        const u64 from = branchTarget(thunk + 20, w[5]) - 4;
        if (from < g_module_base[i] || from >= g_module_code_end[i] ||
            R_FAILED(svcReadDebugProcessMemory(&at_site, debug, from, 4)) || !isBranch(at_site) ||
            branchTarget(from, at_site) != thunk)
            return false;
        *svc = w[3];
        *site = from;
        return true;
    }
    return false;
}

// Looks up to 32 KiB above a thread's SP for the handler's frame: a thunk's address + 4 with the handler's address in
// the word before it.
static void findHandlerFrame(Handle debug, u64 sp) {
    sp = strip(sp) & ~7ull;
    static u64 chunk[0x80];
    for (u64 at = sp & ~0x3ffull; at < sp + 0x8000; at += sizeof chunk) {
        if (R_FAILED(svcReadDebugProcessMemory(chunk, debug, at, sizeof chunk))) return;
        for (u32 k = 1; k < 0x80; k++) {
            const u64 slot = at + 8 * k;
            u32 svc;
            u64 site, handler, game[2];
            if (slot < sp || !handlerThunk(debug, chunk[k], &svc, &site)) continue;
            const s32 module = moduleOf(site);
            if (R_FAILED(svcReadDebugProcessMemory(&handler, debug, g_module_start[module] + 0x88, 8)) ||
                chunk[k - 1] != handler || R_FAILED(svcReadDebugProcessMemory(game, debug, slot + 0x60, sizeof game)))
                continue;
            g_handler.found = true;
            g_handler.svc = svc;
            g_handler.site = site;
            g_handler.fp = game[0];
            g_handler.lr = game[1];
            return;
        }
    }
}

// The memory around each of x0-x28 that holds a mapped, readable data address: from 0x20 before it to 0x60 after,
// within its region, 32 bytes a line, each line with its address. An object's fields and a C++ object's vtable pointer
// are what this is for (the object a function was working on, and the field a bad pointer came from). Registers whose
// windows overlap share one dump, as wide as all of them. Left out: small numbers, addresses in no region, addresses
// in code (the module and offset say what's there), and anything in the stack's dump already.
static void registerMemory(Handle debug, const ThreadContext *context) {
    typedef struct {
        u64 from, to;
        u32 registers;  // a bit for each register in it
    } Window;
    static Window windows[29];
    u32 count = 0;
    const u64 stack = strip(context->sp);
    for (int i = 0; i < 29; i++) {
        const u64 value = strip(context->cpu_gprs[i].x);
        if (value < 0x10000 || (value >= stack && value < stack + 0x400)) continue;
        MemoryInfo m = {0};
        u32 page;
        if (R_FAILED(svcQueryDebugProcessMemory(&m, &page, debug, value)) || !m.type || !(m.perm & Perm_R) ||
            (m.perm & Perm_X))
            continue;
        const u64 from = value >= m.addr + 0x20 ? value - 0x20 : m.addr;
        const u64 to = value + 0x60 <= m.addr + m.size ? value + 0x60 : m.addr + m.size;
        Window *w = NULL;
        for (u32 k = 0; k < count && !w; k++) {
            const u64 lo = from < windows[k].from ? from : windows[k].from;
            const u64 hi = to > windows[k].to ? to : windows[k].to;
            if (from <= windows[k].to && to >= windows[k].from && hi - lo <= 0x400) {
                w = &windows[k];
                w->from = lo;
                w->to = hi;
            }
        }
        if (!w) {
            w = &windows[count++];
            *w = (Window){from, to, 0};
        }
        w->registers |= 1u << i;
    }
    if (count) put("  memory at registers (0x20 before each address to 0x60 after):\n");
    static u8 data[0x400];
    for (u32 k = 0; k < count; k++) {
        const Window *w = &windows[k];
        for (int i = 0; i < 29; i++) {
            if (!(w->registers & (1u << i))) continue;
            const u64 value = strip(context->cpu_gprs[i].x);
            put("    x");
            if (i < 10) put("0");
            dec(i);
            put(" ");
            hex(value, 16);
            if (moduleOf(value) >= 0) {
                put(" ");
                location(value);
            }
            put("\n");
        }
        if (R_FAILED(svcReadDebugProcessMemory(data, debug, w->from, w->to - w->from))) {
            put("      unreadable\n");
            continue;
        }
        for (u64 at = w->from; at < w->to; at += 32) {
            put("      ");
            hex(at, 16);
            put(" ");
            const u32 n = w->to - at < 32 ? (u32)(w->to - at) : 32;
            for (u32 b = 0; b < n; b++) hex(data[at - w->from + b], 2);
            put("\n");
        }
    }
}

// One thread: in full (every register, the backtrace and the stack) for the faulting thread, briefly for the rest.
static void readThread(Handle debug, u64 thread, bool full) {
    static ThreadContext context;
    const Result rc = svcGetDebugThreadContext(&context, debug, thread, RegisterGroup_All);
    put("\nthread ");
    hex(thread, 16);
    if (thread == g_fault_thread) put(" (faulting)");
    put("\n");
    if (R_FAILED(rc)) {
        result("  context", rc);
        return;
    }
    if (full) {
        for (int i = 0; i < 29; i++) {
            put(i % 4 ? " " : "  ");
            put("x");
            if (i < 10) put("0");
            dec(i);
            put(" ");
            hex(context.cpu_gprs[i].x, 16);
            if (i % 4 == 3 || i == 28) put("\n");
        }
        put("  fp ");
        hex(context.fp, 16);
        put("  sp ");
        hex(context.sp, 16);
        put("  psr ");
        hex(context.psr, 8);
        put("  tpidr ");
        hex(context.tpidr, 16);
        put("\n");
    }
    put("  pc ");
    pcNamed(debug, context.pc.x);
    put("\n  lr ");
    locationNamed(debug, context.lr);
    put("\n");
    backtrace(debug, context.fp, "  backtrace:\n");
    if (full && g_handler.found) {
        put("  in the handler for svc 0x");
        hexShort(g_handler.svc);
        put(", called at ");
        locationNamed(debug, g_handler.site);
        put("\n  the game's lr ");
        locationNamed(debug, g_handler.lr);
        put("\n");
        backtrace(debug, g_handler.fp, "  the game's backtrace:\n");
    }
    if (full) {
        put("  at pc\n");
        putInstructions(debug, context.pc.x);
        put("  at lr\n");
        putInstructions(debug, context.lr);
        static u8 stack[0x400];
        if (R_SUCCEEDED(svcReadDebugProcessMemory(stack, debug, strip(context.sp), sizeof stack))) {
            put("  stack from sp:\n    ");
            bytes(stack, sizeof stack);
        }
        registerMemory(debug, &context);
    }
}

// Notes a thread's PC, LR and return addresses for naming; for the faulting thread, a system call handler's frame too.
static void gatherThread(Handle debug, u64 thread) {
    static ThreadContext context;
    if (R_FAILED(svcGetDebugThreadContext(&context, debug, thread, RegisterGroup_All))) return;
    want(context.pc.x);
    want(context.lr);
    backtrace(debug, context.fp, NULL);
    if (thread != g_fault_thread) return;
    findHandlerFrame(debug, context.sp);
    if (g_handler.found) {
        want(g_handler.site);
        want(g_handler.lr);
        backtrace(debug, g_handler.fp, NULL);
    }
}

static void readThreads(Handle debug) {
    if (g_fault_thread) gatherThread(debug, g_fault_thread);
    for (u32 t = 0; t < g_thread_count; t++)
        if (g_threads[t] != g_fault_thread) gatherThread(debug, g_threads[t]);
    resolveNames(debug);
    if (g_fault_thread) readThread(debug, g_fault_thread, true);
    for (u32 t = 0; t < g_thread_count; t++)
        if (g_threads[t] != g_fault_thread) readThread(debug, g_threads[t], false);
}

// ---- IPC ------------------------------------------------------------------------------------------------------------

static u64 serviceName(const char *name) {
    u64 encoded = 0;
    for (int i = 0; i < 8 && name[i]; i++) encoded |= (u64)(u8)name[i] << (8 * i);
    return encoded;
}

// Handles for pgl and erpt:c, through one sm: session that is closed again. INVALID_HANDLE for any it didn't get.
static void getServices(Handle *pgl, Handle *erpt) {
    *pgl = *erpt = INVALID_HANDLE;
    Handle sm_handle;
    if (R_FAILED(svcConnectToNamedPort(&sm_handle, "sm:"))) return;
    Service sm;
    serviceCreate(&sm, sm_handle);
    const u64 pid_placeholder = 0;
    if (R_SUCCEEDED(serviceDispatchIn(&sm, 0, pid_placeholder, .in_send_pid = true))) {  // RegisterClient
        const u64 names[2] = {serviceName("pgl"), serviceName("erpt:c")};
        Handle *outs[2] = {pgl, erpt};
        for (int i = 0; i < 2; i++)
            serviceDispatchIn(&sm, 1, names[i], .out_handle_attrs = {SfOutHandleAttr_HipcMove},
                              .out_handles = outs[i]);  // GetServiceHandle
    }
    serviceClose(&sm);
}

// pgl's TerminateProcess: TIPC command 1 with the process ID.
static Result terminate(Handle pgl, u64 process) {
    TipcService service;
    tipcCreate(&service, pgl);
    const Result rc = tipcDispatchIn(&service, 1, process);
    tipcClose(&service);
    return rc;
}

typedef struct {
    u8 id[0x14];
} AttachmentId;

typedef struct {
    u32 id, type, offset, size;
} Field;

typedef struct {
    u32 version, field_count, category, reserved;
    Field fields[20];
    u64 data;
    u32 data_free, data_size;
} Context;

_Static_assert(sizeof(Context) == 0x160, "an erpt context is 0x160 bytes");

static void report(Handle erpt_handle) {
    if (erpt_handle == INVALID_HANDLE) return;
    Service erpt;
    serviceCreate(&erpt, erpt_handle);

    static const char name[] = "lastlight-creport.txt";
    const u32 attachment_flags = 0x10000;
    AttachmentId attachment;
    Result rc = serviceDispatchInOut(&erpt, 15, attachment_flags, attachment,
                                     .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
                                                      SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                                     .buffers = {{name, sizeof name}, {g_text, g_length}});
    if (R_SUCCEEDED(rc)) {
        static const char code[] = "2999-0036";
        static Context context;
        context.field_count = 1;
        context.category = 1;
        context.fields[0] = (Field){10, 4, 0, sizeof code - 1};  // ErrorCode, a string
        context.data_size = sizeof code - 1;
        const struct {
            u32 type, result, flags;
        } in = {0, 0, 1};
        serviceDispatchIn(&erpt, 10, in,
                          .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
                                           SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
                                           SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                          .buffers = {{&context, sizeof context}, {code, sizeof code - 1},
                                      {&attachment, sizeof attachment}});
    }
    serviceClose(&erpt);
}

// ---- entry ----------------------------------------------------------------------------------------------------------

// The end of this module: its code, read-only data and data, which follow each other from its start.
static u64 moduleEnd(u64 self) {
    u64 end = self;
    for (u32 i = 0; i < g_region_count; i++)
        if (g_regions[i].addr == end && (g_regions[i].type == 3 || g_regions[i].type == 4))
            end = g_regions[i].addr + g_regions[i].size;
    return end;
}

void rtld_main(u8 *self, const u64 *dynamic, u64 x0, u64 x1) {
    relocate(self, dynamic);
    readOwnMap();
    put("lastlight-creport " LASTLIGHT_VERSION "\nx0 ");
    hex(x0, 16);
    put(" x1 ");
    hex(x1, 16);
    put("\n");
    const u64 process = findCrashedProcess((u64)self, moduleEnd((u64)self));
    if (process) {
        put("\ncrashed process ");
        dec(process);
        put("\n");
        Handle debug = INVALID_HANDLE;
        const Result rc = svcDebugActiveProcess(&debug, process);
        result("attach", rc);
        if (R_SUCCEEDED(rc)) {
            readEvents(debug);
            readMemory(debug, false);
            findModuleBases(debug);
            printModules(debug);
            readThreads(debug);
            readMemory(debug, true);
            result("\nclose", svcCloseHandle(debug));
        }
    } else {
        put("\ncreport's memory (address size type attr perm):\n");
        for (u32 i = 0; i < g_region_count; i++) {
            const MemoryInfo *r = &g_regions[i];
            hex(r->addr, 16);
            put(" ");
            hex(r->size, 10);
            put(" ");
            hex(r->type, 8);
            put(" ");
            hex(r->attr, 2);
            put(" ");
            hex(r->perm, 2);
            put("\n");
            // The start of the stack and thread-local regions, where launch arguments might be.
            if ((r->type == 0x0b || r->type == 0x0c) && (r->perm & Perm_R)) {
                put("  first ");
                bytes((const u8 *)r->addr, r->size < 0x100 ? (u32)r->size : 0x100);
                if (r->size > 0x100) {
                    put("  last ");
                    bytes((const u8 *)(r->addr + r->size - 0x100), 0x100);
                }
            }
        }
    }
    Handle pgl, erpt;
    getServices(&pgl, &erpt);
    put(pgl == INVALID_HANDLE ? "\npgl: not opened\n" : "\npgl: opened\n");
    put(process && g_terminate ? "will end process\n" : "process end not requested\n");
    report(erpt);

    if (pgl != INVALID_HANDLE) {
        if (process && g_terminate) terminate(pgl, process);
        else svcCloseHandle(pgl);
    }
}
