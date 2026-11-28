#include "include/ISS.h"
#include "event_serialize.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGEventTypes.h>
#include <assert.h>
#include <dlfcn.h>
#include <float.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <stdarg.h>
#include <time.h>
#include <dispatch/dispatch.h>

static const CGEventField kCGSEventTypeField = (CGEventField)55;
static const CGEventField kCGEventGestureHIDType = (CGEventField)110;
static const CGEventField kCGEventGestureSwipeMask = (CGEventField)115;
static const CGEventField kCGEventGestureSwipeMotion = (CGEventField)123;
static const CGEventField kCGEventGestureSwipeProgress = (CGEventField)124;
static const CGEventField kCGEventGestureSwipePositionX = (CGEventField)125;
static const CGEventField kCGEventGestureSwipePositionY = (CGEventField)126;
static const CGEventField kCGEventGestureSwipeVelocityX = (CGEventField)129;
static const CGEventField kCGEventGestureSwipeVelocityY = (CGEventField)130;
static const CGEventField kCGEventGesturePhase = (CGEventField)132;
static const CGEventField kCGEventGesturePhaseAlias = (CGEventField)134;
static const CGEventField kCGEventGestureZoomDeltaY = (CGEventField)138;
static const CGEventField kCGEventSourceUnixProcessIDAlias = (CGEventField)169;

// See IOHIDEventType enum in IOHIDFamily
static const uint32_t kIOHIDEventTypeDockSwipe = 23;

typedef uint32_t CGSEventType;
enum {
    kCGSEventScrollWheel = 22,
    kCGSEventZoom = 28,
    kCGSEventGesture = 29,
    kCGSEventDockControl = 30,
    kCGSEventFluidTouchGesture = 31,
};

typedef CF_ENUM(uint8_t, CGSGesturePhase) {
    kCGSGesturePhaseNone = 0,
    kCGSGesturePhaseBegan = 1,
    kCGSGesturePhaseChanged = 2,
    kCGSGesturePhaseEnded = 4,
    kCGSGesturePhaseCancelled = 8,
    kCGSGesturePhaseMayBegin = 128,
};

// Limited subset of motion constants observed in synthetic Dock swipe traces.
typedef CF_ENUM(uint16_t, CGGestureMotion) {
    kCGGestureMotionHorizontal = 1,
    kCGGestureMotionVertical = 2,
};

typedef int32_t CGSConnectionID;
typedef uint64_t CGSSpaceID;

typedef CFArrayRef (*ISSCopySpacesForWindows)(CGSConnectionID, int32_t, CFArrayRef);

extern CFArrayRef CGSCopyManagedDisplaySpaces(CGSConnectionID connection, CFStringRef display) __attribute__((weak_import));
extern CFStringRef CGSCopyActiveMenuBarDisplayIdentifier(CGSConnectionID connection) __attribute__((weak_import));
extern CGSConnectionID CGSMainConnectionID(void) __attribute__((weak_import));
extern CGSSpaceID CGSGetActiveSpace(CGSConnectionID connection) __attribute__((weak_import));

static CFMachPortRef globalTap = NULL;
static CFRunLoopSourceRef globalSource = NULL;
static bool inputRequiresRestart = false;
static unsigned tapTimeoutCount = 0;
static CFAbsoluteTime tapTimeoutWindow = 0;
static bool cmdTabPending = false;
static CFAbsoluteTime lastCmdTabKeyDown = 0;
static CFAbsoluteTime lastCmdTabRelease = 0;
static const CFTimeInterval kCmdTabActivationWindow = 1.5;

// Overlay detection state
static bool overlayDetectionEnabled = false;

// Swipe override state
static bool swipeOverrideEnabled = false;
static bool swipeTracking = false;
static bool swipeFired = false;
// Drain only the interrupted horizontal sequence, never unrelated gestures.
static bool interruptedHorizontalSwipe = false;
static bool horizontalCompanionEnded = false;
static bool horizontalCompanionTail = false;
static bool verticalGestureAccelerated = false;

typedef struct {
    bool enabled;
    CGKeyCode keyCode;
    CGEventFlags modifiers;
} ISSOverlayHotkey;

static ISSOverlayHotkey overlayHotkeys[2] = {0};
// macOS's own Mission Control/App Exposé shortcuts, accelerated alongside the
// app's additional ones.
static ISSOverlayHotkey systemOverlayHotkeys[2] = {0};
static int activeOverlayHotkey = -1;
static CGKeyCode activeOverlayKeyCode = 0;
static bool activeOverlayHotkeyWasAccelerated = false;

static ISSOverlayHotkey systemShortcuts[ISSSystemShortcutCount] = {0};
static ISSSystemShortcutCallback systemShortcutCallback = NULL;
// Key code of the consumed press, so its repeats and release are consumed too.
static int activeSystemShortcutKey = -1;

static ISSShiftClickCallback shiftClickCallback = NULL;
// The app took the last Shift-click, so its release is consumed too.
static bool shiftClickActive = false;

static const CGEventFlags kRelevantHotkeyFlags =
    kCGEventFlagMaskCommand | kCGEventFlagMaskAlternate |
    kCGEventFlagMaskControl | kCGEventFlagMaskShift;
static const CGEventFlags kNativeOverlayFlags =
    kCGEventFlagMaskControl | kCGEventFlagMaskSecondaryFn |
    kCGEventFlagMaskNumericPad | kCGEventFlagMaskNonCoalesced;

// Gesture speed state
static double gestureSpeed = 1000.0;
// Off under the System speed: overlay shortcuts then open with macOS's own animation.
static bool overlayAccelerationEnabled = true;
// Marks the macOS 27 overlay fling (posted with CGEventPost) so this session
// tap lets it pass unchanged instead of treating it as a physical swipe.
static const int64_t kISSOwnOverlayMarker = INT64_C(0x4d6163634f564c31);
static bool statisticsEnabled = false;
static bool statisticsReduceMotion = false;
static bool statisticsDirty = false;
// Reset/pause invalidates requests started in an earlier recording period.
static uint64_t statisticsGeneration = 0;
static ISSStatisticsDirtyCallback statisticsDirtyCallback = NULL;
static ISSStatisticsSnapshot statisticsSnapshot = {0};

// Diagnostics. Off unless the app registers a callback; never logs key input.
static ISSLogCallback logCallback = NULL;
static ISSPhysicalSwipeObserver physicalSwipeObserver = NULL;

void iss_set_log_callback(ISSLogCallback callback) { logCallback = callback; }
void iss_set_physical_swipe_observer(ISSPhysicalSwipeObserver observer) {
    physicalSwipeObserver = observer;
}

static void iss_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void iss_log(const char *format, ...) {
    if (!logCallback) return;
    char line[1536];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    logCallback(line);
}

static const char *iss_direction_name(ISSDirection direction) {
    return direction == ISSDirectionRight ? "right" : "left";
}

static int statistics_speed_index(void) {
    if (gestureSpeed >= 1000.0) return 3;
    if (gestureSpeed >= 800.0) return 2;
    if (gestureSpeed >= 400.0) return 1;
    if (gestureSpeed >= 100.0) return 0;
    return -1;
}

static void statistics_record_at(ISSStatisticAction action, int speed, bool reduced) {
    if (!statisticsEnabled || speed < 0 || speed >= ISSStatisticSpeedCount
        || action < 0 || action >= ISSStatisticActionCount) return;
    const size_t index = ((size_t)action * ISSStatisticSpeedCount
                          + (size_t)speed) * ISSStatisticMotionCount
                         + (reduced ? 1u : 0u);
    if (statisticsSnapshot.counts[index] == UINT64_MAX) return;
    statisticsSnapshot.counts[index]++;
    if (!statisticsDirty) {
        statisticsDirty = true;
        if (statisticsDirtyCallback) statisticsDirtyCallback();
    }
}

static void statistics_record(ISSStatisticAction action) {
    statistics_record_at(action, statistics_speed_index(), statisticsReduceMotion);
}

void iss_statistics_set_enabled(bool enabled) {
    if (enabled != statisticsEnabled) {
        ++statisticsGeneration;
        verticalGestureAccelerated = false;
    }
    statisticsEnabled = enabled;
}
void iss_statistics_set_reduce_motion(bool enabled) {
    statisticsReduceMotion = enabled;
}
void iss_statistics_set_dirty_callback(ISSStatisticsDirtyCallback callback) {
    statisticsDirtyCallback = callback;
}
void iss_statistics_copy_snapshot(ISSStatisticsSnapshot *snapshot) {
    if (snapshot) *snapshot = statisticsSnapshot;
}
void iss_statistics_take_snapshot(ISSStatisticsSnapshot *snapshot) {
    if (!snapshot) return;
    *snapshot = statisticsSnapshot;
    memset(&statisticsSnapshot, 0, sizeof(statisticsSnapshot));
    statisticsDirty = false;
}
void iss_statistics_reset(void) {
    ++statisticsGeneration;
    memset(&statisticsSnapshot, 0, sizeof(statisticsSnapshot));
    statisticsDirty = false;
    verticalGestureAccelerated = false;
}
// Build 26A5388g accepts larger horizontal velocities but can leave the
// WindowServer transition incomplete (missing menu bar/windows). 100 is the
// highest configured preset verified to complete reliably on macOS 27.
static const double kMacOS27MaxGestureVelocity = 100.0;
static const CFTimeInterval kSpaceSwitchConfirmationTimeout = 3.0;
static const CFTimeInterval kSpaceSwitchPollInterval = 0.05;

static ISSSwitchCallback switchCallback = NULL;

// Predictions dictionary: DisplayID (CFStringRef) -> Index (CFNumberRef)
static CFMutableDictionaryRef predictionsDict = NULL;

static bool get_prediction(const char *displayID, unsigned int *outIndex) {
    if (!displayID || !predictionsDict) return false;
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    const void *value = CFDictionaryGetValue(predictionsDict, key);
    CFRelease(key);

    if (value) {
        CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, outIndex);
        return true;
    }
    return false;
}

static void set_prediction(const char *displayID, unsigned int index) {
    if (!displayID || !predictionsDict) return;
    
    CFStringRef key = CFStringCreateWithCString(NULL, displayID, kCFStringEncodingUTF8);
    CFNumberRef val = CFNumberCreate(NULL, kCFNumberIntType, &index);
    CFDictionarySetValue(predictionsDict, key, val);
    CFRelease(key);
    CFRelease(val);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo);
static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay);
static bool load_space_info_for_identifier(ISSSpaceInfo *info, const char *displayID);
static bool iss_perform_switch_gesture(ISSDirection direction, double velocity);
static bool iss_switch_with_info(const ISSSpaceInfo *info, ISSDirection direction);
static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction);
static bool iss_wait_for_space_index(const char *displayID, unsigned int targetIndex);

