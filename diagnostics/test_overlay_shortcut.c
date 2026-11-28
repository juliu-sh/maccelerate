// Mission Control and App Exposé shortcuts: on macOS 27 the tap consumes the
// key and posts one fling without travel or waits (Began, Changed, Ended at
// epsilon, velocity 100), marked as Maccelerate's own; before macOS 27 the
// classic sequence through the tap proxy is unchanged. No desktop input.
#include <ApplicationServices/ApplicationServices.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../Sources/ISS/event_serialize.h"

typedef struct {
    int phase;
    int motion;
    double progress;
    double velocity;
    int64_t marker;
    bool viaTap;
} Posted;
static Posted posted[32];
static int postedCount;
static bool postAccess = true;

static void record(CGEventRef event, bool viaTap) {
    assert(postedCount < 32);
    posted[postedCount++] = (Posted){
        (int)CGEventGetIntegerValueField(event, (CGEventField)132),
        (int)CGEventGetIntegerValueField(event, (CGEventField)123),
        CGEventGetDoubleValueField(event, (CGEventField)124),
        CGEventGetDoubleValueField(event, (CGEventField)129),
        CGEventGetIntegerValueField(event, kCGEventSourceUserData),
        viaTap,
    };
}
static void fake_post(CGEventTapLocation location, CGEventRef event) {
    (void)location;
    record(event, false);
}
static void fake_tap_post(CGEventTapProxy proxy, CGEventRef event) {
    (void)proxy;
    record(event, true);
}
static bool fake_trusted(void) { return true; }
static bool fake_post_access(void) { return postAccess; }
#define AXIsProcessTrusted fake_trusted
#define CGPreflightPostEventAccess fake_post_access
#define CGEventPost fake_post
#define CGEventTapPostEvent fake_tap_post
#include "../Sources/ISS/ISS.c"
#undef CGEventPost
#undef CGEventTapPostEvent

static unsigned checks;
#define CHECK(condition) do { assert(condition); checks++; } while (0)

static void noop(void *context) { (void)context; }
static void drain(void) { dispatch_sync_f(overlay_fling_queue(), NULL, noop); }
static bool near(double a, double b) { return fabs(a - b) < 1e-6; }

static CGEventRef press(CGKeyCode code, bool down) {
    CGEventRef event = CGEventCreateKeyboardEvent(NULL, code, down);
    assert(event);
    CGEventSetFlags(event, kCGEventFlagMaskControl);
    CGEventSetIntegerValueField(event, kCGEventSourceUnixProcessID, 0);
    CGEventSetIntegerValueField(event, kCGKeyboardEventAutorepeat, 0);
    return event;
}

// A stand-in for the real tap's proxy; fake_tap_post never dereferences it.
static int proxyStandIn;
#define kProxy ((CGEventTapProxy)&proxyStandIn)

// Presses and releases the shortcut; true when the tap consumed both.
static bool shortcut(CGKeyCode code) {
    bool consumed = true;
    for (int down = 1; down >= 0; down--) {
        CGEventRef event = press(code, down);
        CGEventRef result = eventTapCallback(
            kProxy, down ? kCGEventKeyDown : kCGEventKeyUp, event, NULL);
        consumed = consumed && result == NULL;
        CFRelease(event);
    }
    drain();
    return consumed;
}

static void expect_overlay(CGKeyCode code, double sign, bool modern) {
    const double epsilon = sign * 0.000016;
    postedCount = 0;
    CHECK(shortcut(code));
    CHECK(postedCount == 3);
    const int phases[] = {kCGSGesturePhaseBegan, kCGSGesturePhaseChanged, kCGSGesturePhaseEnded};
    for (int i = 0; i < 3; i++) {
        CHECK(posted[i].phase == phases[i]);
        CHECK(posted[i].motion == kCGGestureMotionVertical);
        if (modern) {
            // One fling from the session: no travel, no tap proxy, own marker.
            CHECK(near(posted[i].progress, epsilon));
            CHECK(near(posted[i].velocity, i == 2 ? sign * 100.0 : 0.0));
            CHECK(posted[i].marker == kISSOwnOverlayMarker);
            CHECK(!posted[i].viaTap);
        } else {
            // macOS 13–26: unchanged classic sequence through the tap proxy.
            CHECK(near(posted[i].progress, i == 1 ? sign : epsilon));
            CHECK(near(posted[i].velocity, i == 2 ? sign * 1000.0 : 0.0));
            CHECK(posted[i].marker != kISSOwnOverlayMarker);
            CHECK(posted[i].viaTap);
        }
    }
}

int main(int argc, char **argv) {
    const char *augmentation = argc > 1 ? argv[1] : "1";
    assert(setenv("ISS_FORCE_EVENT_AUGMENTATION", augmentation, 1) == 0);
    const bool modern = strcmp(augmentation, "1") == 0;
    CHECK(iss_requires_event_augmentation() == modern);

    iss_set_system_overlay_hotkey(ISSOverlayModeMissionControl, 126, kCGEventFlagMaskControl, true);
    iss_set_system_overlay_hotkey(ISSOverlayModeAppExpose, 125, kCGEventFlagMaskControl, true);

    expect_overlay(126, 1.0, modern);  // ⌃↑ Mission Control: up
    expect_overlay(125, -1.0, modern); // ⌃↓ App Exposé: down

    // The tap lets Maccelerate's own fling pass unchanged and posts nothing,
    // even with trackpad acceleration on and a physical-looking source PID.
    iss_set_swipe_override(true);
    const CGSGesturePhase ownPhases[] = {kCGSGesturePhaseBegan, kCGSGesturePhaseChanged, kCGSGesturePhaseEnded};
    for (int i = 0; i < 3; i++) {
        postedCount = 0;
        CGEventRef own = build_fresh_vertical_event(ownPhases[i], 0.000016, i == 2 ? 100.0 : 0.0);
        CHECK(own);
        CGEventSetIntegerValueField(own, kCGEventSourceUnixProcessID, 0);
        CFDataRef before = CGEventCreateData(NULL, own);
        CHECK(eventTapCallback(kProxy, (CGEventType)kCGSEventDockControl, own, NULL) == own);
        CFDataRef after = CGEventCreateData(NULL, own);
        CHECK(before && after && CFEqual(before, after));
        CFRelease(before);
        CFRelease(after);
        CFRelease(own);
        CHECK(postedCount == 0);
    }
    iss_set_swipe_override(false);

    // Without event access nothing is posted.
    postAccess = false;
    postedCount = 0;
    CGEventRef event = press(126, true);
    eventTapCallback(kProxy, kCGEventKeyDown, event, NULL);
    CFRelease(event);
    drain();
    CHECK(postedCount == 0);

    printf("PASS: overlay shortcuts (augmentation=%s): %s; own fling passes; no access posts nothing; %u checks, no desktop input\n",
           augmentation, modern ? "macOS 27 fling without waits" : "classic sequence unchanged", checks);
    return 0;
}
