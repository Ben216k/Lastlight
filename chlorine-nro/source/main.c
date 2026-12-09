// Chlorine: shows the crash reports chlorine-creport files, and saves one to the SD card.
//
// chlorine-creport sends each crash as a chlorine-creport.txt attachment on an error report, and a screenshot when it
// took one. Chlorine reads only those two through erpt:r; a report's other attachments (the system's logs) are never
// opened.
//
// erpt:r: 0 a report object, 1 the manager, 2 an attachment object. The manager's 0 (u32 kind, out buffer) lists the
// reports, newest first, 0x70 bytes each after an 8-byte header (the ID at 4, the time written at 0x40); its 6 (report
// ID, out u32 count, out buffer) lists one report's attachments, 0x3C bytes each (the ID, u32 flags, u32 size at 0x18,
// the name at 0x1C). An attachment object: 0 (ID) opens it, 1 (out u32, out buffer) reads, 5 (out s64) is its size,
// 4 closes it.
#include <switch.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

#include "record.h"

#define LIST_SIZE 0x15E8
#define INFO_SIZE 0x70
#define ENTRY_SIZE 0x3C
#define MAX_REPORTS 64
#define MAX_RECORD (1u << 20)
#define MAX_LINES 256
#define ATTACHMENT "chlorine-creport.txt"
#define OLD_ATTACHMENT "lastlight-creport.txt"  // before 1.1.1
#define SCREENSHOT "screenshot"
#define FOLDER "sdmc:/chlorine"

// The console: 80 columns and 45 rows of 16-pixel characters.
#define COLUMNS 80
#define MARGIN 2
#define BODY_TOP 5
#define BODY_ROWS 36
#define STATUS_ROW 43
#define FOOTER_ROW 45

#define CYAN "\x1b[36m"
#define GREEN "\x1b[32m"
#define RED "\x1b[31m"
#define RESET "\x1b[0m"

typedef struct {
    u8 id[0x14];
} Id;

typedef struct {
    char *text;
    size_t length;
    s64 written;
    char game[64];
    char when[24];
    char file_time[24];
    Line *lines;
    int line_count;
    Id screenshot;
    bool has_screenshot;
} Report;

static Report g_reports[MAX_REPORTS];
static int g_report_count;
static char g_error[96];

// ---- erpt -----------------------------------------------------------------------------------------------------------

// Reads a whole attachment. NULL if any step fails.
static char *readAttachment(Service *erpt, const Id *id, size_t *out_length) {
    Service object;
    if (R_FAILED(serviceDispatch(erpt, 2, .out_num_objects = 1, .out_objects = &object))) return NULL;
    char *data = NULL;
    s64 size = 0;
    if (R_SUCCEEDED(serviceDispatchIn(&object, 0, *id)) && R_SUCCEEDED(serviceDispatchOut(&object, 5, size)) &&
        size > 0 && (u64)size <= MAX_RECORD && (data = malloc(size + 1))) {
        u64 have = 0;
        while (have < (u64)size) {
            u32 got = 0;
            const Result rc = serviceDispatchOut(&object, 1, got,
                                                 .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                                 .buffers = {{data + have, (u64)size - have}});
            if (R_FAILED(rc) || !got) break;
            have += got;
        }
        data[have] = 0;
        *out_length = have;
        if (have != (u64)size) {
            free(data);
            data = NULL;
        }
    }
    serviceDispatch(&object, 4);
    serviceClose(&object);
    return data;
}