static void async_cancel(bool trackpadOnly);
static void async_shutdown(void);
static bool async_busy(void);

static bool valid_overlay_mode(ISSOverlayMode mode) {
    return mode == ISSOverlayModeMissionControl ||
           mode == ISSOverlayModeAppExpose;
}

static CGKeyCode native_overlay_keycode(ISSOverlayMode mode) {
    return mode == ISSOverlayModeMissionControl ? 126 : 125;
}

static bool overlay_hotkeys_enabled(void) {
    return overlayHotkeys[ISSOverlayModeMissionControl].enabled ||
           overlayHotkeys[ISSOverlayModeAppExpose].enabled ||
           systemOverlayHotkeys[ISSOverlayModeMissionControl].enabled ||
           systemOverlayHotkeys[ISSOverlayModeAppExpose].enabled;
}

static bool overlay_hotkey_matches(ISSOverlayHotkey hotkey, CGKeyCode keyCode,
                                   CGEventFlags modifiers) {
    return hotkey.enabled && hotkey.keyCode == keyCode &&
           hotkey.modifiers == modifiers;
}

static double vertical_gesture_multiplier(void) {
    if (gestureSpeed >= 1000.0) return 10.0;
    if (gestureSpeed >= 800.0) return 8.0;
    if (gestureSpeed >= 400.0) return 4.0;
    if (gestureSpeed >= 100.0) return 2.0;
    return 1.0;
}

static useconds_t overlay_phase_delay(void) {
    if (gestureSpeed >= 800.0) return 10000;
    if (gestureSpeed >= 400.0) return 16000;
    return 30000;
}

static bool post_overlay_phase(CGEventTapProxy proxy, CGEventRef provenance,
                               CGSGesturePhase phase, double progress,
                               double velocity) {
    if (inputRequiresRestart || !iss_has_event_access()) {
        iss_suspend_for_permission_change();
        return false;
    }
    CGEventRef event = CGEventCreateCopy(provenance);
    if (!event) return false;

    CGEventSetType(event, (CGEventType)kCGSEventDockControl);
    CGEventSetIntegerValueField(event, kCGSEventTypeField,
                                kCGSEventDockControl);
    CGEventSetIntegerValueField(event, kCGEventGestureHIDType,
                                kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(event, kCGEventGestureSwipeMask, 0);
    CGEventSetIntegerValueField(event, kCGEventGesturePhase, phase);
    CGEventSetIntegerValueField(event, kCGEventGestureSwipeMotion,
                                kCGGestureMotionVertical);
    CGEventSetDoubleValueField(event, kCGEventGestureSwipeProgress, progress);
    CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityX,
                               velocity);
    CGEventSetTimestamp(event, mach_absolute_time());

    CGEventRef event_to_post = NULL;
    if (iss_requires_event_augmentation()) {
        CGEventSetIntegerValueField(event, kCGEventGesturePhaseAlias, phase);
        CGEventSetDoubleValueField(event, kCGEventGestureSwipePositionX, 0.1);
        CGEventSetDoubleValueField(event, kCGEventGestureSwipePositionY, 0.0);
        CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY,
                                   velocity);
        CGEventSetDoubleValueField(event, kCGEventGestureZoomDeltaY, 3.0);
        CGEventSetDoubleValueField(event, kCGEventSourceUnixProcessIDAlias,
                                   (double)mach_absolute_time());
    } else {
        // macOS 13–26 consumes the public CGEvent fields directly.
        CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY,
                                   velocity);
    }
    event_to_post = iss_prepare_dock_swipe_event_for_current_os(event);
    CFRelease(event);
    if (!event_to_post) return false;

    // CGEventCreateFromData rewrites the visible source PID. Restore the
    // physical mouse/key event provenance before posting the replacement.
    const int64_t source_pid = CGEventGetIntegerValueField(
        provenance, kCGEventSourceUnixProcessID);
    CGEventSetIntegerValueField(
        event_to_post, kCGEventSourceUnixProcessID, source_pid);
    if (proxy) {
        CGEventTapPostEvent(proxy, event_to_post);
    } else {
        CGEventPost(kCGSessionEventTap, event_to_post);
    }
    CFRelease(event_to_post);
    return true;
}

static double overlay_progress_for_mode(ISSOverlayMode mode) {
    double current_position = 0.0;
    if (iss_is_mission_control_active()) {
        current_position = 1.0;
    } else if (iss_is_expose_active()) {
        current_position = -1.0;
    }

    double target_position =
        mode == ISSOverlayModeMissionControl ? 1.0 : -1.0;
    if (current_position == target_position) {
        target_position = 0.0;
    }
    return target_position - current_position;
}

// A fresh vertical dock swipe like the horizontal Instant switch builds (own
// PID, no key fields or modifier flags), marked so this tap lets it pass.
static CGEventRef build_fresh_vertical_event(CGSGesturePhase phase,
                                             double progress, double velocity) {
    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) return NULL;
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionVertical);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
    CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias,
                               (double)mach_absolute_time());
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);
    if (phase == kCGSGesturePhaseEnded) {
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, velocity);
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, velocity);
    }
    CGEventSetIntegerValueField(ev, kCGEventSourceUserData, kISSOwnOverlayMarker);
    CGEventRef augmented = iss_augment_dock_swipe_event(ev);
    CFRelease(ev);
    if (augmented) {
        CGEventSetIntegerValueField(augmented, kCGEventSourceUserData, kISSOwnOverlayMarker);
    }
    return augmented;
}

static dispatch_queue_t overlay_fling_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("com.interversehq.Maccelerate.overlay-fling",
                                      DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

static int kOverlayFlingUp = 1;
static int kOverlayFlingDown = -1;

// macOS 27 animates Mission Control and App Exposé in WindowManager with its
// own spring once a gesture ends; no posted sequence makes that instant.
// Measured on 27.2.1, the shortest is a fling without travel or waits: Began,
// Changed and Ended at epsilon, ending at velocity 100 (anything from about 20
// gives the same curve). It reaches 99 % of the way in about 190 instead of
// 290 ms. Sequences that move the overview first (the earlier four-step ramp,
// like a physical swipe) overshoot and settle only after about 630 ms.
static void post_macos27_overlay_fling(void *context) {
    const double sign = *(const int *)context < 0 ? -1.0 : 1.0;
    const double epsilon = sign * 0.000016;
    const CGSGesturePhase phases[] = {
        kCGSGesturePhaseBegan, kCGSGesturePhaseChanged, kCGSGesturePhaseEnded,
    };
    for (size_t i = 0; i < sizeof(phases) / sizeof(phases[0]); i++) {
        if (inputRequiresRestart || !iss_has_event_access()) {
            iss_log("overlay fling stopped: no input access");
            return;
        }
        CGEventRef event = build_fresh_vertical_event(
            phases[i], epsilon,
            phases[i] == kCGSGesturePhaseEnded ? sign * kMacOS27MaxGestureVelocity : 0.0);
        if (!event) {
            iss_log("overlay fling stopped: event creation failed phase=%u", (unsigned)phases[i]);
            return;
        }
        CGEventPost(kCGSessionEventTap, event);
        CFRelease(event);
    }
}

static bool post_accelerated_overlay(CGEventTapProxy proxy,
                                     CGEventRef provenance,
                                     ISSOverlayMode mode) {
    if (!valid_overlay_mode(mode) || !provenance || !overlayAccelerationEnabled ||
        vertical_gesture_multiplier() <= 1.0) {
        return false;
    }

    const double progress = overlay_progress_for_mode(mode);
    iss_log("overlay-post mode=%s progress=%.2f modern=%d",
            mode == ISSOverlayModeMissionControl ? "mission-control" : "app-expose",
            progress, iss_requires_event_augmentation());
    if (progress == 0.0) return true;
    const double sign = progress < 0.0 ? -1.0 : 1.0;
    const double epsilon = sign * 0.000016;
    const useconds_t delay = overlay_phase_delay();

    if (iss_requires_event_augmentation()) {
        if (inputRequiresRestart || !iss_has_event_access()) {
            iss_suspend_for_permission_change();
            return false;
        }
        dispatch_async_f(overlay_fling_queue(),
                         sign > 0 ? &kOverlayFlingUp : &kOverlayFlingDown,
                         post_macos27_overlay_fling);
        return true;
    }

    // macOS 13–26: begin at epsilon, move to the target, then end at epsilon
    // with a signed terminal velocity; the Dock then shows the overlay at once.
    if (!post_overlay_phase(proxy, provenance, kCGSGesturePhaseBegan,
                            epsilon, 0.0)) {
        return false;
    }
    usleep(delay);
    if (!post_overlay_phase(proxy, provenance, kCGSGesturePhaseChanged,
                            progress, 0.0)) return false;
    usleep(delay);
    return post_overlay_phase(
        proxy, provenance, kCGSGesturePhaseEnded, epsilon,
        sign * gestureSpeed);
}

bool iss_is_expose_detected_in_window_list(CFArrayRef windowList);
bool iss_is_mission_control_detected_in_window_list(CFArrayRef windowList);
static bool expose_detected_for_current_os(CFArrayRef windowList);
static bool mission_control_detected_for_current_os(CFArrayRef windowList);

// Diagnostics: shows whether an accelerated overlay shortcut opened the
// requested overview (the vertical sign may also depend on natural scrolling).
static ISSOverlayMode overlayCheckMode = ISSOverlayModeMissionControl;
static void overlay_check_fired(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info;
    CFArrayRef windows = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windows) { iss_log("overlay-check window list unavailable"); return; }
    const bool missionControl = mission_control_detected_for_current_os(windows);
    const bool appExpose = expose_detected_for_current_os(windows);
    // Dock (D) and WindowManager (W) windows as layer:widthxheight.
    char dock[640] = "";
    size_t used = 0;
    int dockCount = 0;
    for (CFIndex i = 0; i < CFArrayGetCount(windows); i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windows, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, kCGWindowOwnerName);
        const bool dockOwner = owner && CFEqual(owner, CFSTR("Dock"));
        if (!dockOwner && !(owner && CFEqual(owner, CFSTR("WindowManager")))) continue;
        int layer = 0;
        CFNumberRef layerNumber = (CFNumberRef)CFDictionaryGetValue(info, kCGWindowLayer);
        if (layerNumber) CFNumberGetValue(layerNumber, kCFNumberIntType, &layer);
        CGRect bounds = CGRectZero;
        CFDictionaryRef boundsInfo = (CFDictionaryRef)CFDictionaryGetValue(info, kCGWindowBounds);
        if (boundsInfo) CGRectMakeWithDictionaryRepresentation(boundsInfo, &bounds);
        dockCount++;
        if (used + 32 < sizeof(dock)) {
            used += (size_t)snprintf(dock + used, sizeof(dock) - used, "%s%s%d:%.0fx%.0f",
                                     used ? " " : "", dockOwner ? "D" : "W", layer, bounds.size.width,
                                     bounds.size.height);
        }
    }
    CFRelease(windows);
    iss_log("overlay-check requested=%s detected_mission_control=%d detected_app_expose=%d natural=%d dock_windows=%d [%s]",
            overlayCheckMode == ISSOverlayModeMissionControl ? "mission-control" : "app-expose",
            missionControl, appExpose, iss_natural_scrolling(), dockCount, dock);
}
static void overlay_schedule_check(ISSOverlayMode mode) {
    if (!logCallback) return;
    overlayCheckMode = mode;
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(
        NULL, CFAbsoluteTimeGetCurrent() + 0.7, 0, 0, 0, overlay_check_fired, NULL);
    if (!timer) return;
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopCommonModes);
    CFRelease(timer);
}

