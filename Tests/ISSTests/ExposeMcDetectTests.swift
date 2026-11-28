import Testing
import ISS

// Unit tests for iss_is_expose_detected_in_window_list / iss_is_mission_control_detected_in_window_list.
// Access private C functions via @_silgen_name.

@_silgen_name("iss_is_expose_detected_in_window_list")
private func iss_is_expose_detected_in_window_list(_ windowList: CFArray) -> Bool

@_silgen_name("iss_is_mission_control_detected_in_window_list")
private func iss_is_mission_control_detected_in_window_list(_ windowList: CFArray) -> Bool
//
// Window structures are hardcoded from real probe output (expose_probe.c) captured
// on macOS Sequoia with two displays (1920x1080 primary, 1728x1117 secondary).
// No UI automation or Accessibility permission required.

@Suite("Overlay detection")
struct OverlayDetectionTests {

    // MARK: - Helpers

    /// Build a fake Dock window dictionary matching CGWindowListCopyWindowInfo output.
    private func dockWindow(layer: Int, x: Double, y: Double, width: Double, height: Double) -> NSDictionary {
        return [
            "kCGWindowOwnerName": "Dock",
            "kCGWindowLayer": NSNumber(value: layer),
            "kCGWindowBounds": [
                "X": NSNumber(value: x),
                "Y": NSNumber(value: y),
                "Width": NSNumber(value: width),
                "Height": NSNumber(value: height)
            ] as NSDictionary
        ]
    }

    /// Non-Dock window, should be ignored by both detectors.
    private func nonDockWindow(layer: Int) -> NSDictionary {
        return [
            "kCGWindowOwnerName": "WindowServer",
            "kCGWindowLayer": NSNumber(value: layer)
        ]
    }

    // MARK: - Normal state (probe ticks 1-4)
    // Only always-present Dock background windows at layer -2147483624.

