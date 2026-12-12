// Reading a chlorine-creport record into what Chlorine shows: the crash, the faulting thread and the modules.
#include "record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *__cxa_demangle(const char *mangled, char *buffer, size_t *length, int *status);

#define MAX_MODULES 32

typedef struct {
    char name[24];
    char build[17];
} Module;

typedef struct {
    const char *text;
    size_t length;
    size_t at;
} Reader;

// The next line of the record, without its newline, into `out`. False at the end.
static bool nextLine(Reader *r, char *out, size_t size) {
    if (r->at >= r->length) return false;
    size_t n = 0;
    while (r->at < r->length && r->text[r->at] != '\n') {
        if (n + 1 < size) out[n++] = r->text[r->at];
        r->at++;
    }
    r->at++;
    out[n] = 0;
    return true;
}

static bool startsWith(const char *s, const char *prefix) { return !strncmp(s, prefix, strlen(prefix)); }

// ---- modules --------------------------------------------------------------------------------------------------------

// A module's name as shown: its SONAME or build path without the folder and the extension (nnSdk.nss: "nnSdk").
static void shortName(const char *name, char *out, size_t size) {
    const char *slash = strrchr(name, '/');
    if (slash) name = slash + 1;
    snprintf(out, size, "%s", name);
    char *dot = strrchr(out, '.');
    if (dot && (!strcmp(dot, ".nss") || !strcmp(dot, ".nso") || !strcmp(dot, ".so"))) *dot = 0;
}

// "  m2 0000000008161000-000000000e541000 [header page 0000000008160000] main build 58db99ad…"
static void readModule(const char *line, Module *modules, int *count) {
    unsigned index;
    if (sscanf(line, "  m%u ", &index) != 1 || index >= MAX_MODULES) return;
    Module *m = &modules[index];
    snprintf(m->name, sizeof m->name, "m%u", index);
    m->build[0] = 0;
    char copy[512];
    snprintf(copy, sizeof copy, "%s", line);
    char *save = NULL;
    strtok_r(copy, " ", &save);  // m<N>
    strtok_r(NULL, " ", &save);  // the range
    for (char *word = strtok_r(NULL, " ", &save); word; word = strtok_r(NULL, " ", &save)) {
        if (!strcmp(word, "[header")) {
            strtok_r(NULL, " ", &save);  // page
            strtok_r(NULL, " ", &save);  // its address]
        } else if (!strcmp(word, "build")) {
            const char *id = strtok_r(NULL, " ", &save);
            if (id) snprintf(m->build, sizeof m->build, "%.16s", id);
        } else {
            shortName(word, m->name, sizeof m->name);
        }
    }
    if ((int)index >= *count) *count = index + 1;
}

// ---- addresses and names --------------------------------------------------------------------------------------------

// A demangled name without its parameters: "nn::init::Start(unsigned long, …)" is "nn::init::Start".
static void dropParameters(char *name) {
    int depth = 0;
    for (char *c = name; *c; c++) {
        if (*c == '<') depth++;
        else if (*c == '>' && depth) depth--;
        else if (*c == '(' && !depth) {
            if (c - name >= 8 && !strncmp(c - 8, "operator", 8) && c[1] == ')') {
                c++;  // operator()
            } else if (startsWith(c, "(anonymous namespace)")) {
                c += strlen("(anonymous namespace)") - 1;
            } else {
                *c = 0;
                return;
            }
        }
    }
}

// What follows an address in the record, as shown: "nn::init::Start+0x58" for "_ZN2nn4init5StartE…+0x58",
// "after nn::os::…::CreateThread" when it's past that function's end, "svc 0x18" as it is.
// Names in a saved file are demangled already.
static void describe(const char *rest, char *out, size_t size) {
    out[0] = 0;
    while (*rest == ' ') rest++;
    if (!*rest) return;
    if (startsWith(rest, "svc ")) {
        snprintf(out, size, "%s", rest);
        return;
    }
    char symbol[1024];
    snprintf(symbol, sizeof symbol, "%s", rest);
    const bool past = strstr(symbol, " (past its end)") != NULL;
    char *offset = strstr(symbol, "+0x");
    if (offset) *offset++ = 0;
    char *space = strchr(offset ? offset : symbol, ' ');
    if (space) *space = 0;
    int status = -1;
    char *demangled = symbol[0] == '_' && symbol[1] == 'Z' ? __cxa_demangle(symbol, NULL, NULL, &status) : NULL;
    char name[1024];
    snprintf(name, sizeof name, "%s", status == 0 && demangled ? demangled : symbol);
    free(demangled);
    dropParameters(name);
    if (past) snprintf(out, size, "after %s", name);
    else snprintf(out, size, "%s%s%s", name, offset ? "+" : "", offset ? offset : "");
}