static CGEventRef translate_physical_overlay_hotkey(CGEventTapProxy proxy,
                                                     CGEventType type,
                                                     CGEventRef event) {
    if (type != kCGEventKeyDown && type != kCGEventKeyUp) return event;

    const pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(
        event, kCGEventSourceUnixProcessID);
    if (sourcePid != 0) return event;

    const CGKeyCode keyCode = (CGKeyCode)CGEventGetIntegerValueField(
        event, kCGKeyboardEventKeycode);
    const CGEventFlags modifiers = CGEventGetFlags(event) & kRelevantHotkeyFlags;

    if (type == kCGEventKeyDown) {
        if (CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) {
            return activeOverlayHotkey >= 0 ? NULL : event;
        }

        activeOverlayHotkey = -1;
        const char *source = "none";
        for (int mode = ISSOverlayModeMissionControl;
             mode <= ISSOverlayModeAppExpose; mode++) {
            const bool app = overlay_hotkey_matches(overlayHotkeys[mode], keyCode, modifiers);
            const bool system = overlay_hotkey_matches(systemOverlayHotkeys[mode], keyCode, modifiers);
            if (app || system) {
                source = system ? "macos" : "app";
                activeOverlayHotkey = mode;
                activeOverlayKeyCode = keyCode;
                break;
            }
        }
        if (activeOverlayHotkey < 0) return event;

        const ISSOverlayMode mode = (ISSOverlayMode)activeOverlayHotkey;
        if (post_accelerated_overlay(proxy, event, mode)) {
            iss_log("overlay-shortcut mode=%s accelerated=1 source=%s keycode=%u flags=0x%llx",
                    mode == ISSOverlayModeMissionControl ? "mission-control" : "app-expose",
                    source, (unsigned)keyCode, (unsigned long long)modifiers);
            overlay_schedule_check(mode);
            activeOverlayHotkeyWasAccelerated = true;
            statistics_record(mode == ISSOverlayModeMissionControl
                                  ? ISSStatisticMissionControl : ISSStatisticAppExpose);
            return NULL;
        }
        activeOverlayHotkeyWasAccelerated = false;
    } else {
        if (activeOverlayHotkey < 0 || activeOverlayKeyCode != keyCode) {
            return event;
        }
        if (activeOverlayHotkeyWasAccelerated) {
            activeOverlayHotkey = -1;
            activeOverlayHotkeyWasAccelerated = false;
            return NULL;
        }
    }

    CGEventSetIntegerValueField(event, kCGKeyboardEventKeycode,
                                native_overlay_keycode(
                                    (ISSOverlayMode)activeOverlayHotkey));
    CGEventSetFlags(event, kNativeOverlayFlags);
    if (type == kCGEventKeyUp) activeOverlayHotkey = -1;
    return event;
}

// macOS handles its Space shortcuts after this session tap. Consuming the
// physical press here replaces the slow native slide with an app request.
static CGEventRef intercept_system_shortcut(CGEventType type, CGEventRef event) {
    if (type != kCGEventKeyDown && type != kCGEventKeyUp) return event;
    if (!systemShortcutCallback) return event;
    const pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(
        event, kCGEventSourceUnixProcessID);
    if (sourcePid != 0) return event;

    const CGKeyCode keyCode = (CGKeyCode)CGEventGetIntegerValueField(
        event, kCGKeyboardEventKeycode);
    if (type == kCGEventKeyUp) {
        if (activeSystemShortcutKey != (int)keyCode) return event;
        activeSystemShortcutKey = -1;
        return NULL;
    }

    if (CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) {
        return activeSystemShortcutKey == (int)keyCode ? NULL : event;
    }
    const CGEventFlags modifiers = CGEventGetFlags(event) & kRelevantHotkeyFlags;
    for (int shortcut = 0; shortcut < ISSSystemShortcutCount; shortcut++) {
        const ISSOverlayHotkey binding = systemShortcuts[shortcut];
        if (!binding.enabled || binding.keyCode != keyCode
            || binding.modifiers != modifiers) continue;
        activeSystemShortcutKey = (int)keyCode;
        iss_log("system-shortcut %s",
                shortcut == ISSSystemShortcutLeft ? "move-left"
                : shortcut == ISSSystemShortcutRight ? "move-right" : "desktop-n");
        systemShortcutCallback((ISSSystemShortcut)shortcut);
        return NULL;
    }
    return event;
}

// A physical Shift-click goes to the app first. Only a click the app takes
// is consumed, together with its release; every other click passes unchanged.
static CGEventRef intercept_shift_click(CGEventType type, CGEventRef event) {
    if (type == kCGEventLeftMouseUp) {
        if (!shiftClickActive) return event;
        shiftClickActive = false;
        return NULL;
    }
    if (type != kCGEventLeftMouseDown) return event;
    shiftClickActive = false;
    if (!shiftClickCallback) return event;
    const pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(
        event, kCGEventSourceUnixProcessID);
    if (sourcePid != 0) return event;
    if ((CGEventGetFlags(event) & kRelevantHotkeyFlags) != kCGEventFlagMaskShift) {
        return event;
    }
    if (!shiftClickCallback(CGEventGetLocation(event))) return event;
    shiftClickActive = true;
    return NULL;
}

#include "vertical_click_guard.h"

static CGEventRef accelerate_physical_vertical_gesture(
    CGEventTapProxy proxy, CGEventRef event) {
    const CGSGesturePhase phase = (CGSGesturePhase)CGEventGetIntegerValueField(
        event, kCGEventGesturePhase);
    if (phase == kCGSGesturePhaseBegan || phase == kCGSGesturePhaseCancelled) {
        verticalGestureAccelerated = false;
        return event;
    }
    if (phase != kCGSGesturePhaseChanged && phase != kCGSGesturePhaseEnded) {
        return event;
    }

    const double multiplier = vertical_gesture_multiplier();
    if (multiplier <= 1.0) {
        if (phase == kCGSGesturePhaseEnded) verticalGestureAccelerated = false;
        return event;
    }

    if (inputRequiresRestart || !iss_has_event_access()) {
        verticalGestureAccelerated = false;
        iss_suspend_for_permission_change();
        return event;
    }
    if (iss_requires_event_augmentation()) {
        CGEventRef accelerated = iss_accelerate_vertical_dock_swipe_event(
            event, multiplier, kMacOS27MaxGestureVelocity);
        if (phase == kCGSGesturePhaseEnded && logCallback) {
            char replaced[768] = "";
            if (accelerated) iss_describe_dock_event(accelerated, replaced, sizeof(replaced));
            iss_log("physical vertical acceleration multiplier=%.0f terminal_velocity=%.0f replaced=%d %s",
                    multiplier, kMacOS27MaxGestureVelocity, accelerated != NULL, replaced);
        }
        if (!accelerated) {
            if (phase == kCGSGesturePhaseEnded) verticalGestureAccelerated = false;
            return event;
        }

        // Post downstream from this physical event tap so the replacement
        // remains in the same trusted gesture stream, then suppress the
        // unaccelerated original.
        CGEventTapPostEvent(proxy, accelerated);
        CFRelease(accelerated);
        if (phase == kCGSGesturePhaseChanged) {
            verticalGestureAccelerated = true;
        } else {
            if (verticalGestureAccelerated) {
                statistics_record(ISSStatisticOverviewGesture);
            }
            verticalGestureAccelerated = false;
        }
        return NULL;
    }

    // Older macOS versions consume the outer CGEvent fields directly.
    const double progress = CGEventGetDoubleValueField(
        event, kCGEventGestureSwipeProgress);
    const double positionY = CGEventGetDoubleValueField(
        event, kCGEventGestureSwipePositionY);
    CGEventSetDoubleValueField(event, kCGEventGestureSwipeProgress,
                               progress * multiplier);
    CGEventSetDoubleValueField(event, kCGEventGestureSwipePositionY,
                               positionY * multiplier);
    if (phase == kCGSGesturePhaseChanged) verticalGestureAccelerated = true;

    if (phase == kCGSGesturePhaseEnded) {
        const double velocityY = CGEventGetDoubleValueField(
            event, kCGEventGestureSwipeVelocityY);
        if (velocityY != 0.0) {
            const double signedVelocity = velocityY < 0.0
                ? -gestureSpeed : gestureSpeed;
            CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityX,
                                       signedVelocity);
            CGEventSetDoubleValueField(event, kCGEventGestureSwipeVelocityY,
                                       signedVelocity);
        }
        if (verticalGestureAccelerated) {
            statistics_record(ISSStatisticOverviewGesture);
        }
        verticalGestureAccelerated = false;
    }
    return event;
}

// Perform a swipe-override switch: get space info, compute target, switch,
// and notify the handler with the target index.
#include "trackpad_recovery.h"

static void swipe_override_switch(ISSDirection dir) {
    if (iss_uses_async_switching()) {
        if (iss_uses_modern_horizontal_switching()) trackpad_submit(dir);
        else iss_request_switch(dir, ISSSwitchSourceTrackpad, NULL);
        return;
    }
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        iss_perform_switch_gesture(dir, gestureSpeed);
        return;
    }

    unsigned int predicted;
    unsigned int current = get_prediction(info.displayID, &predicted) ? predicted : info.currentIndex;
    unsigned int target = dir == ISSDirectionLeft ? current - 1 : current + 1;

    if (iss_switch_with_info(&info, dir)) {
        set_prediction(info.displayID, target);
        statistics_record(ISSStatisticSpaceSwitch);
        if (switchCallback) { switchCallback(target); }
    }
}

static CGEventRef close_physical_gesture(CGEventTapProxy proxy, CGEventRef event) {
    if (inputRequiresRestart || !iss_has_event_access()) {
        iss_suspend_for_permission_change();
        return event;
    }
    unsigned phase = (unsigned)CGEventGetIntegerValueField(event, kCGEventGesturePhase);
    CGEventRef neutral = iss_copy_neutral_gesture_terminal(event, phase);
    if (neutral) {
        CGEventTapPostEvent(proxy, neutral);
        CFRelease(neutral);
    }
    // An unknown payload must not forward its original nonzero fling.
    return NULL;
}