    @Test func testNormalStateNoOverlay() {
        let list: NSArray = [
            dockWindow(layer: -2147483624, x: -1728, y: 0,   width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0,   width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    // MARK: - App Exposé
    // Collected on macOS 26.2, dual-display (1920x1080 + 1728x1117).
    // Adds layer-18 overlays + 1-2 layer-20 windows.

    @Test func testAppExposeDetected() {
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0,    y: 0,   width: 233,  height: 86),   // layer-20 #1
            dockWindow(layer: 20,  x: 0,    y: 0,   width: 1920, height: 1080), // layer-20 #2
            dockWindow(layer: 18,  x: 0,    y: 0,   width: 1920, height: 1080),
            dockWindow(layer: 18,  x: -1728, y: 0,  width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0, width: 1920, height: 1080),
        ]
        #expect(iss_is_expose_detected_in_window_list(list as CFArray),  "should detect App Exposé")
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray),     "should not report MC during App Exposé")
    }

    // MARK: - Mission Control (probe ticks 11-13)
    // Collected on macOS 26.2, dual-display (1920x1080 + 1728x1117).
    // Adds layer-18 overlays + 3+ layer-20 windows (3 on single-monitor, 4 on dual).

    @Test func testMissionControlDetected() {
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0,    y: 0,  width: 1920, height: 1080), // layer-20 #1
            dockWindow(layer: 20,  x: 0,    y: 0,  width: 1920, height: 1080), // layer-20 #2
            dockWindow(layer: 20,  x: -1728, y: 0, width: 1728, height: 1117), // layer-20 #3
            dockWindow(layer: 18,  x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: 18,  x: 0,     y: 0, width: 1920, height: 1080),
            dockWindow(layer: -2147483624, x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray), "should not report Exposé during MC")
        #expect(iss_is_mission_control_detected_in_window_list(list as CFArray),      "should detect Mission Control")
    }

    // MARK: - Edge cases

    @Test func testEmptyListReturnsFalse() {
        let list: NSArray = []
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testNonDockWindowsIgnored() {
        let list: NSArray = [
            nonDockWindow(layer: 18),
            nonDockWindow(layer: 20),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testLayer18OnlyNoSmallHUDIsNeither() {
        // Overlay present but insufficient layer-20 count → neither mode active
        let list: NSArray = [
            dockWindow(layer: 18, x: 0, y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testSmallHUDWithoutLayer18IsNeither() {
        // HUD present but no layer-18 overlay → neither mode active
        let list: NSArray = [
            dockWindow(layer: 20, x: -981, y: 536, width: 233, height: 86),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    // MARK: - New probe data (count-based detection)
    // On some macOS builds, small HUD appears in BOTH modes.
    // Differentiate by layer-20 window count: Expose=1-2, MC=3+.

    @Test func testAppExposeWithSmallHUD() {
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0,    y: 0,   width: 233,  height: 86),   // layer-20 #1 (small HUD)
            dockWindow(layer: 20,  x: 0,    y: 0,   width: 1920, height: 1080), // layer-20 #2
            dockWindow(layer: 18,  x: 0,    y: 0,   width: 1920, height: 1080),
            dockWindow(layer: 18,  x: -1728, y: 0,  width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0, width: 1920, height: 1080),
        ]
        #expect(iss_is_expose_detected_in_window_list(list as CFArray),  "should detect App Exposé")
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray),     "should not report MC during App Exposé")
    }

    @Test func testMissionControlWithSmallHUD() {
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0,    y: 0,  width: 233,  height: 86),   // layer-20 #1 (small HUD)
            dockWindow(layer: 20,  x: 0,    y: 0,  width: 1920, height: 1080), // layer-20 #2
            dockWindow(layer: 20,  x: -1728, y: 0, width: 1728, height: 1117), // layer-20 #3
            dockWindow(layer: 18,  x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: 18,  x: 0,     y: 0, width: 1920, height: 1080),
            dockWindow(layer: -2147483624, x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray), "should not report Exposé during MC")
        #expect(iss_is_mission_control_detected_in_window_list(list as CFArray),      "should detect Mission Control")
    }

    // MARK: - Additional edge cases (boundary conditions)

    @Test func testThreeLayer20WithLayer18IsMC() {
        // 3 layer-20 windows is the Mission Control threshold (single-monitor setup)
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // layer-20 #1
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // layer-20 #2
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // layer-20 #3
            dockWindow(layer: 18,  x: 0, y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testFiveLayer20WithLayer18IsMC() {
        // 5+ layer-20 windows should still detect as Mission Control
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // #1
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // #2
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // #3
            dockWindow(layer: 20,  x: 0, y: 0, width: 1920, height: 1080), // #4
            dockWindow(layer: 20,  x: 0, y: 0, width: 1728, height: 1117), // #5
            dockWindow(layer: 18,  x: 0, y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testLayer20WithoutLayer18IsNeither() {
        // Layer-20 windows without layer-18 overlay → neither mode
        let list: NSArray = [
            dockWindow(layer: 20, x: 0, y: 0, width: 1920, height: 1080),
            dockWindow(layer: 20, x: 0, y: 0, width: 1920, height: 1080),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testOneLayer20WithLayer18() {
        // 1 layer-20 + 2 layer-18 - Exposé variant (no small HUD)
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0,     y: 0, width: 1920, height: 1080),
            dockWindow(layer: 18,  x: 0,     y: 0, width: 1920, height: 1080),
            dockWindow(layer: 18,  x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: -1728, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0,     y: 0, width: 1920, height: 1080),
        ]
        #expect(iss_is_expose_detected_in_window_list(list as CFArray), "should detect Exposé")
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testSingleDisplayMissionControl() {
        // Single display (1728x1117) Mission Control with 2 layer-20 windows
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0, y: 0, width: 1728, height: 1117),
            dockWindow(layer: 20,  x: 0, y: 0, width: 1728, height: 1117),
            dockWindow(layer: 18,  x: 0, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0, y: 0, width: 1728, height: 1117),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(iss_is_mission_control_detected_in_window_list(list as CFArray), "should detect Mission Control on single display")
    }

    @Test func testSingleDisplayNormalState() {
        // Single display (1728x1117) normal state with only wallpaper
        let list: NSArray = [
            dockWindow(layer: -2147483624, x: 0, y: 0, width: 1728, height: 1117),
        ]
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func testSingleDisplayAppExpose() {
        // Single display (1728x1117) App Exposé with 1 layer-20 window
        let list: NSArray = [
            dockWindow(layer: 20,  x: 0, y: 0, width: 1728, height: 1117),
            dockWindow(layer: 18,  x: 0, y: 0, width: 1728, height: 1117),
            dockWindow(layer: -2147483624, x: 0, y: 0, width: 1728, height: 1117),
        ]
        #expect(iss_is_expose_detected_in_window_list(list as CFArray), "should detect App Exposé on single display")
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }
}

@_silgen_name("iss_is_expose_detected_in_window_list_macos27")
private func iss_is_expose_detected_in_window_list_macos27(_ windowList: CFArray) -> Bool

@_silgen_name("iss_is_mission_control_detected_in_window_list_macos27")
private func iss_is_mission_control_detected_in_window_list_macos27(_ windowList: CFArray) -> Bool

// macOS 27.2.1 (26B131), MacBookPro18,3, one 1800x1169 display, measured on
// 28 November 2026 (test/builds field report). The overviews belong to the
// WindowManager process; window names are left out because they need screen
// recording permission, which Maccelerate does not have.
@Suite("Overlay detection macOS 27")
struct OverlayDetectionMacOS27Tests {
    private func window(_ owner: String, layer: Int, x: Double = 0, y: Double = 0,
                        width: Double, height: Double) -> NSDictionary {
        [
            "kCGWindowOwnerName": owner,
            "kCGWindowLayer": NSNumber(value: layer),
            "kCGWindowBounds": [
                "X": NSNumber(value: x), "Y": NSNumber(value: y),
                "Width": NSNumber(value: width), "Height": NSNumber(value: height),
            ] as NSDictionary,
        ]
    }

    private var desktop: [NSDictionary] {
        [
            window("Dock", layer: 20, width: 1800, height: 1169),
            window("Finder", layer: -2147483603, width: 1800, height: 1169),
            window("Hintergrundbild", layer: -2147483625, width: 1800, height: 1169),
            window("Window Server", layer: -2147483602, width: 1800, height: 99),
            window("Window Server", layer: -2147483626, width: 1800, height: 1169),
            window("Window Server", layer: 24, width: 1800, height: 39),
            window("WindowManager", layer: -2147483624, width: 1800, height: 1169),
        ]
    }

    @Test func desktopIsNeither() {
        let list = desktop as NSArray
        #expect(!iss_is_expose_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list_macos27(list as CFArray))
        // The pre-27 heuristic sees the display-sized Dock window and still says neither.
        #expect(!iss_is_expose_detected_in_window_list(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray))
    }

    @Test func missionControlIsDetected() {
        let list = (desktop.filter { ($0["kCGWindowOwnerName"] as? String) != "Finder" } + [
            window("WindowManager", layer: 14, width: 1800, height: 134),
            window("WindowManager", layer: 17, x: 1119, y: 970, width: 93, height: 82),
            window("WindowManager", layer: 17, x: 1198, y: 465, width: 121, height: 82),
            window("WindowManager", layer: 17, x: 219, y: 950, width: 66, height: 82),
            window("WindowManager", layer: 19, width: 1800, height: 1169),
        ]) as NSArray
        #expect(iss_is_mission_control_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_expose_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list(list as CFArray),
                "the pre-27 heuristic is blind on macOS 27")
    }

    @Test func appExposeIsDetected() {
        let list = (desktop.filter { ($0["kCGWindowOwnerName"] as? String) != "Finder" } + [
            window("WindowManager", layer: 19, width: 1800, height: 1169),
        ]) as NSArray
        #expect(iss_is_expose_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list_macos27(list as CFArray))
    }

    @Test func smallLayer19WindowsAndOtherOwnersAreIgnored() {
        let list = (desktop + [
            window("WindowManager", layer: 19, width: 300, height: 200),
            window("Dock", layer: 19, width: 1800, height: 1169),
            window("Dock", layer: 14, width: 1800, height: 134),
        ]) as NSArray
        #expect(!iss_is_expose_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list_macos27(list as CFArray))
    }

    @Test func emptyListIsNeither() {
        let list = NSArray()
        #expect(!iss_is_expose_detected_in_window_list_macos27(list as CFArray))
        #expect(!iss_is_mission_control_detected_in_window_list_macos27(list as CFArray))
    }
}
