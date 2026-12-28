// Standalone control protocol definitions and capture parser (no Android dependencies).
#ifndef PROCAM_PREVIEW_COMMANDS_H
#define PROCAM_PREVIEW_COMMANDS_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
// Pairs use two slots; equal-exposure bursts (capture-raw-burst) up to eight.
// Night mode bursts of 16 frames; normal HDR uses 8. 16 frames' paths
// (about 2.6 KB, several times that with a long name in another script, see
// preview_decode_path) fit the 32 KB command line.
#define PREVIEW_MAX_RAW_BRACKET 16
#define PREVIEW_CAPTURE_MAX_ARGS (3 + 2 * PREVIEW_MAX_RAW_BRACKET)

enum preview_command_type {
    PREVIEW_COMMAND_NONE = 0,
    PREVIEW_COMMAND_CAPTURE_INVALID,
    PREVIEW_COMMAND_FOCUS,
    PREVIEW_COMMAND_CAPTURE_JPEG,
    PREVIEW_COMMAND_CAPTURE_RAW,
    PREVIEW_COMMAND_CAPTURE_RAW_BRACKET,
    PREVIEW_COMMAND_ZOOM,
    PREVIEW_COMMAND_SETTINGS,
    PREVIEW_COMMAND_EXPOSURE_SETTINGS,
    PREVIEW_COMMAND_FOCUS_HOLD,
    PREVIEW_COMMAND_FOCUS_HOLD_RELEASE,
    PREVIEW_COMMAND_RECORD_START,
    PREVIEW_COMMAND_RECORD_STOP,
    PREVIEW_COMMAND_RECORD_INVALID,
    PREVIEW_COMMAND_QUIT,
    PREVIEW_COMMAND_RESUME,
    PREVIEW_COMMAND_FLASH,
    PREVIEW_COMMAND_CAPTURE_RAW_METER,
    PREVIEW_COMMAND_FOCUS_CHECK,
    PREVIEW_COMMAND_FOCUS_CHECK_CLEAR,
};

// "flash off|auto|on|torch": auto lets the preview's AE report
// FLASH_REQUIRED; a capture-raw ending in "flash" fires it (the app decides
// per photo). On runs the viewfinder as auto does (the camera's focus
// assist); the app fires every photo's flash. Torch keeps the flash lit,
// for video.
enum preview_flash_mode {
    PREVIEW_FLASH_OFF = 0,
    PREVIEW_FLASH_AUTO,
    PREVIEW_FLASH_ON,
    PREVIEW_FLASH_TORCH,
};

struct preview_command {
    enum preview_command_type type;
    float focus_x;
    float focus_y;
    float zoom_ratio;
    int focus_mode;
    float focus_distance;
    int exposure_compensation;
    int scene_mode;
    int color_temperature_kelvin;
    int color_tint;
    int32_t sensor_sensitivity;
    int64_t exposure_time_ns;
    int aperture;
    int noise_reduction;
    int orientation;
    int flash_mode;
    bool flash;
    char path[4096];
    char metadata_path[4096];
    int bracket_count;
    char bracket_paths[PREVIEW_MAX_RAW_BRACKET][4096];
    char bracket_metadata_paths[PREVIEW_MAX_RAW_BRACKET][4096];
    int32_t bracket_sensor_sensitivity[PREVIEW_MAX_RAW_BRACKET];
    int64_t bracket_exposure_time_ns[PREVIEW_MAX_RAW_BRACKET];
    // capture-raw-burst-auto: the frames are taken with the camera's own
    // exposure control, locked; ISO and exposure are the viewfinder's, for
    // the records only.
    bool bracket_auto;
    // focus-check: viewfinder frames the lens gets to settle at each
    // position, and the position to check around (below 0: autofocus's).
    int focus_check_settle;
    float focus_check_around;
};

struct preview_command_buffer {
    char data[32768]; // BridgePath::MaxCommandBytes in the app
    size_t length;
    bool discarding;
};


