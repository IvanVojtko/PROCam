// Exercises the production parser without Android/Qt dependencies.
// Build separately when permitted: cc -std=c11 -Wall -Wextra -Werror
// tests/preview_commands.c -o /tmp/test-preview-commands
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdio.h>
#include "../android/preview_commands.h"
#include "../android/raw_meter.h"
#include "../android/focus_check.h"

// A textured scene (columns of random grey) photographed with the lens at
// each position: contrast of the finest detail falls off as a bell curve
// around the tile's best position, coarse detail stays.
static void focus_check_scene(uint8_t *data, int width, int height, float position,
                              float left_best, float right_best, bool texture) {
    unsigned seed = 1;
    for (int y = 0; y < height; ++y) {
        float slow = 0;
        for (int x = 0; x < width; ++x) {
            const float best = left_best + (right_best - left_best) * (float)x / (float)width;
            const float off = position - best;
            seed = seed * 1103515245u + 12345u;
            if (x % 32 == 0) slow = (float)((seed >> 16) & 127) - 64.0f;
            // Two colour filter cells dark, two bright: 0.25 cycles per cell.
            const float detail = ((x / 2) % 4 < 2 ? 40.0f : -40.0f) * exp2f(-0.8f * off * off);
            const float noise = (float)((seed >> 20) & 7) - 3.5f;
            const int value = 64 + (int)(300.0f + (texture ? slow + detail : 0.0f) + noise);
            data[2 * (y * width + x)] = (uint8_t)(value & 255);
            data[2 * (y * width + x) + 1] = (uint8_t)(value >> 8);
        }
    }
}

static struct focus_check_result focus_check_case(float current, float left, float right, bool texture) {
    enum { W = 1024, H = 768 };
    static uint8_t data[W * H * 2];
    static struct focus_check_frame frames[6];
    static const float offsets[] = { 0.6f, 0.3f, 0, -0.3f, -0.6f, -0.9f };
    for (int k = 0; k < 6; ++k) {
        frames[k].distance = current + offsets[k];
        focus_check_scene(data, W, H, frames[k].distance, left, right, texture);
        // A sky without detail for the noise.
        for (int y = 0; y < H / 4; ++y)
            for (int x = 0; x < W; ++x) {
                const int value = 564 + (x * 7 + y * 13) % 8;
                data[2 * (y * W + x)] = (uint8_t)(value & 255);
                data[2 * (y * W + x) + 1] = (uint8_t)(value >> 8);
            }
        assert(focus_check_measure(data, sizeof(data), W, H, 2 * W, false, 64, 1023, &frames[k]) == 0);
    }
    return focus_check_decide(frames, 6, current);
}

static void focus_check_tests(void) {
    struct focus_check_result r = focus_check_case(1.8f, 1.3f, 1.3f, true);
    assert(r.valid && fabsf(r.distance - 1.3f) < 0.05f && r.gain > 0.1f);
    r = focus_check_case(1.4f, 1.4f, 1.4f, true);
    assert(r.valid && fabsf(r.distance - 1.4f) < 0.05f && r.gain < 0.01f);
    r = focus_check_case(1.1f, 1.4f, 1.4f, true); // stopped too far
    assert(r.valid && fabsf(r.distance - 1.4f) < 0.05f);
    r = focus_check_case(1.7f, 0.8f, 1.6f, true); // a tilted lens: near the middle's best
    assert(r.valid && fabsf(r.centre - 1.2f) < 0.1f && fabsf(r.distance - r.centre) <= 0.201f);
    r = focus_check_case(1.5f, 3.0f, 3.0f, true); // nearer than what was tried
    assert(!r.valid);
    r = focus_check_case(1.5f, 1.3f, 1.3f, false);
    assert(!r.valid);
    static uint8_t small[64];
    struct focus_check_frame frame;
    assert(focus_check_measure(small, sizeof(small), 8, 4, 16, false, 64, 1023, &frame) == -1);

    struct preview_command command;
    assert(preview_parse_focus_check_command("focus-check", &command) &&
           command.type == PREVIEW_COMMAND_FOCUS_CHECK && command.focus_check_around < 0);
    assert(preview_parse_focus_check_command("focus-check 4 1.9", &command) &&
           command.focus_check_settle == 4 && fabsf(command.focus_check_around - 1.9f) < 1e-5f);
    assert(preview_parse_focus_check_command("focus-check-clear", &command) &&
           command.type == PREVIEW_COMMAND_FOCUS_CHECK_CLEAR);
    assert(!preview_parse_focus_check_command("focus-check 9", &command));
    assert(!preview_parse_focus_check_command("focus-check x", &command));
    assert(!preview_parse_focus_check_command("focus-checks", &command));
    assert(!preview_parse_focus_check_command("focus-hold", &command));
}