// Diagnostics for physical dock swipes: Began, the first moving Changed event,
// and the terminal, each with public fields and the field-4205 payload.
static struct {
    unsigned changed;
    bool loggedMove;
    double lastProgress;
} physicalSwipeLog;

static void diagnose_physical_dock_swipe(CGEventRef event) {
    if (!logCallback && !physicalSwipeObserver) return;
    if (CGEventGetIntegerValueField(event, kCGSEventTypeField) != kCGSEventDockControl) return;
    if ((uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType)
        != kIOHIDEventTypeDockSwipe) return;
    if (CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID) != 0) return;
    if (iss_is_neutral_gesture_terminal(event)) return;
    const unsigned motion = (unsigned)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);
    if (motion != kCGGestureMotionHorizontal && motion != kCGGestureMotionVertical) return;
    const unsigned phase = (unsigned)CGEventGetIntegerValueField(event, kCGEventGesturePhase);
    const double progress = CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
    const double velocity = CGEventGetDoubleValueField(
        event, motion == kCGGestureMotionHorizontal ? kCGEventGestureSwipeVelocityX
                                                    : kCGEventGestureSwipeVelocityY);
    if (physicalSwipeObserver) physicalSwipeObserver(motion, phase, progress, velocity);
    if (!logCallback) return;

    const char *axis = motion == kCGGestureMotionHorizontal ? "horizontal" : "vertical";
    char description[768];
    if (phase == kCGSGesturePhaseBegan) {
        memset(&physicalSwipeLog, 0, sizeof(physicalSwipeLog));
        iss_describe_dock_event(event, description, sizeof(description));
        iss_log("physical %s began override=%d natural=%d factor=%.0f %s", axis,
                swipeOverrideEnabled, iss_natural_scrolling(),
                iss_horizontal_direction_factor(), description);
    } else if (phase == kCGSGesturePhaseChanged) {
        physicalSwipeLog.changed++;
        physicalSwipeLog.lastProgress = progress;
        if (!physicalSwipeLog.loggedMove && progress != 0.0) {
            physicalSwipeLog.loggedMove = true;
            iss_describe_dock_event(event, description, sizeof(description));
            iss_log("physical %s first-move %s", axis, description);
        }
    } else if (phase == kCGSGesturePhaseEnded || phase == kCGSGesturePhaseCancelled) {
        iss_describe_dock_event(event, description, sizeof(description));
        iss_log("physical %s %s changed=%u last_progress=%.4f %s", axis,
                phase == kCGSGesturePhaseEnded ? "ended" : "cancelled",
                physicalSwipeLog.changed, physicalSwipeLog.lastProgress, description);
    }
}

static CGEventRef eventTapCallback(CGEventTapProxy proxy, CGEventType type,
                                   CGEventRef event, void *refcon) {
    (void)refcon;

    // A system/user disable is not a timeout. Never fight permission revocation
    // by re-enabling its filter or completing pending synthetic gestures.
    if (type == kCGEventTapDisabledByUserInput) {
        iss_log("tap disabled-by-user-input");
        iss_suspend_for_permission_change();
        return event;
    }
    if (inputRequiresRestart) return event;
    if (type == kCGEventTapDisabledByTimeout) {
        iss_log("tap disabled-by-timeout count=%u", tapTimeoutCount + 1);
        if (!iss_has_event_access()) {
            iss_suspend_for_permission_change();
            return event;
        }
        if (globalTap) {
            const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
            if (now - tapTimeoutWindow > 5.0) {
                tapTimeoutWindow = now;
                tapTimeoutCount = 0;
            }
            if (++tapTimeoutCount > 3 || !CFMachPortIsValid(globalTap)) {
                iss_suspend_for_permission_change();
                return event;
            }
        }
        vertical_click_reset();
        async_cancel(false);
        if (iss_uses_modern_horizontal_switching()) trackpad_reset();
        interruptedHorizontalSwipe = interruptedHorizontalSwipe || swipeTracking;
        swipeTracking = false;
        swipeFired = false;
        verticalGestureAccelerated = false;
        cmdTabPending = false;
        lastCmdTabKeyDown = 0;
        lastCmdTabRelease = 0;
        activeSystemShortcutKey = -1;
        shiftClickActive = false;
        if (globalTap) CGEventTapEnable(globalTap, true);
        return event;
    }

    // Maccelerate's own macOS 27 overlay fling passes unchanged.
    if ((type == (CGEventType)kCGSEventDockControl || type == (CGEventType)kCGSEventGesture)
        && CGEventGetIntegerValueField(event, kCGEventSourceUserData) == kISSOwnOverlayMarker) {
        return event;
    }

    // Cmd-Tab chooses the app in the Dock. Remember the physical shortcut,
    // then let the Dock receive every event unchanged. The activation observer
    // uses this short-lived marker so Dock clicks and other app activations
    // retain their native Space transition.
    if (type == kCGEventKeyDown) {
        const CGKeyCode keyCode = (CGKeyCode)CGEventGetIntegerValueField(
            event, kCGKeyboardEventKeycode);
        const CGEventFlags flags = CGEventGetFlags(event);
        if (keyCode == 48 && (flags & kCGEventFlagMaskCommand)
            && !(flags & (kCGEventFlagMaskControl | kCGEventFlagMaskAlternate))) {
            cmdTabPending = true;
            lastCmdTabKeyDown = CFAbsoluteTimeGetCurrent();
            lastCmdTabRelease = 0;
        } else if (keyCode == 53) {
            cmdTabPending = false;
            lastCmdTabKeyDown = 0;
        }
    } else if (type == kCGEventLeftMouseDown) {
        cmdTabPending = false;
        lastCmdTabKeyDown = 0;
        lastCmdTabRelease = 0;
    } else if (type == kCGEventFlagsChanged && cmdTabPending
               && !(CGEventGetFlags(event) & kCGEventFlagMaskCommand)) {
        cmdTabPending = false;
        lastCmdTabRelease = CFAbsoluteTimeGetCurrent();
    }

    if (type == kCGEventKeyDown || type == kCGEventKeyUp) {
        CGEventRef result = intercept_system_shortcut(type, event);
        if (result != event) return result;
    }
    if (type == kCGEventLeftMouseDown || type == kCGEventLeftMouseUp) {
        CGEventRef result = intercept_shift_click(type, event);
        if (result != event) return result;
    }

    if (overlay_hotkeys_enabled() &&
        (type == kCGEventKeyDown || type == kCGEventKeyUp)) {
        return translate_physical_overlay_hotkey(proxy, type, event);
    }

    if (type == (CGEventType)kCGSEventDockControl) diagnose_physical_dock_swipe(event);
    if (!swipeOverrideEnabled) return event;
    if (type == kCGEventOtherMouseDown || type == kCGEventOtherMouseUp || type == kCGEventOtherMouseDragged) {
        if (!vertical_click_should_suppress(type, event)) return event;
        if (!iss_has_event_access()) {
            iss_suspend_for_permission_change();
            return event;
        }
        return NULL;
    }

    CGSEventType eventType =
        (CGSEventType)CGEventGetIntegerValueField(event, kCGSEventTypeField);

    const bool recoverPhysicalGesture = iss_uses_modern_horizontal_switching();
    if (recoverPhysicalGesture &&
        (eventType == kCGSEventDockControl || eventType == kCGSEventGesture)) {
        if (iss_is_neutral_gesture_terminal(event)) return event;
        if (!iss_has_event_access()) {
            iss_suspend_for_permission_change();
            return event;
        }
    }

    // Pass through synthetic events (non-HID source). Real gesture events
    // from the trackpad have sourcePid == 0 (HID kernel).
    if (eventType == kCGSEventDockControl || eventType == kCGSEventGesture) {
        pid_t sourcePid = (pid_t)CGEventGetIntegerValueField(event, kCGEventSourceUnixProcessID);
        if (sourcePid != 0) return event;
    }

    if (recoverPhysicalGesture &&
        (eventType == kCGSEventDockControl || eventType == kCGSEventGesture)) {
        int64_t terminalPhase = CGEventGetIntegerValueField(event, kCGEventGesturePhase);
        if (trackpadRecovery.anchor && (terminalPhase == 4 || terminalPhase == 8)) {
            CGEventTimestamp beginTime = CGEventGetTimestamp(trackpadRecovery.anchor);
            CGEventTimestamp eventTime = CGEventGetTimestamp(event);
            if (beginTime && eventTime && eventTime < beginTime) return NULL;
        }
        trackpad_expire_if_due();
        if (inputRequiresRestart) return event;
    }

    if (eventType == kCGSEventDockControl) {
        uint32_t hidType =
            (uint32_t)CGEventGetIntegerValueField(event, kCGEventGestureHIDType);
        if (hidType != kIOHIDEventTypeDockSwipe) return event;

        uint16_t motion =
            (uint16_t)CGEventGetIntegerValueField(event, kCGEventGestureSwipeMotion);
        if (motion == kCGGestureMotionVertical) {
            CGEventRef result = accelerate_physical_vertical_gesture(proxy, event);
            if (inputRequiresRestart) return result;
            if (vertical_gesture_multiplier() > 1.0) {
                const bool accelerated = !iss_requires_event_augmentation() || result == NULL;
                vertical_click_observe(event, accelerated);
            } else vertical_click_reset();
            return result;
        }
        if (motion != kCGGestureMotionHorizontal) return event;

        CGSGesturePhase phase =
            (CGSGesturePhase)CGEventGetIntegerValueField(event, kCGEventGesturePhase);

        if (interruptedHorizontalSwipe) {
            if (phase == kCGSGesturePhaseBegan) {
                interruptedHorizontalSwipe = false;
            } else {
                if (phase == kCGSGesturePhaseEnded || phase == kCGSGesturePhaseCancelled) {
                    interruptedHorizontalSwipe = false;
                    if (recoverPhysicalGesture) {
                        trackpad_finish_physical();
                        horizontalCompanionTail = !horizontalCompanionEnded;
                        return close_physical_gesture(proxy, event);
                    }
                }
                return NULL;
            }
        }

        switch (phase) {
        case kCGSGesturePhaseBegan:
            if (iss_is_expose_active()) {
                if (recoverPhysicalGesture) {
                    uint64_t oldRequest = trackpadRecovery.requestID;
                    trackpad_reset();
                    swipeTracking = false; swipeFired = false;
                    horizontalCompanionTail = false;
                    async_cancel_trackpad_request(oldRequest);
                }
                return event;
            }
            if (recoverPhysicalGesture && !trackpad_begin(event)) {
                swipeTracking = false; swipeFired = false;
                return event;
            }
            horizontalCompanionEnded = false;
            horizontalCompanionTail = false;
            swipeTracking = true;
            swipeFired = false;
            return NULL;

        case kCGSGesturePhaseChanged: {
            if (!swipeTracking) return event;
            if (recoverPhysicalGesture) trackpad_touch();
            if (!swipeFired) {
                double progress =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeProgress);
                if (progress != 0.0) {
                    // Physical progress keeps one sign whatever natural scrolling
                    // is (measured on 27.2.1 with it on: positive = right, as
                    // before). Only posted swipes flip, see the async coordinator.
                    ISSDirection dir = progress > 0 ? ISSDirectionRight : ISSDirectionLeft;
                    iss_log("trackpad request dir=%s from progress=%.4f",
                            iss_direction_name(dir), progress);
                    swipeFired = true;
                    swipe_override_switch(dir);
                }
            }
            return NULL;
        }

        case kCGSGesturePhaseEnded: {
            if (!swipeTracking) return event;
            if (!swipeFired) {
                double velocity =
                    CGEventGetDoubleValueField(event, kCGEventGestureSwipeVelocityX);
                if (velocity != 0.0) {
                    ISSDirection dir = velocity > 0 ? ISSDirectionRight : ISSDirectionLeft;
                    iss_log("trackpad request dir=%s from end-velocity=%.2f",
                            iss_direction_name(dir), velocity);
                    swipeFired = true;
                    swipe_override_switch(dir);
                }
            }
            swipeTracking = false;
            swipeFired = false;
            if (recoverPhysicalGesture) {
                interruptedHorizontalSwipe = false;
                trackpad_finish_physical();
                horizontalCompanionTail = !horizontalCompanionEnded;
                return close_physical_gesture(proxy, event);
            }
            return NULL;
        }

        case kCGSGesturePhaseCancelled:
            if (recoverPhysicalGesture && !swipeTracking) return event;
            swipeTracking = false;
            swipeFired = false;
            if (recoverPhysicalGesture) {
                interruptedHorizontalSwipe = false;
                trackpad_finish_physical();
                horizontalCompanionTail = !horizontalCompanionEnded;
                return close_physical_gesture(proxy, event);
            }
            return NULL;

        default:
            return swipeTracking ? NULL : event;
        }
    }

    if (eventType == kCGSEventGesture) vertical_click_companion(event);
    if (recoverPhysicalGesture && eventType == kCGSEventGesture &&
        !swipeTracking && !trackpadRecovery.anchor &&
        CGEventGetIntegerValueField(event, kCGEventGesturePhase) == kCGSGesturePhaseBegan) {
        // A fresh companion stream is unrelated to the missing previous tail.
        horizontalCompanionTail = false;
    }
    if (recoverPhysicalGesture && eventType == kCGSEventGesture &&
        (swipeTracking || horizontalCompanionTail)) {
        int64_t phase = CGEventGetIntegerValueField(event, kCGEventGesturePhase);
        if (phase == kCGSGesturePhaseEnded || phase == kCGSGesturePhaseCancelled) {
            if (horizontalCompanionEnded) return NULL;
            horizontalCompanionEnded = true;
            horizontalCompanionTail = false;
            return close_physical_gesture(proxy, event);
        }
    }
    // Suppress nonterminal companion events only while tracking this swipe.
    if (eventType == kCGSEventGesture && (swipeTracking ||
        (recoverPhysicalGesture && trackpadRecovery.anchor && interruptedHorizontalSwipe))) {
        return NULL;
    }

    return event;
}