// Reads a report's chlorine-creport.txt and notes its screenshot's ID. NULL if it has no record.
static char *readRecord(Service *erpt, Service *manager, const Id *report, size_t *length, Report *r) {
    static u8 list[0x1000];
    static const u32 sizes[] = {0x58 * 8, 0x1000};
    u32 count = 0, size = 0;
    for (unsigned k = 0; k < sizeof sizes / sizeof *sizes && !size; k++) {
        memset(list, 0, sizeof list);
        if (R_SUCCEEDED(serviceDispatchInOut(manager, 6, *report, count,
                                             .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                             .buffers = {{list, sizes[k]}})))
            size = sizes[k];
    }
    const u8 *record = NULL;
    r->has_screenshot = false;
    for (u32 i = 0; i < count && (i + 1) * ENTRY_SIZE <= size; i++) {
        const u8 *entry = list + i * ENTRY_SIZE;
        if (!memcmp(entry + 0x1C, ATTACHMENT, sizeof ATTACHMENT) ||
            !memcmp(entry + 0x1C, OLD_ATTACHMENT, sizeof OLD_ATTACHMENT)) {
            record = entry;
        } else if (!memcmp(entry + 0x1C, SCREENSHOT, sizeof SCREENSHOT)) {
            memcpy(r->screenshot.id, entry, sizeof r->screenshot.id);
            r->has_screenshot = true;
        }
    }
    if (!record) return NULL;
    Id id;
    memcpy(id.id, record, sizeof id.id);
    return readAttachment(erpt, &id, length);
}

// ---- what each report is --------------------------------------------------------------------------------------------