static bool preview_parse_flash_command(const char *line, struct preview_command *command)
{
    static const char *const modes[] = { "off", "auto", "on", "torch" };
    if (strncmp(line, "flash ", 6)) return false;
    const char *mode = line + 6;
    size_t length = strcspn(mode, " \t\r\n");
    if (mode[length + strspn(mode + length, " \t\r\n")]) return false;
    for (int i = 0; i < 4; ++i) {
        if (strlen(modes[i]) == length && !strncmp(mode, modes[i], length)) {
            command->type = PREVIEW_COMMAND_FLASH;
            command->flash_mode = i;
            return true;
        }
    }
    return false;
}

// "focus-check [<settle frames> [<position>]]": which lens position around
// autofocus's is sharpest for the scene (focus_check.h); answered with
// "focus-check=1 ..." or "focus-check=0 error=...", and used by the photos
// that follow. "focus-check-clear": the phone points elsewhere now.
// One frame is enough between the check's steps (2 and 4 gave the same
// answers on the Jolla Phone (2026)); a photo's move can be longer.
#define PREVIEW_FOCUS_CHECK_SETTLE 1
#define PREVIEW_FOCUS_CHECK_CAPTURE_SETTLE 3
static bool preview_parse_focus_check_command(const char *line, struct preview_command *command)
{
    if (!strcmp(line, "focus-check-clear")) {
        command->type = PREVIEW_COMMAND_FOCUS_CHECK_CLEAR;
        return true;
    }
    if (strncmp(line, "focus-check", 11) || (line[11] && line[11] != ' ')) return false;
    command->focus_check_settle = PREVIEW_FOCUS_CHECK_SETTLE;
    command->focus_check_around = -1.0f;
    const char *cursor = line + 11;
    if (cursor[strspn(cursor, " ")]) {
        char *end = NULL;
        const long settle = strtol(cursor, &end, 10);
        if (end == cursor || settle < 0 || settle > 8) return false;
        command->focus_check_settle = (int)settle;
        cursor = end;
        if (cursor[strspn(cursor, " ")]) {
            const float around = strtof(cursor, &end);
            if (end == cursor || !(around >= 0.0f && around <= 10.0f) || end[strspn(end, " ")]) return false;
            command->focus_check_around = around;
        }
    }
    command->type = PREVIEW_COMMAND_FOCUS_CHECK;
    return true;
}

// Strict positive decimal integers: reject signs, suffixes and overflow.
static bool preview_capture_integer(const char *text, int64_t maximum, int64_t *value)
{
    if (!text || !*text) return false;
    for (const char *p = text; *p; ++p) if (*p < '0' || *p > '9') return false;
    errno = 0;
    char *end = NULL;
    long long parsed = strtoll(text, &end, 10);
    if (errno == ERANGE || *end || parsed <= 0 || parsed > maximum) return false;
    *value = parsed;
    return true;
}

