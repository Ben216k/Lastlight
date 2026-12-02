// Reading a lastlight-creport record into what Lastlight shows.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define LINE_WIDTH 76

typedef enum {
    LINE_TEXT,
    LINE_HEADING,
} LineKind;

typedef struct {
    LineKind kind;
    char text[LINE_WIDTH + 1];
} Line;

typedef struct {
    uint64_t program;  // the crashed process's program ID, or 0
} RecordInfo;

// The program the record is for.
RecordInfo recordInfo(const char *record, size_t length);

// The lines shown for a record: the exception, PC and LR, the backtrace, and the modules. Returns how many were written.
int recordLines(const char *record, size_t length, Line *out, int max);

// Writes the record to `f` with its function names demangled, parameters kept. False if a write fails.
bool recordWrite(FILE *f, const char *record, size_t length);