// A name in the console's font, which has ASCII only: Latin letters lose their accents, anything else is left out.
static void fold(const char *in, char *out, size_t size) {
    static const char latin[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    size_t n = 0;
    for (const u8 *p = (const u8 *)in; *p && n + 1 < size;) {
        if (*p < 0x80) {
            out[n++] = *p++;
        } else if (p[0] == 0xC3 && p[1] >= 0x80 && p[1] <= 0xBF) {
            out[n++] = latin[p[1] - 0x80];
            p += 2;
        } else {
            p++;
            while ((*p & 0xC0) == 0x80) p++;
        }
    }
    out[n] = 0;
}

// ---- the game's name --------------------------------------------------------------------------------------------
// From control.nacp in the game's control content, read through ncm and fsp-srv: control content isn't encrypted with a
// title key, so any installed game's opens from here. ns's control data calls fail from homebrew.

// Finds the control content's path and attributes for a program's application in the first storage that has it. The
// update's content meta comes first. A Switch 2 program ID (0x04 at the top) of a Switch 1 game is installed under the
// Switch 1 application (0x01). A program index other than 0, such as a Switch 2 Edition's, has its own control content.
static bool findControl(u64 program, char path[FS_MAX_PATH], u8 *attributes) {
    const u8 index = program & 0xFF;
    const u64 base = program - index;
    const u64 switch1 = (base >> 56) == 0x04 ? (base & 0x00FFFFFFFFFFFFFFull) | (0x01ull << 56) : 0;
    const u64 ids[] = {base | 0x800, base, switch1 ? switch1 | 0x800 : 0, switch1};
    const NcmStorageId storages[] = {NcmStorageId_BuiltInUser, NcmStorageId_SdCard, NcmStorageId_GameCard};
    for (unsigned s = 0; s < sizeof storages / sizeof *storages; s++) {
        NcmContentMetaDatabase db;
        if (R_FAILED(ncmOpenContentMetaDatabase(&db, storages[s]))) continue;
        NcmContentId content;
        bool found = false;
        for (unsigned i = 0; i < sizeof ids / sizeof *ids && !found; i++) {
            NcmContentMetaKey key;
            NcmContentInfo infos[16];
            s32 count = 0;
            if (!ids[i] || R_FAILED(ncmContentMetaDatabaseGetLatestContentMetaKey(&db, &key, ids[i])) ||
                R_FAILED(ncmContentMetaDatabaseListContentInfo(&db, &count, infos, 16, &key, 0)))
                continue;
            for (s32 k = 0; k < count && !found; k++) {
                if (infos[k].content_type != NcmContentType_Control || infos[k].id_offset != index) continue;
                content = infos[k].content_id;
                *attributes = infos[k].attr;
                found = true;
            }
        }
        ncmContentMetaDatabaseClose(&db);
        NcmContentStorage storage;
        if (found && R_SUCCEEDED(ncmOpenContentStorage(&storage, storages[s]))) {
            const Result rc = ncmContentStorageGetPath(&storage, path, FS_MAX_PATH, &content);
            ncmContentStorageClose(&storage);
            if (R_SUCCEEDED(rc)) return true;
        }
    }
    return false;
}

// control.nacp from a control content's RomFS: the header's tables, then the root directory's files, by name.
static bool readNacp(const char *path, u8 attributes, NacpStruct *out) {
    // OpenDataStorageByPath (fsp-srv 206): the attributes, the content's kind, then the path.
    const struct {
        u8 attributes, padding[3];
        u32 type;
    } in = {attributes, {0}, FsFileSystemType_ContentControl};
    char buffer[FS_MAX_PATH];
    snprintf(buffer, sizeof buffer, "%s", path);
    FsStorage storage;
    Service *fsp = fsGetServiceSession();
    serviceAssumeDomain(fsp);  // as libnx's own fs calls do: the session is a domain
    if (R_FAILED(serviceDispatchIn(fsp, 206, in, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
                                   .buffers = {{buffer, sizeof buffer}}, .out_num_objects = 1,
                                   .out_objects = &storage.s)))
        return false;
    // The RomFS header: u64 header size, then offset and size of the directory hash table, directory table, file hash
    // table and file table, then the data's offset.
    u64 header[10];
    bool ok = false;
    if (R_SUCCEEDED(fsStorageRead(&storage, 0, header, sizeof header)) && header[0] == 0x50 && header[8] <= 0x10000) {
        const u64 files_at = header[7], files_size = header[8], data_at = header[9];
        u8 root[0x18], *files = malloc(files_size ? files_size : 1);
        // The root directory entry: parent, sibling, first child, first file, hash, name length.
        if (files && R_SUCCEEDED(fsStorageRead(&storage, header[3], root, sizeof root)) &&
            R_SUCCEEDED(fsStorageRead(&storage, files_at, files, files_size))) {
            u32 file;
            memcpy(&file, root + 12, 4);
            // A file entry: parent, sibling, data offset (u64), data size (u64), hash, name length, then the name.
            for (int guard = 0; file != 0xFFFFFFFF && file + 0x20 <= files_size && guard < 256; guard++) {
                const u8 *e = files + file;
                u32 sibling, name_length;
                u64 offset, size;
                memcpy(&sibling, e + 4, 4);
                memcpy(&offset, e + 8, 8);
                memcpy(&size, e + 16, 8);
                memcpy(&name_length, e + 28, 4);
                if (name_length == 12 && file + 0x20 + 12 <= files_size && !memcmp(e + 0x20, "control.nacp", 12)) {
                    ok = size >= sizeof *out &&
                         R_SUCCEEDED(fsStorageRead(&storage, data_at + offset, out, sizeof *out));
                    break;
                }
                file = sibling;
            }
        }
        free(files);
    }
    fsStorageClose(&storage);
    return ok;
}

// A name from control.nacp: the system language's, or the first there is. Newer games keep the names deflated
// (TitlesDataFormat 1): a u16 size, then raw DEFLATE of 32 language entries.
static bool nacpName(NacpStruct *nacp, char *out, size_t size) {
    if (nacp->titles_data_format == 1) {
        static NacpLanguageEntry entries[32];
        memset(entries, 0, sizeof entries);
        z_stream z = {0};
        z.next_in = nacp->lang_data.compressed_data.buffer;
        z.avail_in = nacp->lang_data.compressed_data.buffer_size;
        z.next_out = (Bytef *)entries;
        z.avail_out = sizeof entries;
        int rc = inflateInit2(&z, -15);
        if (rc == Z_OK) rc = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        if (rc != Z_STREAM_END) return false;
        for (int i = 0; i < 32; i++)
            if (entries[i].name[0]) return fold(entries[i].name, out, size), out[0] != 0;
        return false;
    }
    NacpLanguageEntry *entry = NULL;
    if (R_SUCCEEDED(nacpGetLanguageEntry(nacp, &entry)) && entry && entry->name[0])
        return fold(entry->name, out, size), out[0] != 0;
    for (int i = 0; i < 16; i++)
        if (nacp->lang_data.lang[i].name[0]) return fold(nacp->lang_data.lang[i].name, out, size), out[0] != 0;
    return false;
}

// The game's name, or its program ID when it can't be read. For a game a loader ran inside another game's process,
// it's the name of the game whose process it was.
static void gameName(u64 program, char *out, size_t size) {
    static NacpStruct nacp;
    char path[FS_MAX_PATH] = {0};
    u8 attributes = 0;
    if (!program || !findControl(program, path, &attributes) || !readNacp(path, attributes, &nacp) ||
        !nacpName(&nacp, out, size))
        snprintf(out, size, "%016lX", program);
}

static void times(s64 written, char *when, size_t when_size, char *file, size_t file_size) {
    TimeCalendarTime t;
    TimeCalendarAdditionalInfo info;
    if (R_FAILED(timeToCalendarTimeWithMyRule(written, &t, &info))) {
        snprintf(when, when_size, "?");
        snprintf(file, file_size, "%lld", (long long)written);
        return;
    }
    snprintf(when, when_size, "%04u-%02u-%02u %02u:%02u", t.year, t.month, t.day, t.hour, t.minute);
    snprintf(file, file_size, "%04u-%02u-%02u %02u-%02u-%02u", t.year, t.month, t.day, t.hour, t.minute, t.second);
}

static void loadReports(void) {
    Service erpt, manager;
    Result rc = smGetService(&erpt, "erpt:r");
    if (R_FAILED(rc)) {
        snprintf(g_error, sizeof g_error, "Couldn't open the error reports (erpt:r %08X).", rc);
        return;
    }
    rc = serviceDispatch(&erpt, 1, .out_num_objects = 1, .out_objects = &manager);
    if (R_FAILED(rc)) {
        snprintf(g_error, sizeof g_error, "Couldn't open the error reports (manager %08X).", rc);
        serviceClose(&erpt);
        return;
    }
    static u8 list[LIST_SIZE];
    const u32 kind = 2;
    rc = serviceDispatchIn(&manager, 0, kind, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                           .buffers = {{list, sizeof list}});
    if (R_FAILED(rc)) snprintf(g_error, sizeof g_error, "Couldn't list the error reports (%08X).", rc);
    const u32 total = R_SUCCEEDED(rc) ? *(const u32 *)list : 0;
    for (u32 i = 0; i < total && 8 + (i + 1) * INFO_SIZE <= LIST_SIZE && g_report_count < MAX_REPORTS; i++) {
        const u8 *info = list + 8 + i * INFO_SIZE;
        Id id;
        memcpy(id.id, info + 4, sizeof id.id);
        Report *r = &g_reports[g_report_count];
        if (!(r->text = readRecord(&erpt, &manager, &id, &r->length, r))) continue;
        memcpy(&r->written, info + 0x40, sizeof r->written);
        const RecordInfo record = recordInfo(r->text, r->length);
        gameName(record.program, r->game, sizeof r->game);
        times(r->written, r->when, sizeof r->when, r->file_time, sizeof r->file_time);
        r->lines = malloc(MAX_LINES * sizeof *r->lines);
        r->line_count = r->lines ? recordLines(r->text, r->length, r->lines, MAX_LINES) : 0;
        g_report_count++;
    }
    serviceClose(&manager);
    serviceClose(&erpt);
}

// ---- saving ---------------------------------------------------------------------------------------------------------

// The report's screenshot to <path> with .jpg in place of .txt. False if it has none or it couldn't be written.
static bool saveScreenshot(const Report *r, const char *path) {
    if (!r->has_screenshot) return false;
    Service erpt;
    if (R_FAILED(smGetService(&erpt, "erpt:r"))) return false;
    size_t length = 0;
    char *jpeg = readAttachment(&erpt, &r->screenshot, &length);
    serviceClose(&erpt);
    if (!jpeg) return false;
    char jpg[160];
    snprintf(jpg, sizeof jpg, "%.*s.jpg", (int)strlen(path) - 4, path);
    FILE *f = fopen(jpg, "wb");
    bool ok = f && fwrite(jpeg, 1, length, f) == length;
    if (f && fclose(f)) ok = false;
    free(jpeg);
    return ok;
}

// Writes the whole record to sdmc:/chlorine/<time> <game>.txt, with function names demangled, and the screenshot next
// to it as .jpg. The record's path, or NULL.
static const char *save(const Report *r, bool *with_screenshot) {
    static char path[160];
    char game[64];
    snprintf(game, sizeof game, "%s", r->game);
    for (char *c = game; *c; c++)
        if (strchr("\\/:*?\"<>|", *c)) *c = '-';
    mkdir(FOLDER, 0777);
    snprintf(path, sizeof path, FOLDER "/%s %s.txt", r->file_time, game);
    FILE *f = fopen(path, "wb");
    if (!f) return NULL;
    const bool ok = recordWrite(f, r->text, r->length);
    if (fclose(f) || !ok) return NULL;
    *with_screenshot = saveScreenshot(r, path);
    return path;
}

// ---- screen ---------------------------------------------------------------------------------------------------------

static void at(int row, int column) { printf("\x1b[%d;%dH", row, column + 1); }

static void draw(int current, int scroll, const char *status, bool status_ok) {
    printf("\x1b[2J");
    at(2, MARGIN);
    printf(CYAN "Chlorine v" CHLORINE_VERSION RESET);
    if (g_error[0]) {
        at(3, MARGIN);
        printf(RED "%s" RESET, g_error);
    }
    const Report *r = g_report_count ? &g_reports[current] : NULL;
    if (!r) {
        if (!g_error[0]) {
            at(3, MARGIN);
            printf("No crash reports.");
        }
    } else {
        at(3, MARGIN);
        printf("%s  %s", r->game, r->when);
        for (int i = 0; i < BODY_ROWS && scroll + i < r->line_count; i++) {
            const Line *line = &r->lines[scroll + i];
            at(BODY_TOP + i, MARGIN);
            printf(line->kind == LINE_HEADING ? CYAN "%s" RESET : "%s", line->text);
        }
    }
    if (status[0]) {
        at(STATUS_ROW, MARGIN);
        printf(status_ok ? GREEN "%.76s" RESET : RED "%.76s" RESET, status);
    }
    at(FOOTER_ROW, MARGIN);
    if (r) {
        printf("(A) Save to SD   (L/R) Switch Report (%d/%d)", current + 1, g_report_count);
        if (r->line_count > BODY_ROWS) printf("   (Up/Down) Scroll");
    }
    at(FOOTER_ROW, COLUMNS - MARGIN - 8);
    printf("(+) Quit");
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    at(2, MARGIN);
    printf(CYAN "Chlorine v" CHLORINE_VERSION RESET);
    at(3, MARGIN);
    printf("Reading crash reports...");
    consoleUpdate(NULL);

    const bool ncm = R_SUCCEEDED(ncmInitialize());
    const bool time = R_SUCCEEDED(timeInitialize());
    loadReports();
    if (time) timeExit();
    if (ncm) ncmExit();

    int current = 0, scroll = 0, held = 0;
    char status[160] = "";
    bool status_ok = true, dirty = true;
    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 down = padGetButtonsDown(&pad), now = padGetButtons(&pad);
        if (down & HidNpadButton_Plus) break;
        const Report *r = g_report_count ? &g_reports[current] : NULL;
        const int max_scroll = r && r->line_count > BODY_ROWS ? r->line_count - BODY_ROWS : 0;
        // Up and Down scroll a line at a time, and keep scrolling while held.
        int step = 0;
        if (now & (HidNpadButton_AnyUp | HidNpadButton_AnyDown)) {
            if (held == 0 || (held > 20 && held % 3 == 0)) step = (now & HidNpadButton_AnyUp) ? -1 : 1;
            held++;
        } else {
            held = 0;
        }
        if (step && scroll + step >= 0 && scroll + step <= max_scroll) {
            scroll += step;
            dirty = true;
        }
        if (r && (down & (HidNpadButton_L | HidNpadButton_R))) {
            current = (current + ((down & HidNpadButton_R) ? 1 : g_report_count - 1)) % g_report_count;
            scroll = 0;
            status[0] = 0;
            dirty = true;
        }
        if (r && (down & HidNpadButton_A)) {
            bool with_screenshot = false;
            const char *path = save(r, &with_screenshot);
            status_ok = path != NULL;
            snprintf(status, sizeof status, path ? "Saved to %s%s" : "Couldn't save to " FOLDER, path,
                     with_screenshot ? " (and .jpg)" : "");
            dirty = true;
        }
        if (dirty) {
            draw(current, scroll, status, status_ok);
            dirty = false;
        }
        consoleUpdate(NULL);
    }

    for (int i = 0; i < g_report_count; i++) {
        free(g_reports[i].text);
        free(g_reports[i].lines);
    }
    consoleExit(NULL);
    return 0;
}