static int preview_hex_digit(char digit)
{
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

// Capture commands and their answers are words separated by spaces. In both,
// a file name's spaces and any other byte outside printable ASCII, and '%'
// itself, are written as %XX. The app's side is src/bridgepath.h.
// Returns false when the name does not fit or an escape is broken.
static bool preview_decode_path(const char *text, char *path, size_t size)
{
    size_t length = 0;
    for (; *text; ++text) {
        char byte = *text;
        if (byte == '%') {
            const int high = preview_hex_digit(text[1]);
            const int low = high < 0 ? -1 : preview_hex_digit(text[2]);
            if (low < 0 || high + low == 0) return false;
            byte = (char)(high * 16 + low);
            text += 2;
        }
        if (length + 1 >= size) return false;
        path[length++] = byte;
    }
    path[length] = '\0';
    return length > 0;
}

static bool preview_encode_path(const char *path, char *text, size_t size)
{
    static const char digits[] = "0123456789ABCDEF";
    size_t length = 0;
    for (; *path; ++path) {
        const unsigned char byte = (unsigned char)*path;
        const bool plain = byte > 0x20 && byte < 0x7f && byte != '%';
        if (length + (plain ? 1 : 3) >= size) return false;
        if (plain) {
            text[length++] = (char)byte;
        } else {
            text[length++] = '%';
            text[length++] = digits[byte >> 4];
            text[length++] = digits[byte & 15];
        }
    }
    text[length] = '\0';
    return true;
}

static bool preview_bracket_paths_differ(const struct preview_command *command, int count)
{
    for (int i = 0; i < 2 * count; ++i) {
        const char *first = i % 2 ? command->bracket_metadata_paths[i / 2] : command->bracket_paths[i / 2];
        for (int j = i + 1; j < 2 * count; ++j)
            if (!strcmp(first, j % 2 ? command->bracket_metadata_paths[j / 2] : command->bracket_paths[j / 2]))
                return false;
    }
    return true;
}

// Returns true for capture commands, including malformed ones. Callers must
// acknowledge CAPTURE_INVALID so the host doesn't wait for a nonexistent file.
static bool preview_parse_capture_command(const char *line, struct preview_command *command)
{
    const char *start = line;
    while (*start == ' ' || *start == '\t' || *start == '\r') ++start;
    if (strncmp(start, "capture-", 8)) return false;
    command->type = PREVIEW_COMMAND_CAPTURE_INVALID;
    command->bracket_auto = false;
    if (strlen(start) >= sizeof(((struct preview_command_buffer *)0)->data)) return true;
    char copy[sizeof(((struct preview_command_buffer *)0)->data)];
    strcpy(copy, start);
    char *save = NULL;
    char *name = strtok_r(copy, " \t\r", &save);
    char *args[PREVIEW_CAPTURE_MAX_ARGS];
    int n = 0;
    char *token;
    while ((token = strtok_r(NULL, " \t\r", &save))) {
        if (n == PREVIEW_CAPTURE_MAX_ARGS) return true;
        args[n++] = token;
    }
    if (!strcmp(name, "capture-jpeg") && n == 1) {
        if (!preview_decode_path(args[0], command->path, sizeof(command->path))) return true;
        command->type = PREVIEW_COMMAND_CAPTURE_JPEG;
    } else if (!strcmp(name, "capture-raw-meter") && n == 0) {
        // One RAW frame at the viewfinder's exposure, measured and dropped
        // (raw_meter.h): answered with "raw-meter=...", no file, no capture
        // result.
        command->type = PREVIEW_COMMAND_CAPTURE_RAW_METER;
    } else if (!strcmp(name, "capture-raw") && (n == 2 || (n == 3 && !strcmp(args[2], "flash")))) {
        if (!preview_decode_path(args[0], command->path, sizeof(command->path)) ||
                !preview_decode_path(args[1], command->metadata_path,
                                     sizeof(command->metadata_path))) return true;
        command->flash = n == 3;
        command->type = PREVIEW_COMMAND_CAPTURE_RAW;
    } else if (!strcmp(name, "capture-raw-bracket") && n == 9 && !strcmp(args[0], "2")) {
        for (int i = 0; i < 2; ++i) {
            int64_t iso, exposure;
            if (!preview_decode_path(args[1+i*4], command->bracket_paths[i],
                                     sizeof(command->bracket_paths[i])) ||
                    !preview_decode_path(args[2+i*4], command->bracket_metadata_paths[i],
                                         sizeof(command->bracket_metadata_paths[i])) ||
                    !preview_capture_integer(args[3+i*4], INT32_MAX, &iso) ||
                    !preview_capture_integer(args[4+i*4], INT64_MAX, &exposure)) return true;
            command->bracket_sensor_sensitivity[i] = (int32_t)iso;
            command->bracket_exposure_time_ns[i] = exposure;
        }
        // RAW pair contract: fixed ISO, long followed by distinct short, unique files.
        if (command->bracket_sensor_sensitivity[0] != command->bracket_sensor_sensitivity[1] ||
                command->bracket_exposure_time_ns[0] <= command->bracket_exposure_time_ns[1]) return true;
        if (!preview_bracket_paths_differ(command, 2)) return true;
        command->bracket_count = 2;
        command->type = PREVIEW_COMMAND_CAPTURE_RAW_BRACKET;
    } else if ((!strcmp(name, "capture-raw-burst") || !strcmp(name, "capture-raw-burst-auto")) && n >= 3) {
        // capture-raw-burst <count> <iso> <exposure_ns> (<raw> <metadata>){count}
        // Equal exposures for merging; shares the bracket capture slots.
        // capture-raw-burst-auto, same arguments: the camera's exposure
        // control stays on, locked at what the viewfinder settled on (ISO
        // and exposure given are that, as the frames' requested values). For
        // cameras whose auto exposure reaches further than the manual range
        // they declare: the Jolla Phone's ultra-wide declares ISO 100-2400
        // and 100 ms at most, clamps manual requests to that, and meters a
        // dark room at ISO 15537.
        command->bracket_auto = !strcmp(name, "capture-raw-burst-auto");
        int64_t count, iso, exposure;
        if (!preview_capture_integer(args[0], PREVIEW_MAX_RAW_BRACKET, &count) || count < 2 ||
                n != 3 + 2 * count ||
                !preview_capture_integer(args[1], INT32_MAX, &iso) ||
                !preview_capture_integer(args[2], INT64_MAX, &exposure)) return true;
        for (int i = 0; i < count; ++i) {
            if (!preview_decode_path(args[3 + 2 * i], command->bracket_paths[i],
                                     sizeof(command->bracket_paths[i])) ||
                    !preview_decode_path(args[4 + 2 * i], command->bracket_metadata_paths[i],
                                         sizeof(command->bracket_metadata_paths[i]))) return true;
            command->bracket_sensor_sensitivity[i] = (int32_t)iso;
            command->bracket_exposure_time_ns[i] = exposure;
        }
        if (!preview_bracket_paths_differ(command, (int)count)) return true;
        command->bracket_count = (int)count;
        command->type = PREVIEW_COMMAND_CAPTURE_RAW_BRACKET;
    }
    return true;
}

// Video recording: "record-start <orientation> <path>" (the path is the rest
// of the line and may contain spaces), "record-stop", and "quit", which ends
// the preview and finishes a recording on the way out. Returns true for
// these, including a malformed record-start (RECORD_INVALID, answered so the
// host doesn't wait for a recording that never starts).
static bool preview_parse_record_command(const char *line, struct preview_command *command)
{
    const char *start = line;
    while (*start == ' ' || *start == '\t' || *start == '\r') ++start;
    size_t length = strlen(start);
    while (length && (start[length - 1] == '\r' || start[length - 1] == ' ' ||
                      start[length - 1] == '\t')) --length;
    if (length == 4 && !strncmp(start, "quit", 4)) {
        command->type = PREVIEW_COMMAND_QUIT;
        return true;
    }
    if (length == 6 && !strncmp(start, "resume", 6)) {
        command->type = PREVIEW_COMMAND_RESUME;
        return true;
    }
    if (length == 11 && !strncmp(start, "record-stop", 11)) {
        command->type = PREVIEW_COMMAND_RECORD_STOP;
        return true;
    }
    if (strncmp(start, "record-start", 12) || (length > 12 && start[12] != ' ')) return false;
    command->type = PREVIEW_COMMAND_RECORD_INVALID;
    const char *cursor = start + 12;
    while (*cursor == ' ') ++cursor;
    int orientation = 0, digits = 0;
    while (*cursor >= '0' && *cursor <= '9' && digits < 4) {
        orientation = orientation * 10 + (*cursor++ - '0');
        ++digits;
    }
    if (!digits || orientation > 359 || *cursor != ' ') return true;
    while (*cursor == ' ') ++cursor;
    const size_t path_length = length - (size_t)(cursor - start);
    if ((size_t)(cursor - start) >= length || *cursor != '/' ||
            path_length >= sizeof(command->path)) return true;
    memcpy(command->path, cursor, path_length);
    command->path[path_length] = '\0';
    command->orientation = orientation;
    command->type = PREVIEW_COMMAND_RECORD_START;
    return true;
}
#endif