static bool cgs_symbols_available(void) {
    return (&CGSMainConnectionID != NULL) &&
           (&CGSGetActiveSpace != NULL) &&
           (&CGSCopyManagedDisplaySpaces != NULL);
}

static bool extract_space_info_from_display(CFDictionaryRef displayDict,
                                            CGSSpaceID activeSpace,
                                            bool hasActiveSpace,
                                            ISSSpaceInfo *outInfo) {
    if (!displayDict || !outInfo) {
        return false;
    }

    memset(outInfo->displayID, 0, sizeof(outInfo->displayID));
    CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
    if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()) {
        CFStringGetCString(identifier, outInfo->displayID, sizeof(outInfo->displayID), kCFStringEncodingUTF8);
    }

    const void *spacesValue = CFDictionaryGetValue(displayDict, CFSTR("Spaces"));
    if (!spacesValue || CFGetTypeID(spacesValue) != CFArrayGetTypeID()) {
        return false;
    }

    // Try to get current space from display dict (more accurate per-display)
    CGSSpaceID displayActiveSpace = 0;
    const void *currentSpaceValue = CFDictionaryGetValue(displayDict, CFSTR("Current Space"));
    if (currentSpaceValue && CFGetTypeID(currentSpaceValue) == CFDictionaryGetTypeID()) {
        CFDictionaryRef currentSpaceDict = (CFDictionaryRef)currentSpaceValue;
        CFNumberRef currentSpaceID = (CFNumberRef)CFDictionaryGetValue(currentSpaceDict, CFSTR("id64"));
        if (currentSpaceID && CFGetTypeID(currentSpaceID) == CFNumberGetTypeID()) {
            CFNumberGetValue(currentSpaceID, kCFNumberSInt64Type, &displayActiveSpace);
        }
    }
    
    // Use display-specific active space if available, otherwise use global
    CGSSpaceID targetActiveSpace = displayActiveSpace != 0 ? displayActiveSpace : activeSpace;
    bool hasTargetActiveSpace = displayActiveSpace != 0 || hasActiveSpace;

    CFArrayRef spaces = (CFArrayRef)spacesValue;
    const CFIndex spaceCount = CFArrayGetCount(spaces);

    unsigned int totalSpaces = 0;
    unsigned int activeIndex = 0;
    bool foundActive = false;

    for (CFIndex i = 0; i < spaceCount; i++) {
        const void *spaceValue = CFArrayGetValueAtIndex(spaces, i);
        if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef spaceDict = (CFDictionaryRef)spaceValue;
        CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(spaceDict, CFSTR("id64"));
        if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) {
            continue;
        }

        CGSSpaceID candidate = 0;
        if (CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) {
            if (!foundActive && hasTargetActiveSpace && candidate == targetActiveSpace) {
                activeIndex = totalSpaces;
                foundActive = true;
            }
            totalSpaces++;
        }
    }

    if (totalSpaces == 0 || (hasTargetActiveSpace && !foundActive)) {
        return false;
    }

    outInfo->spaceCount = totalSpaces;
    outInfo->currentIndex = foundActive ? activeIndex : 0;
    return true;
}

static bool load_space_info_for_display(ISSSpaceInfo *info, bool useCursorDisplay) {
    if (!cgs_symbols_available()) {
        fprintf(stderr, "ISS: required CGS symbols missing\n");
        return false;
    }

    CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        fprintf(stderr, "ISS: CGSMainConnectionID returned 0\n");
        return false;
    }

    CGSSpaceID activeSpace = 0;
    bool hasActiveSpace = false;
    if (&CGSGetActiveSpace != NULL) {
        activeSpace = CGSGetActiveSpace(connection);
        if (activeSpace != 0) {
            hasActiveSpace = true;
        } else {
            fprintf(stderr, "ISS: CGSGetActiveSpace returned 0\n");
            return false;
        }
    }

    // Get display identifier based on mode
    CFStringRef activeDisplayIdentifier = NULL;
    
    if (useCursorDisplay) {
        // Get display where cursor is located
        CGEventRef tempEvent = CGEventCreate(NULL);
        CGPoint cursorLocation = CGEventGetLocation(tempEvent);
        CFRelease(tempEvent);
        
        CGDirectDisplayID cursorDisplay = 0;
        uint32_t cursorDisplayCount = 0;
        
        if (CGGetDisplaysWithPoint(cursorLocation, 1, &cursorDisplay, &cursorDisplayCount) == kCGErrorSuccess && cursorDisplayCount > 0) {
            CFUUIDRef displayUUID = CGDisplayCreateUUIDFromDisplayID(cursorDisplay);
            if (displayUUID) {
                activeDisplayIdentifier = CFUUIDCreateString(NULL, displayUUID);
                CFRelease(displayUUID);
            }
        }
    } else {
        // Get menubar display
        if (&CGSCopyActiveMenuBarDisplayIdentifier != NULL) {
            activeDisplayIdentifier = CGSCopyActiveMenuBarDisplayIdentifier(connection);
        }
    }

    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, activeDisplayIdentifier);
    if (!displays && activeDisplayIdentifier) {
        displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    }
    if (!displays) {
        if (activeDisplayIdentifier) {
            CFRelease(activeDisplayIdentifier);
        }
        return false;
    }

    const CFIndex displayCount = CFArrayGetCount(displays);
    CFDictionaryRef targetDisplay = NULL;
    CFDictionaryRef fallbackDisplay = NULL;

    for (CFIndex i = 0; i < displayCount; i++) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, i);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;

        if (!fallbackDisplay) {
            fallbackDisplay = displayDict;
        }

        if (!activeDisplayIdentifier || targetDisplay) {
            continue;
        }

        CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(displayDict, CFSTR("Display Identifier"));
        if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, activeDisplayIdentifier)) {
            targetDisplay = displayDict;
        }
    }

    if (!targetDisplay) {
        targetDisplay = fallbackDisplay;
    }

    bool success = false;
    if (targetDisplay) {
        success = extract_space_info_from_display(targetDisplay, activeSpace, hasActiveSpace, info);
    }

    if (activeDisplayIdentifier) {
        CFRelease(activeDisplayIdentifier);
    }
    CFRelease(displays);

    return success;
}

static bool load_space_info_for_identifier(ISSSpaceInfo *info, const char *displayID) {
    if (!info || !displayID || !cgs_symbols_available()) {
        return false;
    }

    const CGSConnectionID connection = CGSMainConnectionID();
    if (connection == 0) {
        return false;
    }

    const CGSSpaceID activeSpace = CGSGetActiveSpace(connection);
    const bool hasActiveSpace = activeSpace != 0;
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    CFStringRef wantedID = CFStringCreateWithCString(
        NULL, displayID, kCFStringEncodingUTF8);
    if (!displays || !wantedID) {
        if (displays) CFRelease(displays);
        if (wantedID) CFRelease(wantedID);
        return false;
    }

    bool success = false;
    const CFIndex displayCount = CFArrayGetCount(displays);
    for (CFIndex i = 0; i < displayCount; i++) {
        const void *displayValue = CFArrayGetValueAtIndex(displays, i);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) {
            continue;
        }

        CFDictionaryRef displayDict = (CFDictionaryRef)displayValue;
        CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(
            displayDict, CFSTR("Display Identifier"));
        if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID()
            && CFEqual(identifier, wantedID)) {
            success = extract_space_info_from_display(
                displayDict, activeSpace, hasActiveSpace, info);
            break;
        }
    }

    CFRelease(wantedID);
    CFRelease(displays);
    return success;
}