// An address as "<module>+<offset>" from the record's "m<N>+<offset>", then what follows it. `rest` gets what follows.
static void location(const char *text, const Module *modules, int count, char *out, size_t size, const char **rest) {
    unsigned index;
    int used = 0;
    char offset[24];
    if (sscanf(text, "m%u+%23[0-9a-f]%n", &index, offset, &used) == 2 && (int)index < count) {
        snprintf(out, size, "%s+%s", modules[index].name, offset);
    } else if (sscanf(text, "m%u.header+%23[0-9a-f]%n", &index, offset, &used) == 2 && (int)index < count) {
        snprintf(out, size, "%s:header+%s", modules[index].name, offset);
    } else {
        used = 0;
        while (text[used] && text[used] != ' ') used++;
        snprintf(out, size, "%.*s", used, text);
    }
    if (rest) *rest = text + used;
}

// ---- lines ----------------------------------------------------------------------------------------------------------

typedef struct {
    Line *lines;
    int count, max;
} Output;

static void emit(Output *o, LineKind kind, const char *text) {
    if (o->count >= o->max) return;
    Line *line = &o->lines[o->count++];
    line->kind = kind;
    const size_t n = strlen(text);
    if (n <= LINE_WIDTH) {
        memcpy(line->text, text, n + 1);
    } else {
        memcpy(line->text, text, LINE_WIDTH - 3);
        memcpy(line->text + LINE_WIDTH - 3, "...", 4);
    }
}

// "<label><address>  <what's there>"
static void emitAddress(Output *o, const char *label, const char *text, const Module *modules, int count) {
    char where[64], what[256], line[512];
    const char *rest;
    location(text, modules, count, where, sizeof where, &rest);
    describe(rest, what, sizeof what);
    snprintf(line, sizeof line, "%s%-16s%s", label, where, what);
    emit(o, LINE_TEXT, line);
}

static const char *exceptionName(unsigned type) {
    switch (type) {
    case 0: return "Undefined instruction";
    case 1: return "Instruction abort";
    case 2: return "Data abort";
    case 3: return "Alignment fault";
    case 5: return "Breakpoint";
    case 6: return "User break";
    case 8: return "Undefined system call";
    case 9: return "Memory system error";
    default: return "Exception";
    }
}

// The error code the report was filed with: "  error code 2168-0002".
static void emitErrorCode(Output *o, const char *record, size_t length) {
    Reader r = {record, length, 0};
    char line[512];
    while (nextLine(&r, line, sizeof line)) {
        if (!startsWith(line, "  error code ")) continue;
        char text[64];
        snprintf(text, sizeof text, "Error code %.9s", line + strlen("  error code "));
        emit(o, LINE_TEXT, text);
        return;
    }
}

// The exception event of the faulting thread: "  type 4 … thread <ID> exception <type> (…) at <address> svc 0x60" or
// "… detail <value>".
static void emitException(Output *o, const char *record, size_t length, const char *thread) {
    Reader r = {record, length, 0};
    char line[512], needle[48];
    snprintf(needle, sizeof needle, "thread %s exception ", thread);
    while (nextLine(&r, line, sizeof line)) {
        const char *at = strstr(line, needle);
        if (!startsWith(line, "  type 4 ") || !at) continue;
        unsigned type = 0;
        sscanf(at + strlen(needle), "%u", &type);
        unsigned long long address = 0, detail = 0;
        unsigned svc = 0;
        const char *a = strstr(line, " at ");
        if (a) sscanf(a + 4, "%llx", &address);
        const char *d = strstr(line, " detail ");
        if (d) sscanf(d + 8, "%llx", &detail);
        const char *s = strstr(line, " svc 0x");
        if (s) sscanf(s + 7, "%x", &svc);
        char text[128];
        if (type == 8) snprintf(text, sizeof text, "%s  svc 0x%x", exceptionName(type), svc);
        else if (type >= 1 && type <= 3) snprintf(text, sizeof text, "%s  address %016llx", exceptionName(type), address);
        else if (type == 0) snprintf(text, sizeof text, "%s  instruction %08llx", exceptionName(type), detail & 0xffffffffull);
        else snprintf(text, sizeof text, "%s", exceptionName(type));
        emit(o, LINE_HEADING, text);
        emitErrorCode(o, record, length);
        return;
    }
    emit(o, LINE_HEADING, "No exception recorded");
    emitErrorCode(o, record, length);
}

static void emitFrame(Output *o, const char *line, const Module *modules, int count) {
    emitAddress(o, "  ", line + 4, modules, count);
}

RecordInfo recordInfo(const char *record, size_t length) {
    RecordInfo info = {0};
    Reader r = {record, length, 0};
    char line[512];
    while (nextLine(&r, line, sizeof line)) {
        const char *program = strstr(line, " program ");
        if (startsWith(line, "  type 0 ") && program) {
            info.program = strtoull(program + 9, NULL, 16);
            break;
        }
    }
    return info;
}