// A RAW16 frame of `level` (share of the range above black) with the top
// `bright_rows` rows at `bright`.
static void fill_raw(uint8_t *data, int width, int height, int row_stride, int black, int white,
                     float level, float bright, int bright_rows) {
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const float v = y < bright_rows ? bright : level;
            const int value = black + (int)(v * (float)(white - black) + 0.5f);
            data[(size_t)y * row_stride + 2 * x] = (uint8_t)(value & 0xff);
            data[(size_t)y * row_stride + 2 * x + 1] = (uint8_t)(value >> 8);
        }
    }
}
static void raw_meter_tests(void) {
    enum { W = 640, H = 480, STRIDE = 2 * W + 32 };
    static uint8_t data[(size_t)STRIDE * H];
    const int32_t black[4] = { 64, 64, 64, 64 };
    struct raw_meter_stats stats;
    // An even scene at a third of the range: that is its peak, nothing clipped.
    fill_raw(data, W, H, STRIDE, 64, 1023, 0.34f, 0.34f, 0);
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 1023, &stats) == 0);
    assert(stats.peak > 0.33f && stats.peak < 0.35f && stats.median > 0.33f && stats.median < 0.35f);
    assert(stats.clipped == 0.0f && stats.cells == (W / 8) * (H / 8));
    assert(stats.bright > 0.33f && stats.bright < 0.35f);
    // A tenth of the frame clipped: the peak is at the clip level.
    fill_raw(data, W, H, STRIDE, 64, 1023, 0.2f, 1.0f, H / 10);
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 1023, &stats) == 0);
    assert(stats.peak > 0.99f && stats.clipped > 0.09f && stats.clipped < 0.11f);
    assert(stats.bright > 0.99f);
    assert(stats.median > 0.19f && stats.median < 0.21f);
    // A highlight smaller than 0.1% of the frame does not set the peak.
    fill_raw(data, W, H, STRIDE, 64, 1023, 0.2f, 0.2f, 0);
    for (int x = 0; x < 16; ++x) data[2 * x + 1] = 0x03, data[2 * x] = 0xff;
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 1023, &stats) == 0);
    assert(stats.peak < 0.21f && stats.clipped > 0.0f && stats.clipped < 0.001f);
    // A lamp (0.4% of the frame) sets the peak, not the brightest 1%.
    for (int x = 0; x < W / 4; ++x) data[2 * x + 1] = 0x03, data[2 * x] = 0xff;
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 1023, &stats) == 0);
    assert(stats.peak > 0.99f && stats.bright < 0.21f && stats.clipped > 0.003f && stats.clipped < 0.005f);
    // Values below black count as black; unusable frames are refused.
    memset(data, 0, sizeof(data));
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 1023, &stats) == 0);
    assert(stats.peak == 0.0f && stats.clipped == 0.0f);
    assert(raw_meter_measure(data, sizeof(data) - 1 - 32, W, H, STRIDE, black, 1023, &stats) == -1);
    assert(raw_meter_measure(data, sizeof(data), W, H, W, black, 1023, &stats) == -1);
    assert(raw_meter_measure(data, sizeof(data), W, H, STRIDE, black, 64, &stats) == -1);
    assert(raw_meter_measure(NULL, sizeof(data), W, H, STRIDE, black, 1023, &stats) == -1);
}

