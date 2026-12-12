// Reads and deletes the reports in the console's error log.
//
// chlorine-creport files each crash as an error report with a chlorine-creport.txt attachment, and sometimes a
// screenshot. A report's other attachments are the system's logs, which are never opened.
//
// erpt:r (23.0.1):
//   1  opens the manager
//   2  opens an attachment object
// The manager:
//   0  lists the reports, newest first: in u32 kind, out buffer. Each is 0x70 bytes after an 8-byte header: the ID at 4,
//      the time written at 0x40
//   2  deletes every report on the console. Never send it
//   3  deletes one report and its attachments: in the report ID
//   6  lists a report's attachments: in the report ID, out u32 count, out buffer. Each is 0x3C bytes: the ID, u32 flags,
//      u32 size at 0x18, the name at 0x1C
// An attachment object:
//   0  opens an attachment: in its ID
//   1  reads: out u32 bytes read, out buffer
//   4  closes it
//   5  gets its size: out s64
#include <switch.h>

#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "reports.h"

#define LIST_SIZE 0x15E8
#define INFO_SIZE 0x70
#define ENTRY_SIZE 0x3C
#define MAX_RECORD (1u << 20)
#define MANAGER_LIST 0
#define MANAGER_DELETE 3
#define MANAGER_ATTACHMENTS 6
#define ATTACHMENT "chlorine-creport.txt"
#define OLD_ATTACHMENT "lastlight-creport.txt"  // before 1.1.1
#define SCREENSHOT "screenshot"

char g_error[96];

// ---- requests -------------------------------------------------------------------------------------------------------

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
        if (R_SUCCEEDED(serviceDispatchInOut(manager, MANAGER_ATTACHMENTS, *report, count,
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

static Result openManager(Service *erpt, Service *manager) {
    Result rc = smGetService(erpt, "erpt:r");
    if (R_FAILED(rc)) return rc;
    rc = serviceDispatch(erpt, 1, .out_num_objects = 1, .out_objects = manager);
    if (R_FAILED(rc)) serviceClose(erpt);
    return rc;
}

// Points `infos` at the report list. The next call overwrites it.
static Result listReports(Service *manager, const u8 **infos, u32 *count) {
    static u8 list[LIST_SIZE];
    const u32 kind = 2;
    const Result rc = serviceDispatchIn(manager, MANAGER_LIST, kind,
                                        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_Out},
                                        .buffers = {{list, sizeof list}});
    const u32 most = (LIST_SIZE - 8) / INFO_SIZE;
    *infos = list + 8;
    *count = R_FAILED(rc) ? 0 : *(const u32 *)list;
    if (*count > most) *count = most;
    return rc;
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

// ---- loading and deleting -------------------------------------------------------------------------------------------

void loadConsole(void) {
    Service erpt, manager;
    Result rc = openManager(&erpt, &manager);
    if (R_FAILED(rc)) {
        snprintf(g_error, sizeof g_error, "Couldn't open the error reports (%08X).", rc);
        return;
    }
    const u8 *infos;
    u32 count;
    rc = listReports(&manager, &infos, &count);
    if (R_FAILED(rc)) snprintf(g_error, sizeof g_error, "Couldn't list the error reports (%08X).", rc);
    for (u32 i = 0; i < count; i++) {
        const u8 *info = infos + i * INFO_SIZE;
        Report r = {.on_console = true};
        memcpy(r.id.id, info + 4, sizeof r.id.id);
        if (!(r.text = readRecord(&erpt, &manager, &r.id, &r.length, &r))) continue;
        s64 written;
        memcpy(&written, info + 0x40, sizeof written);
        gameName(recordInfo(r.text, r.length).program, r.game, sizeof r.game);
        times(written, r.when, sizeof r.when, r.file_time, sizeof r.file_time);
        addReport(&r);
    }
    serviceClose(&manager);
    serviceClose(&erpt);
}

bool deleteFromConsole(Report *report, uint32_t *rc) {
    Service erpt, manager;
    if (R_FAILED(*rc = openManager(&erpt, &manager))) return false;
    *rc = serviceDispatchIn(&manager, MANAGER_DELETE, report->id);
    const u8 *infos;
    u32 count;
    if (R_SUCCEEDED(listReports(&manager, &infos, &count))) {
        for (int i = 0; i < g_report_count; i++) {
            Report *r = &g_reports[i];
            bool listed = false;
            for (u32 k = 0; k < count && !listed; k++)
                listed = !memcmp(infos + k * INFO_SIZE + 4, r->id.id, sizeof r->id.id);
            if (!listed) r->on_console = false;
        }
    } else if (R_SUCCEEDED(*rc)) {
        report->on_console = false;
    }
    serviceClose(&manager);
    serviceClose(&erpt);
    return !report->on_console;
}

char *consoleScreenshot(const Report *report, size_t *length) {
    Service erpt;
    if (R_FAILED(smGetService(&erpt, "erpt:r"))) return NULL;
    char *jpeg = readAttachment(&erpt, &report->screenshot, length);
    serviceClose(&erpt);
    return jpeg;
}