int recordLines(const char *record, size_t length, Line *out, int max) {
    Output o = {out, 0, max};
    Module modules[MAX_MODULES];
    int count = 0;
    char line[1024], thread[17] = {0};

    // The modules and the faulting thread's ID.
    Reader r = {record, length, 0};
    bool in_modules = false;
    while (nextLine(&r, line, sizeof line)) {
        if (startsWith(line, "modules")) in_modules = true;
        else if (in_modules && startsWith(line, "  m")) readModule(line, modules, &count);
        else if (in_modules) in_modules = false;
        if (startsWith(line, "thread ") && strstr(line, "(faulting)")) {
            snprintf(thread, sizeof thread, "%.16s", line + 7);
            break;
        }
    }
    if (!thread[0]) {
        emit(&o, LINE_HEADING, "No faulting thread recorded");
        return o.count;
    }
    emitException(&o, record, length, thread);

    // The faulting thread: PC, LR, a system call handler's frame if there is one, and the backtraces.
    Line backtrace[64], game[64];
    Output frames = {backtrace, 0, 64}, game_frames = {game, 0, 64};
    Output *current = NULL;
    while (nextLine(&r, line, sizeof line)) {
        if (startsWith(line, "thread ")) break;
        if (current && startsWith(line, "    ")) {
            emitFrame(current, line, modules, count);
            continue;
        }
        current = NULL;
        if (startsWith(line, "  pc ")) {
            emitAddress(&o, "PC  ", line + 5, modules, count);
        } else if (startsWith(line, "  lr ")) {
            emitAddress(&o, "LR  ", line + 5, modules, count);
        } else if (startsWith(line, "  backtrace:")) {
            current = &frames;
        } else if (startsWith(line, "  the game's backtrace:")) {
            current = &game_frames;
        } else if (startsWith(line, "  in the handler for svc ")) {
            // "  in the handler for svc 0x60, called at m2+1001100 <name>"
            unsigned svc = 0;
            sscanf(line + strlen("  in the handler for svc "), "%x", &svc);
            const char *called = strstr(line, " called at ");
            emit(&o, LINE_TEXT, "");
            char label[32];
            snprintf(label, sizeof label, "Game svc 0x%x at ", svc);
            if (called) emitAddress(&o, label, called + 11, modules, count);
        } else if (startsWith(line, "  the game's lr ")) {
            emitAddress(&o, "Game LR  ", line + strlen("  the game's lr "), modules, count);
        }
    }

    emit(&o, LINE_TEXT, "");
    emit(&o, LINE_HEADING, "Backtrace");
    for (int i = 0; i < frames.count; i++) emit(&o, LINE_TEXT, backtrace[i].text);
    if (game_frames.count) {
        emit(&o, LINE_TEXT, "");
        emit(&o, LINE_HEADING, "Game backtrace");
        for (int i = 0; i < game_frames.count; i++) emit(&o, LINE_TEXT, game[i].text);
    }

    emit(&o, LINE_TEXT, "");
    emit(&o, LINE_HEADING, "Modules");
    for (int i = 0; i < count; i++) {
        char text[64];
        snprintf(text, sizeof text, "  %-16s%s", modules[i].name, modules[i].build[0] ? modules[i].build : "-");
        emit(&o, LINE_TEXT, text);
    }
    return o.count;
}

// ---- saving ---------------------------------------------------------------------------------------------------------

bool recordWrite(FILE *f, const char *record, size_t length) {
    size_t i = 0;
    while (i < length) {
        const bool word_start = i == 0 || record[i - 1] == ' ' || record[i - 1] == '\n';
        if (!(word_start && i + 1 < length && record[i] == '_' && record[i + 1] == 'Z')) {
            if (fputc(record[i++], f) == EOF) return false;
            continue;
        }
        // "<mangled>+0x<offset>": the name ends at the '+', which a mangled name doesn't contain.
        size_t end = i;
        while (end < length && record[end] != '+' && record[end] != ' ' && record[end] != '\n') end++;
        char symbol[512];
        const size_t n = end - i < sizeof symbol ? end - i : sizeof symbol - 1;
        memcpy(symbol, record + i, n);
        symbol[n] = 0;
        int status = -1;
        char *demangled = n == end - i ? __cxa_demangle(symbol, NULL, NULL, &status) : NULL;
        const bool ok = status == 0 && demangled ? fputs(demangled, f) != EOF
                                                 : fwrite(record + i, 1, end - i, f) == end - i;
        free(demangled);
        if (!ok) return false;
        i = end;
    }
    return true;
}

// ---- saved files ----------------------------------------------------------------------------------------------------

bool recordIs(const char *text) {
    return startsWith(text, "chlorine-creport ") || startsWith(text, "lastlight-creport ");
}

// The length of the part before the crash. Without a crash, that's the whole text.
static size_t beforeCrash(const char *text, size_t length) {
    const char *end = strstr(text, "\ncrash: ");
    if (!end) end = strstr(text, "\nthread ");
    return end ? (size_t)(end - text) : length;
}

RecordCopy recordCompare(const char *record, size_t length, const char *file, size_t file_length) {
    const size_t n = beforeCrash(record, length);
    if (beforeCrash(file, file_length) != n || memcmp(record, file, n)) return COPY_NONE;
    const size_t tail = length < 32 ? length : 32;
    const bool whole = file_length >= tail && !memcmp(record + length - tail, file + file_length - tail, tail);
    return whole ? COPY_WHOLE : COPY_PARTIAL;
}
