// The crash reports Chlorine shows. Each is in the console's error log, on the SD card, or both.
#pragma once

#include "record.h"

#ifndef FOLDER
#define FOLDER "sdmc:/chlorine"
#endif

typedef struct {
    uint8_t id[0x14];
} Id;

typedef struct {
    char *text;
    size_t length;
    char game[64];
    char when[24];
    char file_time[24];  // the list sorts by this
    Line *lines;
    int line_count;
    bool on_console;
    Id id;
    Id screenshot;
    bool has_screenshot;
    char path[320];  // empty if it isn't on the SD card
} Report;

// Newest first.
extern Report *g_reports;
extern int g_report_count;

// Adds a report to the list, which then owns its text.
void addReport(const Report *report);

// Drops the reports that are no longer on the console or the SD card.
void dropDeleted(void);

void freeReports(void);

// ---- the console's error log (erpt.c) ----

// Set when the error log couldn't be read.
extern char g_error[96];

void loadConsole(void);

// Deletes a report from the error log. False if it's still there, with erpt's result in `rc`.
bool deleteFromConsole(Report *report, uint32_t *rc);

// The report's screenshot as a JPEG, or NULL.
char *consoleScreenshot(const Report *report, size_t *length);

// ---- the SD card (card.c) ----

// Adds the reports in FOLDER. A copy of a report that's on the console only sets that report's path, so call this
// after loadConsole.
void loadCard(void);

// Writes the whole record to FOLDER/<time> <game>.txt, with function names demangled, and the screenshot next to it as
// .jpg. Sets the report's path.
bool saveToCard(Report *report, bool *with_screenshot);

// Deletes the report's .txt and .jpg. False if the .txt is still there.
bool deleteFromCard(Report *report);

// A name in the console's font, which has ASCII only: Latin letters lose their accents, anything else is left out.
void fold(const char *in, char *out, size_t size);