static bool iss_should_block_switch(const ISSSpaceInfo *info, ISSDirection direction) {
    if (!info) {
        return false;
    }
    if (info->spaceCount == 0) {
        return true;
    }

    unsigned int predicted;
    unsigned int current = get_prediction(info->displayID, &predicted) ? predicted : info->currentIndex;

    if (direction == ISSDirectionLeft) {
        return current == 0;
    }

    return current + 1 >= info->spaceCount;
}

bool iss_can_move(ISSSpaceInfo info, ISSDirection direction) {
    return !iss_should_block_switch(&info, direction);
}

static bool iss_post_dock_swipe_at(CGSGesturePhase phase, ISSDirection direction, double velocity,
                                    const CGPoint *location) {
    if (!iss_has_event_access() || inputRequiresRestart) {
        iss_suspend_for_permission_change();
        return false;
    }
    const bool isRight = (direction == ISSDirectionRight);

    // Preserve the library's direction sign in the serialized macOS 27 path.
    // The original prototype inverted it, so a right request hit the left
    // boundary on build 26A5388g.
    double progress = iss_requires_event_augmentation()
                                ? (isRight ? 0.000016 : -0.000016)
                                : (isRight ? (double)FLT_TRUE_MIN : -(double)FLT_TRUE_MIN);
    // On macOS 27 and later, near-zero progress skips the slide even at Fast/Faster speeds.
    // Commit visible progress for those presets; reserve the zero-distance
    // fling for Instant. Velocity is the request snapshot, so a preference
    // change cannot mix two progress modes within an in-flight gesture.
    if (iss_uses_modern_horizontal_switching() && velocity < 9999.0) {
        progress = isRight ? 1.0 : -1.0;
    }

    // Velocity of gesture based on speed setting
    const double vel = isRight ? velocity : -velocity;
    const double modernVel = isRight ? velocity : -velocity;
    iss_log("post phase=%u posted_dir=%s progress=%.6f velocity=%.1f modern=%d",
            (unsigned)phase, iss_direction_name(direction), progress,
            iss_requires_event_augmentation()
                ? (phase == kCGSGesturePhaseEnded ? modernVel : 0.0) : vel,
            iss_requires_event_augmentation());

    CGEventRef ev = CGEventCreate(NULL);
    if (!ev) {
        return false;
    }
    if (location) CGEventSetLocation(ev, *location);
    CGEventSetIntegerValueField(ev, kCGSEventTypeField, kCGSEventDockControl);
    CGEventSetIntegerValueField(ev, kCGEventGestureHIDType, kIOHIDEventTypeDockSwipe);
    CGEventSetIntegerValueField(ev, kCGEventGesturePhase, phase);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeProgress, progress);
    CGEventSetIntegerValueField(ev, kCGEventGestureSwipeMotion, kCGGestureMotionHorizontal);

    if (iss_requires_event_augmentation()) {
        CGEventSetIntegerValueField(ev, kCGEventGesturePhaseAlias, phase);
        CGEventSetDoubleValueField(ev, kCGEventGestureZoomDeltaY, 3.0);
        CGEventSetDoubleValueField(ev, kCGEventSourceUnixProcessIDAlias,
                                    (double)mach_absolute_time());
        CGEventSetDoubleValueField(ev, kCGEventGestureSwipePositionX, 0.1);

        // Match FasterSwiper: only the Ended event carries velocity.
        if (phase == kCGSGesturePhaseEnded) {
            CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, modernVel);
        }

        CGEventRef augmented = iss_augment_dock_swipe_event(ev);
        CFRelease(ev);
        if (!augmented) {
            return false;
        }
        CGEventPost(kCGSessionEventTap, augmented);
        CFRelease(augmented);
        return true;
    }

    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityX, vel);
    CGEventSetDoubleValueField(ev, kCGEventGestureSwipeVelocityY, vel);
    CGEventPost(kCGSessionEventTap, ev);
    CFRelease(ev);
    return true;
}

static bool iss_post_dock_swipe(CGSGesturePhase phase, ISSDirection direction, double velocity) {
    return iss_post_dock_swipe_at(phase, direction, velocity, NULL);
}

static bool iss_perform_switch_gesture(ISSDirection direction, double velocity) {
    // Send three gesture events--began, changed, and ended
    // If we only send two then mission control doesn't work.
    // macOS 27 drops augmented phases posted back-to-back.
    const bool requiresAugmentation = iss_requires_event_augmentation();
    const useconds_t phaseDelay = requiresAugmentation ? 10000 : 0;
    const double effectiveVelocity = iss_horizontal_switch_velocity(velocity);
    // macOS 27+: the Dock reads the posted sign through natural scrolling.
    const ISSDirection posted = iss_horizontal_direction_factor() < 0
        ? (direction == ISSDirectionRight ? ISSDirectionLeft : ISSDirectionRight)
        : direction;

    if (!iss_post_dock_swipe(kCGSGesturePhaseBegan, posted,
                             effectiveVelocity)) {
        return false;
    }
    if (phaseDelay) usleep(phaseDelay);

    if (!iss_post_dock_swipe(kCGSGesturePhaseChanged, posted,
                             effectiveVelocity)) {
        return false;
    }
    if (phaseDelay) usleep(phaseDelay);

    return iss_post_dock_swipe(kCGSGesturePhaseEnded, posted,
                               effectiveVelocity);
}

/** @brief Walks a CGWindowListCopyWindowInfo result
 *
 * Used for trying to determine if Exposé or Mission Control is active.
 *
 * @param windowList The window list to scan
 * @param outLayer18Count The count of layer-18 windows
 * @param outLayer20Count The count of layer-20 windows
 */
static void scan_dock_window_list(CFArrayRef windowList,
                                  int *outLayer18Count,
                                  int *outLayer20Count) {
    *outLayer18Count = 0;
    *outLayer20Count = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("Dock"))) continue;
        int layer = 0;
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(info, CFSTR("kCGWindowLayer"));
        if (layerNum) {
            CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
        }
        if (layer == 18) {
            (*outLayer18Count)++;
            continue;
        }
        if (layer == 20) {
            (*outLayer20Count)++;
        }
    }
}

// Testable helpers
bool iss_is_expose_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // App Exposé: layer-18 present, at least one layer-20, AND count(layer=20) <= count(layer=18)
    return layer18Count > 0 && layer20Count > 0 && layer20Count <= layer18Count;
}

bool iss_is_mission_control_detected_in_window_list(CFArrayRef windowList) {
    int layer18Count = 0;
    int layer20Count = 0;
    scan_dock_window_list(windowList, &layer18Count, &layer20Count);
    // Mission Control: layer-18 present AND count(layer=20) > count(layer=18)
    return layer18Count > 0 && layer20Count > layer18Count;
}

// macOS 27 moved the overviews to the WindowManager process: a display-sized
// layer-19 shield in both, plus the layer-14 Spaces bar in Mission Control
// (measured on 27.2.1 with one display; owner names need no screen recording,
// window names would). The Dock keeps one display-sized layer-20 window.
static void scan_window_manager_overview(CFArrayRef windowList, int *outShields,
                                         int *outSpacesBars) {
    *outShields = 0;
    *outSpacesBars = 0;
    CFIndex count = CFArrayGetCount(windowList);
    for (CFIndex i = 0; i < count; i++) {
        CFDictionaryRef info = (CFDictionaryRef)CFArrayGetValueAtIndex(windowList, i);
        CFStringRef owner = (CFStringRef)CFDictionaryGetValue(info, CFSTR("kCGWindowOwnerName"));
        if (!owner || !CFEqual(owner, CFSTR("WindowManager"))) continue;
        int layer = 0;
        CFNumberRef layerNum = (CFNumberRef)CFDictionaryGetValue(info, CFSTR("kCGWindowLayer"));
        if (layerNum) CFNumberGetValue(layerNum, kCFNumberIntType, &layer);
        CGRect bounds = CGRectZero;
        CFDictionaryRef boundsInfo = (CFDictionaryRef)CFDictionaryGetValue(info, CFSTR("kCGWindowBounds"));
        if (boundsInfo) CGRectMakeWithDictionaryRepresentation(boundsInfo, &bounds);
        if (layer == 19 && bounds.size.width >= 640 && bounds.size.height >= 400) (*outShields)++;
        if (layer == 14 && bounds.size.width >= 320 && bounds.size.height > 0) (*outSpacesBars)++;
    }
}

bool iss_is_expose_detected_in_window_list_macos27(CFArrayRef windowList) {
    int shields = 0, bars = 0;
    scan_window_manager_overview(windowList, &shields, &bars);
    return shields > 0 && bars == 0;
}

bool iss_is_mission_control_detected_in_window_list_macos27(CFArrayRef windowList) {
    int shields = 0, bars = 0;
    scan_window_manager_overview(windowList, &shields, &bars);
    return shields > 0 && bars > 0;
}

static bool expose_detected_for_current_os(CFArrayRef windowList) {
    return iss_requires_event_augmentation()
        ? iss_is_expose_detected_in_window_list_macos27(windowList)
        : iss_is_expose_detected_in_window_list(windowList);
}

static bool mission_control_detected_for_current_os(CFArrayRef windowList) {
    return iss_requires_event_augmentation()
        ? iss_is_mission_control_detected_in_window_list_macos27(windowList)
        : iss_is_mission_control_detected_in_window_list(windowList);
}

/// Returns true when App Exposé is active (1-2 layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_expose_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = expose_detected_for_current_os(windowList);
    CFRelease(windowList);
    return result;
}

/// Returns true when Mission Control is active (3+ layer-20 windows)
/// This heuristic is empirical and may not work in all cases.
bool iss_is_mission_control_active(void) {
    if (!overlayDetectionEnabled) return false;
    CFArrayRef windowList = CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    if (!windowList) return false;
    bool result = mission_control_detected_for_current_os(windowList);
    CFRelease(windowList);
    return result;
}

void iss_set_overlay_detection_enabled(bool enabled) {
    overlayDetectionEnabled = enabled;
}

#include "async_switch.h"

bool iss_has_event_access(void) {
    return AXIsProcessTrusted() && CGPreflightPostEventAccess();
}
bool iss_input_requires_restart(void) { return inputRequiresRestart; }
bool iss_is_active(void) {
    return !inputRequiresRestart && globalTap && CFMachPortIsValid(globalTap)
        && CGEventTapIsEnabled(globalTap);
}
void iss_suspend_for_permission_change(void) {
    if (!inputRequiresRestart)
        iss_log("input suspended: accessibility=%d post_access=%d",
                AXIsProcessTrusted(), CGPreflightPostEventAccess());
    inputRequiresRestart = true;
    iss_destroy();
}

