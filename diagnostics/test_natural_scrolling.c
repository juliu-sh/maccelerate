// macOS 27+: the Dock reads posted horizontal dock swipes through the natural
// scrolling preference; physical swipes keep one sign (positive = right, measured
// on 27.2.1 with natural scrolling on, 28 November 2026). Real synchronous, async
// and physical paths; all posting is mocked.
#define main existing_async_test_main
#include "test_async_switch.c"
#undef main
#include <errno.h>
#include <math.h>

static const char *product_version;
static unsigned log_lines;

int fixture_sysctlbyname(const char *name, void *out, size_t *size,
                        void *new_value, size_t new_size) {
    (void)new_value; (void)new_size;
    const char *value = !strcmp(name, "kern.osproductversion") ? product_version : NULL;
    if (!value) { errno = ENOENT; return -1; }
    size_t required = strlen(value) + 1;
    if (!out) { *size = required; return 0; }
    if (*size < required) { errno = ENOMEM; return -1; }
    memcpy(out, value, required); *size = required; return 0;
}

static void logged(const char *line) { assert(line && line[0]); log_lines++; }

// A physical swipe as the trackpad reports it (positive progress = right).
static void physical_swipe_with_progress(double progress) {
    iss_set_swipe_override(true);
    CGEventRef event = CGEventCreate(NULL);
    assert(event);
    CGEventSetIntegerValueField(event, (CGEventField)55, 30);
    CGEventSetIntegerValueField(event, (CGEventField)110, 23);
    CGEventSetIntegerValueField(event, (CGEventField)123, 1);
    CGEventSetIntegerValueField(event, kCGEventSourceUnixProcessID, 0);
    CGEventSetIntegerValueField(event, (CGEventField)132, 1);
    assert(eventTapCallback(NULL, (CGEventType)30, event, NULL) == NULL);
    CGEventSetIntegerValueField(event, (CGEventField)132, 2);
    CGEventSetDoubleValueField(event, (CGEventField)124, progress);
    assert(eventTapCallback(NULL, (CGEventType)30, event, NULL) == NULL);
    CGEventSetIntegerValueField(event, (CGEventField)132, 4);
    assert(eventTapCallback(NULL, (CGEventType)30, event, NULL) == NULL);
    CFRelease(event);
}

static void run_until_posted(unsigned wanted) {
    unsigned limit = 500;
    while (post_count < wanted && asyncTimer && limit--) fire();
    assert(post_count >= wanted);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    product_version = argv[1];
    const int natural = atoi(argv[2]);
    unsetenv("ISS_FORCE_EVENT_AUGMENTATION");
    unsetenv("ISS_NATURAL_SCROLLING");
    const bool modern = iss_product_version_requires_event_augmentation(product_version);
    const double factor = (modern && natural) ? -1.0 : 1.0;
    unsigned cases = 0;

    for (int path = 0; path < 3; path++) {
        for (int direction = 0; direction < 2; direction++) {
            reset();
            iss_set_natural_scrolling(natural);
            assert(iss_natural_scrolling() == natural);
            assert(iss_horizontal_direction_factor() == factor);
            cursor_display = 0; actual[0] = 2;
            const double logical = direction == ISSDirectionRight ? 1.0 : -1.0;
            if (path == 0) {
                assert(iss_perform_switch_gesture(direction, 1000));
            } else if (path == 1) {
                assert(iss_request_switch(direction, ISSSwitchSourceExplicit, NULL));
                run_until_posted(3);
            } else {
                // The trackpad reports the user's direction with a fixed sign;
                // only the posted replacement follows natural scrolling.
                physical_swipe_with_progress(0.2 * logical);
                run_until_posted(3);
            }
            assert(phases[0] == 1 && phases[1] == 2 && phases[2] == 4);
            const double posted = logical * factor;
            for (unsigned phase = 0; phase < 3; phase++) {
                if (progress_values[phase] * posted <= 0) {
                    fprintf(stderr, "FAIL product=%s natural=%d path=%d dir=%d phase=%u progress=%.6f\n",
                            product_version, natural, path, direction, phase, progress_values[phase]);
                    return 1;
                }
            }
            if (velocities[2] * posted <= 0) {
                fprintf(stderr, "FAIL product=%s natural=%d path=%d dir=%d velocity=%.1f\n",
                        product_version, natural, path, direction, velocities[2]);
                return 1;
            }
            cases++;
        }
    }

    // Diagnostic direction modes override the automatic choice on macOS 27+.
    iss_set_direction_mode(1);
    assert(iss_direction_mode() == 1 && iss_horizontal_direction_factor() == 1.0);
    iss_set_direction_mode(2);
    assert(iss_horizontal_direction_factor() == (modern ? -1.0 : 1.0));
    iss_set_direction_mode(7);
    assert(iss_direction_mode() == 0 && iss_horizontal_direction_factor() == factor);

    // The system preference is used when the app has not pushed a value.
    iss_set_natural_scrolling(-1);
    setenv("ISS_NATURAL_SCROLLING", natural ? "1" : "0", 1);
    assert(iss_natural_scrolling() == natural);
    unsetenv("ISS_NATURAL_SCROLLING");
    iss_set_natural_scrolling(natural);

    // Diagnostics stay silent without a callback and report with one.
    reset();
    iss_set_natural_scrolling(natural);
    iss_set_log_callback(logged);
    assert(iss_request_switch(ISSDirectionRight, ISSSwitchSourceExplicit, NULL));
    run_until_posted(3);
    assert(log_lines >= 4);
    iss_set_log_callback(NULL);
    char description[1024];
    CGEventRef event = CGEventCreate(NULL);
    CGEventSetIntegerValueField(event, (CGEventField)55, 30);
    CGEventSetIntegerValueField(event, (CGEventField)123, 1);
    CGEventSetDoubleValueField(event, (CGEventField)124, -0.25);
    iss_describe_dock_event(event, description, sizeof(description));
    assert(strstr(description, "cgs=30") && strstr(description, "progress=-0.250000"));
    CFRelease(event);
    reset();
    iss_destroy();

    printf("PASS: product=%s natural=%d factor=%+.0f; %u real-path cases\n",
           product_version, natural, factor, cases);
    return 0;
}
