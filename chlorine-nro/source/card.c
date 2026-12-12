// Keeps the list of reports and handles the ones on the SD card.
#include "reports.h"

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define MAX_FILE (4l << 20)
#define MAX_LINES 256

Report *g_reports;
int g_report_count;

// ---- the list -------------------------------------------------------------------------------------------------------

void addReport(const Report *report) {
    Report *grown = realloc(g_reports, (g_report_count + 1) * sizeof *grown);
    if (!grown) {
        free(report->text);
        return;
    }
    g_reports = grown;
    int at = 0;
    while (at < g_report_count && strcmp(g_reports[at].file_time, report->file_time) >= 0) at++;
    memmove(&g_reports[at + 1], &g_reports[at], (g_report_count - at) * sizeof *g_reports);
    g_report_count++;
    Report *r = &g_reports[at];
    *r = *report;
    r->lines = malloc(MAX_LINES * sizeof *r->lines);
    r->line_count = r->lines ? recordLines(r->text, r->length, r->lines, MAX_LINES) : 0;
}

void dropDeleted(void) {
    int kept = 0;
    for (int i = 0; i < g_report_count; i++) {
        Report *r = &g_reports[i];
        if (r->on_console || r->path[0]) {
            if (kept != i) g_reports[kept] = *r;
            kept++;
        } else {
            free(r->text);
            free(r->lines);
        }
    }
    g_report_count = kept;
}

void freeReports(void) {
    for (int i = 0; i < g_report_count; i++) {
        free(g_reports[i].text);
        free(g_reports[i].lines);
    }
    free(g_reports);
    g_reports = NULL;
    g_report_count = 0;
}

void fold(const char *in, char *out, size_t size) {
    static const char latin[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)in; *p && n + 1 < size;) {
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

// ---- reading --------------------------------------------------------------------------------------------------------

static char *readFile(const char *path, size_t *length) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *text = NULL;
    long size = 0;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) > 0 && size <= MAX_FILE && !fseek(f, 0, SEEK_SET) &&
        (text = malloc(size + 1))) {
        if (fread(text, 1, size, f) == (size_t)size) {
            text[size] = 0;
            *length = size;
        } else {
            free(text);
            text = NULL;
        }
    }
    fclose(f);
    return text;
}

// Reads the time and game from a name saveToCard gave. A renamed file shows its whole name and no time.
static void readName(const char *name, Report *r) {
    static const char form[] = "0000-00-00 00-00-00 ";
    bool ours = strlen(name) > strlen(form) + strlen(".txt");
    for (int i = 0; ours && form[i]; i++) ours = form[i] == '0' ? isdigit((unsigned char)name[i]) : name[i] == form[i];
    if (ours) {
        snprintf(r->file_time, sizeof r->file_time, "%.19s", name);
        snprintf(r->when, sizeof r->when, "%.10s %.2s:%.2s", name, name + 11, name + 14);
        name += strlen(form);
    }
    char game[256];
    snprintf(game, sizeof game, "%.*s", (int)strlen(name) - 4, name);
    fold(game, r->game, sizeof r->game);
}

void loadCard(void) {
    DIR *folder = opendir(FOLDER);
    if (!folder) return;
    for (struct dirent *e; (e = readdir(folder));) {
        const size_t n = strlen(e->d_name);
        if (n < 5 || strcasecmp(e->d_name + n - 4, ".txt")) continue;
        Report r = {0};
        if ((size_t)snprintf(r.path, sizeof r.path, FOLDER "/%s", e->d_name) >= sizeof r.path) continue;
        if (!(r.text = readFile(r.path, &r.length))) continue;
        bool listed = !recordIs(r.text);
        for (int i = 0; i < g_report_count && !listed; i++) {
            Report *other = &g_reports[i];
            if (!other->on_console || other->path[0]) continue;
            const RecordCopy copy = recordCompare(other->text, other->length, r.text, r.length);
            if (copy == COPY_WHOLE) memcpy(other->path, r.path, sizeof r.path);
            listed = copy != COPY_NONE;  // saving again replaces a partial copy
        }
        if (listed) {
            free(r.text);
            continue;
        }
        readName(e->d_name, &r);
        addReport(&r);
    }
    closedir(folder);
}

// ---- saving and deleting --------------------------------------------------------------------------------------------

static void jpegPath(const char *path, char *out, size_t size) {
    snprintf(out, size, "%.*s.jpg", (int)strlen(path) - 4, path);
}

static bool saveScreenshot(const Report *r, const char *path) {
    if (!r->has_screenshot) return false;
    size_t length = 0;
    char *jpeg = consoleScreenshot(r, &length);
    if (!jpeg) return false;
    char jpg[sizeof r->path];
    jpegPath(path, jpg, sizeof jpg);
    FILE *f = fopen(jpg, "wb");
    bool ok = f && fwrite(jpeg, 1, length, f) == length;
    if (f && fclose(f)) ok = false;
    if (f && !ok) remove(jpg);
    free(jpeg);
    return ok;
}

bool saveToCard(Report *r, bool *with_screenshot) {
    char path[sizeof r->path], game[sizeof r->game];
    snprintf(game, sizeof game, "%s", r->game);
    for (char *c = game; *c; c++)
        if (strchr("\\/:*?\"<>|", *c)) *c = '-';
    mkdir(FOLDER, 0777);
    snprintf(path, sizeof path, FOLDER "/%s %s.txt", r->file_time, game);
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = recordWrite(f, r->text, r->length);
    if (fclose(f)) ok = false;
    if (!ok) {
        remove(path);
        return false;
    }
    *with_screenshot = saveScreenshot(r, path);
    memcpy(r->path, path, sizeof path);
    return true;
}

bool deleteFromCard(Report *r) {
    if (remove(r->path)) return false;
    char jpg[sizeof r->path];
    jpegPath(r->path, jpg, sizeof jpg);
    remove(jpg);
    r->path[0] = 0;
    return true;
}