bool iss_init(void) {
    if (inputRequiresRestart) return false;
    // CGEventTapCreate may silently remove unauthorized event types. Do not
    // accept a partial tap before the initial Accessibility grant.
    if (!iss_has_event_access()) {
        if (globalTap) iss_suspend_for_permission_change();
        return false;
    }
    if (globalTap) {
        if (iss_is_active()) return true;
        iss_suspend_for_permission_change();
        return false;
    }

    if (!predictionsDict) {
        predictionsDict = CFDictionaryCreateMutable(NULL, 0, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }

    CGEventMask mask = CGEventMaskBit(kCGEventKeyDown) |
        CGEventMaskBit(kCGEventKeyUp) | CGEventMaskBit(kCGEventFlagsChanged)
        | CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp)
        | CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp)
        | CGEventMaskBit(kCGEventOtherMouseDragged)
        | (1ULL << kCGSEventGesture) | (1ULL << kCGSEventDockControl);
    globalTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionDefault,
        mask,
        eventTapCallback,
        NULL
    );

    if (!globalTap) {
        return false;
    }

    globalSource = CFMachPortCreateRunLoopSource(NULL, globalTap, 0);
    if (!globalSource || !iss_has_event_access()) {
        iss_suspend_for_permission_change();
        return false;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
    CGEventTapEnable(globalTap, true);

    if (!iss_is_active()) {
        iss_suspend_for_permission_change();
        return false;
    }
    iss_log("event tap active modern=%d natural=%d factor=%.0f",
            iss_requires_event_augmentation(), iss_natural_scrolling(),
            iss_horizontal_direction_factor());
    return true;
}

void iss_destroy(void) {
    // Disconnect input before running cancellation callbacks.
    if (globalTap) CGEventTapEnable(globalTap, false);
    vertical_click_reset();
    trackpad_reset();
    async_shutdown();
    swipeTracking = false;
    swipeFired = false;
    verticalGestureAccelerated = false;
    interruptedHorizontalSwipe = false;
    horizontalCompanionEnded = false;
    horizontalCompanionTail = false;
    cmdTabPending = false;
    lastCmdTabKeyDown = 0;
    lastCmdTabRelease = 0;
    activeOverlayHotkey = -1;
    activeOverlayHotkeyWasAccelerated = false;
    activeSystemShortcutKey = -1;
    shiftClickActive = false;
    if (predictionsDict) {
        CFRelease(predictionsDict);
        predictionsDict = NULL;
    }
    if (globalTap) {
        CGEventTapEnable(globalTap, false);
        if (globalSource) {
            CFRunLoopRemoveSource(CFRunLoopGetMain(), globalSource, kCFRunLoopCommonModes);
            CFRelease(globalSource);
            globalSource = NULL;
        }
        CFMachPortInvalidate(globalTap);
        CFRelease(globalTap);
        globalTap = NULL;
    }
}

bool iss_get_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, true);
}

bool iss_get_menubar_space_info(ISSSpaceInfo *info) {
    if (!info) {
        return false;
    }

    memset(info, 0, sizeof(*info));
    return load_space_info_for_display(info, false);
}

static bool iss_wait_for_space_index(const char *displayID, unsigned int targetIndex) {
    const CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + kSpaceSwitchConfirmationTimeout;

    do {
        // Let the Dock consume the gesture while keeping the menu-bar app's
        // main runloop responsive. This also makes the short-lived CLI work.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, kSpaceSwitchPollInterval, false);

        ISSSpaceInfo current;
        memset(&current, 0, sizeof(current));
        if (load_space_info_for_identifier(&current, displayID)
            && current.currentIndex == targetIndex) {
            return true;
        }
    } while (CFAbsoluteTimeGetCurrent() < deadline);

    fprintf(stderr, "ISS: timed out waiting for Space index %u\n", targetIndex);
    return false;
}

static bool iss_switch_with_info(const ISSSpaceInfo *info, ISSDirection direction) {
    if (iss_should_block_switch(info, direction)) {
        return false;
    }

    unsigned int predicted;
    const unsigned int current = get_prediction(info->displayID, &predicted)
                                     ? predicted
                                     : info->currentIndex;
    const unsigned int target = direction == ISSDirectionLeft ? current - 1 : current + 1;

    if (!iss_perform_switch_gesture(direction, gestureSpeed)) {
        return false;
    }

    return !iss_requires_event_augmentation()
        || iss_wait_for_space_index(info->displayID, target);
}

bool iss_switch(ISSDirection direction) {
    if (inputRequiresRestart || !iss_has_event_access()) return false;
    if (async_busy()) return false;
    ISSSpaceInfo info;
    if (iss_get_space_info(&info)) {
        unsigned int predicted;
        unsigned int current = get_prediction(info.displayID, &predicted) ? predicted : info.currentIndex;
        unsigned int target = direction == ISSDirectionLeft ? current - 1 : current + 1;

        if (!iss_switch_with_info(&info, direction)) {
            return false;
        }
        set_prediction(info.displayID, target);
        statistics_record(ISSStatisticSpaceSwitch);
        if (switchCallback) { switchCallback(target); }
        return true;
    }

    return iss_perform_switch_gesture(direction, gestureSpeed);
}

static bool iss_switch_to_index_internal(unsigned int targetIndex, bool notify,
                                         bool usePrediction) {
    if (inputRequiresRestart || !iss_has_event_access()) return false;
    if (async_busy()) return false;
    ISSSpaceInfo info;
    if (!iss_get_space_info(&info)) {
        return false;
    }

    assert(info.spaceCount > 0);

    if (targetIndex >= info.spaceCount) {
        return false;
    }

    unsigned int predicted;
    unsigned int currentIndex = usePrediction
        && get_prediction(info.displayID, &predicted) ? predicted : info.currentIndex;

    if (currentIndex == targetIndex) {
        return true;
    }

    ISSDirection direction = currentIndex < targetIndex ? ISSDirectionRight : ISSDirectionLeft;
    unsigned int steps = direction == ISSDirectionRight ? (targetIndex - currentIndex) : (currentIndex - targetIndex);

    // Multiply velocity by number of steps for faster multi-space switching
    double velocity = gestureSpeed * steps;

    for (unsigned int i = 0; i < steps; i++) {
        if (!iss_perform_switch_gesture(direction, velocity)) {
            return false;
        }
        if (iss_requires_event_augmentation()) {
            const unsigned int expectedIndex = direction == ISSDirectionRight
                                                   ? currentIndex + i + 1
                                                   : currentIndex - i - 1;
            if (!iss_wait_for_space_index(info.displayID, expectedIndex)) {
                return false;
            }
        }
    }

    set_prediction(info.displayID, targetIndex);
    statistics_record(notify ? ISSStatisticSpaceSwitch : ISSStatisticAppSwitch);
    if (notify && switchCallback) { switchCallback(targetIndex); }
    return true;
}

bool iss_switch_to_index(unsigned int targetIndex) {
    return iss_switch_to_index_internal(targetIndex, true, true);
}

// Like yabai's SIP-enabled focus path, macOS owns the app selection and a
// fast Dock gesture gets to the activated app's Space first. We use the ISS
// gesture implementation already present here. Space membership has no public
// API, so keep the private lookup optional and decline uncertain destinations.
static ISSCopySpacesForWindows copy_spaces_for_windows(void) {
    static ISSCopySpacesForWindows function = NULL;
    static bool resolved = false;
    if (!resolved) {
        resolved = true;
        void *skyLight = dlopen(
            "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
            RTLD_LAZY | RTLD_LOCAL);
        if (skyLight) {
            function = (ISSCopySpacesForWindows)dlsym(
                skyLight, "SLSCopySpacesForWindows");
        }
    }
    return function;
}

static CGSSpaceID single_space_for_window(CGSConnectionID connection,
                                          CGWindowID windowID,
                                          ISSCopySpacesForWindows copySpaces,
                                          bool *multipleSpaces) {
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &windowID);
    if (!number) return 0;
    CFArrayRef ids = CFArrayCreate(NULL, (const void **)&number, 1,
                                   &kCFTypeArrayCallBacks);
    CFRelease(number);
    if (!ids) return 0;

    // 7 includes ordinary desktop, full-screen and system-managed Spaces.
    CFArrayRef spaces = copySpaces(connection, 7, ids);
    CFRelease(ids);
    if (!spaces) return 0;

    CGSSpaceID spaceID = 0;
    if (CFArrayGetCount(spaces) > 1) {
        *multipleSpaces = true;
    } else if (CFArrayGetCount(spaces) == 1) {
        CFTypeRef value = CFArrayGetValueAtIndex(spaces, 0);
        if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &spaceID);
        }
    }
    CFRelease(spaces);
    return spaceID;
}