static struct preview_command command;
static void invalid(const char *text) {
    memset(&command, 0, sizeof(command));
    assert(preview_parse_capture_command(text, &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_INVALID);
}
static void record_invalid(const char *text) {
    memset(&command, 0, sizeof(command));
    assert(preview_parse_record_command(text, &command));
    assert(command.type == PREVIEW_COMMAND_RECORD_INVALID);
}
int main(void) {
    focus_check_tests();
    assert(preview_parse_record_command("record-start 90 /home/u/Videos/My clip.mp4\r", &command));
    assert(command.type == PREVIEW_COMMAND_RECORD_START);
    assert(command.orientation == 90);
    assert(!strcmp(command.path, "/home/u/Videos/My clip.mp4"));
    assert(preview_parse_record_command("record-stop", &command));
    assert(command.type == PREVIEW_COMMAND_RECORD_STOP);
    assert(preview_parse_record_command(" quit \r", &command));
    assert(command.type == PREVIEW_COMMAND_QUIT);
    assert(preview_parse_record_command("resume", &command));
    assert(command.type == PREVIEW_COMMAND_RESUME);
    assert(!preview_parse_record_command("resumes", &command));
    assert(!preview_parse_record_command("record-stopper", &command));
    assert(!preview_parse_record_command("record-starts 0 /a.mp4", &command));
    assert(!preview_parse_record_command("focus 0.5 0.5", &command));
    record_invalid("record-start");
    record_invalid("record-start 90");
    record_invalid("record-start 90 ");
    record_invalid("record-start 360 /a.mp4");
    record_invalid("record-start -90 /a.mp4");
    record_invalid("record-start 90 relative.mp4");
    record_invalid("record-start 9x /a.mp4");
    raw_meter_tests();
    assert(preview_parse_capture_command("capture-raw-meter", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_METER);
    assert(preview_parse_capture_command(" capture-raw-meter\r", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_METER);
    invalid("capture-raw-meter /tmp/a.raw");
    assert(preview_parse_capture_command("capture-raw /tmp/a.raw /tmp/a.json", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW);
    assert(!strcmp(command.path, "/tmp/a.raw"));
    assert(!strcmp(command.metadata_path, "/tmp/a.json"));
    assert(!command.flash);
    assert(preview_parse_capture_command("capture-raw /tmp/a.raw /tmp/a.json flash", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW && command.flash);
    assert(!strcmp(command.metadata_path, "/tmp/a.json"));
    for (int mode = 0; mode < 4; ++mode) {
        static const char *const lines[] = { "flash off", "flash auto\n", "flash on", "flash torch" };
        memset(&command, 0, sizeof(command));
        assert(preview_parse_flash_command(lines[mode], &command));
        assert(command.type == PREVIEW_COMMAND_FLASH && command.flash_mode == mode);
    }
    assert(!preview_parse_flash_command("flash strobe", &command));
    assert(!preview_parse_flash_command("flash on extra", &command));
    assert(!preview_parse_flash_command("flash", &command));
    assert(!preview_parse_flash_command("flashes on", &command));
    assert(preview_parse_capture_command("capture-jpeg /tmp/a.jpg", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_JPEG);
    // Regression: previously sscanf(capture-raw ...) consumed this as
    // raw_path="-bracket", metadata_path="2" before the bracket branch ran.
    const char *pair="capture-raw-bracket 2 /tmp/l.raw /tmp/l.json 1600 40000000 /tmp/s.raw /tmp/s.json 1600 10000000";
    assert(preview_parse_capture_command(pair, &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_BRACKET);
    assert(command.bracket_count == 2);
    assert(!strcmp(command.bracket_paths[0], "/tmp/l.raw"));
    assert(!strcmp(command.bracket_metadata_paths[1], "/tmp/s.json"));
    assert(command.bracket_sensor_sensitivity[1] == 1600);
    assert(command.bracket_exposure_time_ns[0] == 40000000);
    assert(command.bracket_exposure_time_ns[1] == 10000000);
    assert(preview_parse_capture_command(" capture-raw\t/tmp/a.raw\t/tmp/a.json\r", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW);
    invalid("capture-raw-bracket");
    invalid("capture-raw-bracket 2");
    invalid("capture-raw-bracket 3 a b 100 40 c d 100 10 e f 100 5");
    invalid("capture-raw-bracket 2junk a b 100 40 c d 100 10");
    invalid("capture-raw-bracket 2 a b 100x 40 c d 100 10");
    invalid("capture-raw-bracket 2 a b 100 40 c d 100 10x");
    invalid("capture-raw-bracket 2 a b 2147483648 40 c d 2147483648 10");
    invalid("capture-raw-bracket 2 a b 100 9223372036854775808 c d 100 10");
    invalid("capture-raw-bracket 2 a b 0 40 c d 0 10");
    invalid("capture-raw-bracket 2 a b -100 40 c d 100 10");
    invalid("capture-raw-bracket 2 a b 100 40 c d 100 0");
    invalid("capture-raw-bracket 2 a b 100 40 c d 200 10");
    invalid("capture-raw-bracket 2 a b 100 40 c d 100 40");
    invalid("capture-raw-bracket 2 a b 100 10 c d 100 40");
    invalid("capture-raw-bracket 2 a b 100 40 a d 100 10");
    invalid("capture-raw-bracket 2 a b 100 40 c d 100 10 extra");
    const char *burst="capture-raw-burst 4 800 33333333 /tmp/0.raw /tmp/0.json /tmp/1.raw /tmp/1.json "
                      "/tmp/2.raw /tmp/2.json /tmp/3.raw /tmp/3.json";
    assert(preview_parse_capture_command(burst, &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_BRACKET);
    assert(command.bracket_count == 4);
    assert(!strcmp(command.bracket_paths[3], "/tmp/3.raw"));
    assert(!strcmp(command.bracket_metadata_paths[2], "/tmp/2.json"));
    assert(command.bracket_sensor_sensitivity[3] == 800);
    assert(command.bracket_exposure_time_ns[0] == 33333333);
    assert(command.bracket_exposure_time_ns[3] == 33333333);
    assert(!command.bracket_auto);
    const char *automatic="capture-raw-burst-auto 2 15537 60000000 /tmp/0.yuv /tmp/0.json /tmp/1.yuv /tmp/1.json";
    assert(preview_parse_capture_command(automatic, &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_BRACKET);
    assert(command.bracket_count == 2 && command.bracket_auto);
    assert(command.bracket_sensor_sensitivity[1] == 15537);
    invalid("capture-raw-burst-auto 2 0 1000 a b c d");
    assert(preview_parse_capture_command(burst, &command) && !command.bracket_auto);
    char longest[4096];
    int used = snprintf(longest, sizeof(longest), "capture-raw-burst 16 100 1000000");
    for (int i = 0; i < 16; ++i)
        used += snprintf(longest + used, sizeof(longest) - used, " /tmp/f%d.raw /tmp/f%d.json", i, i);
    assert(preview_parse_capture_command(longest, &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_RAW_BRACKET && command.bracket_count == 16);
    assert(!strcmp(command.bracket_paths[15], "/tmp/f15.raw"));
    // File names with spaces and other scripts travel as %XX.
    assert(preview_parse_capture_command("capture-jpeg /p/Street%20Photos/l%C3%A9to.jpg", &command));
    assert(command.type == PREVIEW_COMMAND_CAPTURE_JPEG && !strcmp(command.path, "/p/Street Photos/l\xc3\xa9to.jpg"));
    char encoded[64];
    assert(preview_encode_path(command.path, encoded, sizeof(encoded)));
    assert(!strcmp(encoded, "/p/Street%20Photos/l%C3%A9to.jpg"));
    assert(preview_encode_path("/a 100%.jpg", encoded, sizeof(encoded)) && !strcmp(encoded, "/a%20100%25.jpg"));
    assert(!preview_encode_path("/a b", encoded, 6) && preview_encode_path("/a b", encoded, 7));
    char decoded[4];
    assert(preview_decode_path("%61bc", decoded, sizeof(decoded)) && !strcmp(decoded, "abc"));
    assert(!preview_decode_path("abcd", decoded, sizeof(decoded)));
    invalid("capture-jpeg /p/Street Photos/a.jpg");
    invalid("capture-jpeg /a%2");
    invalid("capture-jpeg /a%zz");
    invalid("capture-jpeg /a%00b");
    invalid("capture-raw-burst 2 100 1000 /a /b /%61 /d"); // the same file twice
    invalid("capture-raw-burst");
    invalid("capture-raw-burst 1 100 1000 a b");
    invalid("capture-raw-burst 17 100 1000 a b c d e f g h i j k l m n o p q r s t u v w x y z A B C D E F G H");
    invalid("capture-raw-burst 2 100 1000 a b c");
    invalid("capture-raw-burst 2 100 1000 a b c d e");
    invalid("capture-raw-burst 2 0 1000 a b c d");
    invalid("capture-raw-burst 2 100 0 a b c d");
    invalid("capture-raw-burst 2 100 1000 a b a d");
    invalid("capture-raw-burst 2x 100 1000 a b c d");
    invalid("capture-raw");
    invalid("capture-raw a");
    invalid("capture-raw a b extra");
    invalid("capture-raw a b flash extra");
    invalid("capture-raw-suffix a b");
    invalid("capture-jpeg-suffix a");
    invalid("capture-jpeg a extra");
    static char oversized[sizeof(((struct preview_command_buffer *)0)->data) + 1000];memset(oversized,'x',sizeof(oversized));
    memcpy(oversized,"capture-raw ",12);oversized[sizeof(oversized)-1]=0;
    invalid(oversized);
    assert(!preview_parse_capture_command("zoom 2", &command));
    puts("Capture parser regression tests passed");
}