static bool cursor_display_index_for_space(CGSSpaceID spaceID,
                                            const ISSSpaceInfo *info,
                                            unsigned int *outIndex) {
    const CGSConnectionID connection = CGSMainConnectionID();
    CFArrayRef displays = CGSCopyManagedDisplaySpaces(connection, NULL);
    if (!displays) return false;

    bool found = false;
    for (CFIndex i = 0; i < CFArrayGetCount(displays) && !found; ++i) {
        CFTypeRef displayValue = CFArrayGetValueAtIndex(displays, i);
        if (!displayValue || CFGetTypeID(displayValue) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef display = (CFDictionaryRef)displayValue;
        CFStringRef identifier = (CFStringRef)CFDictionaryGetValue(
            display, CFSTR("Display Identifier"));
        if (!identifier || CFGetTypeID(identifier) != CFStringGetTypeID()) continue;
        char displayID[sizeof(info->displayID)] = {0};
        if (!CFStringGetCString(identifier, displayID, sizeof(displayID),
                                kCFStringEncodingUTF8)
            || strcmp(displayID, info->displayID) != 0) continue;

        CFArrayRef spaces = (CFArrayRef)CFDictionaryGetValue(display, CFSTR("Spaces"));
        if (!spaces || CFGetTypeID(spaces) != CFArrayGetTypeID()) break;
        unsigned int index = 0;
        for (CFIndex j = 0; j < CFArrayGetCount(spaces); ++j) {
            CFTypeRef spaceValue = CFArrayGetValueAtIndex(spaces, j);
            if (!spaceValue || CFGetTypeID(spaceValue) != CFDictionaryGetTypeID()) continue;
            CFNumberRef idNumber = (CFNumberRef)CFDictionaryGetValue(
                (CFDictionaryRef)spaceValue, CFSTR("id64"));
            if (!idNumber || CFGetTypeID(idNumber) != CFNumberGetTypeID()) continue;
            CGSSpaceID candidate = 0;
            if (!CFNumberGetValue(idNumber, kCFNumberSInt64Type, &candidate)) continue;
            if (candidate == spaceID && index < info->spaceCount) {
                *outIndex = index;
                found = true;
                break;
            }
            ++index;
        }
        break;
    }
    CFRelease(displays);
    return found;
}

static bool resolve_cmd_tab_destination(pid_t pid, unsigned int *outIndex) {
    const CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    const bool recentShortcut =
        (lastCmdTabRelease > 0
         && now - lastCmdTabRelease <= kCmdTabActivationWindow)
        || (cmdTabPending && lastCmdTabKeyDown > 0
            && now - lastCmdTabKeyDown <= kCmdTabActivationWindow);
    cmdTabPending = false;
    lastCmdTabKeyDown = 0;
    lastCmdTabRelease = 0;
    if (pid <= 0 || !recentShortcut || !cgs_symbols_available()) return false;

    ISSCopySpacesForWindows copySpaces = copy_spaces_for_windows();
    if (!copySpaces) return false;

    ISSSpaceInfo info;
    if (!iss_get_space_info(&info) || !info.displayID[0]) return false;

    CFArrayRef windows = CGWindowListCopyWindowInfo(
        kCGWindowListOptionAll, kCGNullWindowID);
    if (!windows) return false;

    const CGSConnectionID connection = CGSMainConnectionID();
    CGSSpaceID destination = 0;
    bool ambiguous = false;
    for (CFIndex i = 0; i < CFArrayGetCount(windows); ++i) {
        CFTypeRef value = CFArrayGetValueAtIndex(windows, i);
        if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef window = (CFDictionaryRef)value;
        CFNumberRef owner = (CFNumberRef)CFDictionaryGetValue(
            window, kCGWindowOwnerPID);
        CFNumberRef layer = (CFNumberRef)CFDictionaryGetValue(
            window, kCGWindowLayer);
        int32_t ownerPID = 0, windowLayer = -1;
        if (!owner || !layer || CFGetTypeID(owner) != CFNumberGetTypeID()
            || CFGetTypeID(layer) != CFNumberGetTypeID()
            || !CFNumberGetValue(owner, kCFNumberSInt32Type, &ownerPID)
            || !CFNumberGetValue(layer, kCFNumberSInt32Type, &windowLayer)
            || ownerPID != pid || windowLayer != 0) continue;

        CFNumberRef alpha = (CFNumberRef)CFDictionaryGetValue(
            window, kCGWindowAlpha);
        double opacity = 1.0;
        if (alpha && CFGetTypeID(alpha) == CFNumberGetTypeID()
            && CFNumberGetValue(alpha, kCFNumberDoubleType, &opacity)
            && opacity <= 0.0) continue;

        CFNumberRef number = (CFNumberRef)CFDictionaryGetValue(
            window, kCGWindowNumber);
        CGWindowID windowID = 0;
        if (!number || CFGetTypeID(number) != CFNumberGetTypeID()
            || !CFNumberGetValue(number, kCFNumberSInt32Type, &windowID)) continue;
        bool multipleSpaces = false;
        CGSSpaceID spaceID = single_space_for_window(
            connection, windowID, copySpaces, &multipleSpaces);
        if (multipleSpaces) {
            ambiguous = true;
            break;
        }
        if (!spaceID) continue;
        if (destination && destination != spaceID) {
            ambiguous = true;
            break;
        }
        destination = spaceID;
    }
    CFRelease(windows);

    unsigned int index = 0;
    if (ambiguous || !destination
        || !cursor_display_index_for_space(destination, &info, &index)
        || index == info.currentIndex) return false;

    *outIndex = index;
    return true;
}

bool iss_follow_cmd_tab_application(pid_t pid) {
    if (inputRequiresRestart || !iss_has_event_access()) return false;
    if (async_busy()) return false;
    unsigned int index;
    // Keep the original synchronous CLI/legacy semantics and eligibility.
    return resolve_cmd_tab_destination(pid, &index)
        && iss_switch_to_index_internal(index, false, false);
}

uint64_t iss_request_follow_cmd_tab_application(pid_t pid,
                                               ISSSwitchCompletion completion) {
    if (!iss_uses_async_switching() || !pthread_main_np() || asyncDelivering
        || inputRequiresRestart || !iss_has_event_access()) return 0;
    unsigned int index;
    if (!resolve_cmd_tab_destination(pid, &index)) return 0;
    return iss_request_switch_to_index(index, ISSSwitchSourceCmdTab, completion);
}

void iss_set_swipe_override(bool enabled) {
    if (!enabled) vertical_click_reset();
    if (!enabled) trackpad_reset();
    if (!enabled) async_cancel(true);
    swipeOverrideEnabled = enabled;
    if (!enabled) {
        swipeTracking = false;
        swipeFired = false;
        verticalGestureAccelerated = false;
        interruptedHorizontalSwipe = false;
        horizontalCompanionEnded = false;
        horizontalCompanionTail = false;
    }
}

void iss_set_overlay_hotkey(ISSOverlayMode mode, unsigned int keyCode,
                            uint64_t modifiers, bool enabled) {
    if (!valid_overlay_mode(mode)) return;
    overlayHotkeys[mode].enabled = enabled;
    overlayHotkeys[mode].keyCode = (CGKeyCode)keyCode;
    overlayHotkeys[mode].modifiers =
        (CGEventFlags)modifiers & kRelevantHotkeyFlags;
    if (!enabled && activeOverlayHotkey == (int)mode) activeOverlayHotkey = -1;
}

void iss_set_system_overlay_hotkey(ISSOverlayMode mode, unsigned int keyCode,
                                   uint64_t modifiers, bool enabled) {
    if (!valid_overlay_mode(mode)) return;
    systemOverlayHotkeys[mode].enabled = enabled;
    systemOverlayHotkeys[mode].keyCode = (CGKeyCode)keyCode;
    systemOverlayHotkeys[mode].modifiers =
        (CGEventFlags)modifiers & kRelevantHotkeyFlags;
    if (!enabled && activeOverlayHotkey == (int)mode) activeOverlayHotkey = -1;
}

void iss_set_system_shortcut(ISSSystemShortcut shortcut, unsigned int keyCode,
                             uint64_t modifiers, bool enabled) {
    if ((int)shortcut < 0 || shortcut >= ISSSystemShortcutCount) return;
    systemShortcuts[shortcut].enabled = enabled;
    systemShortcuts[shortcut].keyCode = (CGKeyCode)keyCode;
    systemShortcuts[shortcut].modifiers =
        (CGEventFlags)modifiers & kRelevantHotkeyFlags;
}

void iss_set_system_shortcut_callback(ISSSystemShortcutCallback callback) {
    systemShortcutCallback = callback;
    if (!callback) activeSystemShortcutKey = -1;
}

void iss_set_shift_click_callback(ISSShiftClickCallback callback) {
    shiftClickCallback = callback;
    if (!callback) shiftClickActive = false;
}

void iss_set_gesture_speed(double speed) {
    gestureSpeed = speed;
}

void iss_set_overlay_acceleration(bool enabled) {
    overlayAccelerationEnabled = enabled;
}

void iss_reset_predictions(void) {
    if (predictionsDict) {
        CFDictionaryRemoveAllValues(predictionsDict);
    }
    // A delayed Space notification may clear the CLI prediction, but must not
    // erase the asynchronous app's newer goal or shorten its gesture phases.
    if (pthread_main_np() && asyncRequest.id &&
        (!asyncStep.active || asyncStep.nextPhase == kCGSGesturePhaseNone)) {
        async_trace("observation-hint", -1);
        async_schedule(0);
    }
}

void iss_set_switch_callback(ISSSwitchCallback callback) {
    switchCallback = callback;
}

void iss_copy_spaces_description(char *buffer, size_t length) {
    if (!buffer || !length) return;
    buffer[0] = '\0';
    if (!cgs_symbols_available()) { snprintf(buffer, length, "CGS unavailable"); return; }
    const CGSConnectionID connection = CGSMainConnectionID();
    CFArrayRef displays = connection ? CGSCopyManagedDisplaySpaces(connection, NULL) : NULL;
    if (!displays) { snprintf(buffer, length, "no managed displays"); return; }
    size_t used = 0;
    int written = snprintf(buffer, length, "active=%llu",
                           (unsigned long long)CGSGetActiveSpace(connection));
    if (written > 0) used = (size_t)written;
    for (CFIndex d = 0; d < CFArrayGetCount(displays) && used < length; d++) {
        CFTypeRef value = CFArrayGetValueAtIndex(displays, d);
        if (!value || CFGetTypeID(value) != CFDictionaryGetTypeID()) continue;
        CFDictionaryRef display = (CFDictionaryRef)value;
        char name[128] = "?";
        CFTypeRef identifier = CFDictionaryGetValue(display, CFSTR("Display Identifier"));
        if (identifier && CFGetTypeID(identifier) == CFStringGetTypeID())
            CFStringGetCString((CFStringRef)identifier, name, sizeof(name), kCFStringEncodingUTF8);
        name[8] = '\0';
        uint64_t current = 0;
        CFTypeRef currentSpace = CFDictionaryGetValue(display, CFSTR("Current Space"));
        if (currentSpace && CFGetTypeID(currentSpace) == CFDictionaryGetTypeID()) {
            CFTypeRef id = CFDictionaryGetValue((CFDictionaryRef)currentSpace, CFSTR("id64"));
            if (id && CFGetTypeID(id) == CFNumberGetTypeID())
                CFNumberGetValue((CFNumberRef)id, kCFNumberSInt64Type, &current);
        }
        written = snprintf(buffer + used, length - used, " | display %s current=%llu spaces=[",
                           name, (unsigned long long)current);
        if (written < 0) break;
        used += (size_t)written;
        CFTypeRef spaces = CFDictionaryGetValue(display, CFSTR("Spaces"));
        if (spaces && CFGetTypeID(spaces) == CFArrayGetTypeID()) {
            for (CFIndex i = 0; i < CFArrayGetCount((CFArrayRef)spaces) && used < length; i++) {
                CFTypeRef space = CFArrayGetValueAtIndex((CFArrayRef)spaces, i);
                if (!space || CFGetTypeID(space) != CFDictionaryGetTypeID()) continue;
                uint64_t id64 = 0; int spaceType = -1;
                CFTypeRef id = CFDictionaryGetValue((CFDictionaryRef)space, CFSTR("id64"));
                CFTypeRef kind = CFDictionaryGetValue((CFDictionaryRef)space, CFSTR("type"));
                if (id && CFGetTypeID(id) == CFNumberGetTypeID())
                    CFNumberGetValue((CFNumberRef)id, kCFNumberSInt64Type, &id64);
                if (kind && CFGetTypeID(kind) == CFNumberGetTypeID())
                    CFNumberGetValue((CFNumberRef)kind, kCFNumberIntType, &spaceType);
                written = snprintf(buffer + used, length - used, "%s%llu:%d%s",
                                   i ? " " : "", (unsigned long long)id64, spaceType,
                                   id64 == current ? "*" : "");
                if (written < 0) break;
                used += (size_t)written;
            }
        }
        if (used < length) {
            written = snprintf(buffer + used, length - used, "]");
            if (written > 0) used += (size_t)written;
        }
    }
    CFRelease(displays);
}
