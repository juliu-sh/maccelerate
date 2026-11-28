import AppKit
import ISS
import Testing
@testable import Maccelerate

@Suite("Diagnostics")
@MainActor
struct DiagnosticsTests {
  @Test func environmentReportReadsTheSystemWithoutWriting() {
    // Release and test bundles carry no MaccelerateDiagnostics key.
    #expect(!DiagnosticLog.isEnabled)
    let report = DiagnosticLog.environmentReport()
    if ProcessInfo.processInfo.environment["MACCELERATE_PRINT_DIAGNOSTICS"] != nil { print(report) }
    for line in ["app:", "macOS:", "permissions:", "natural scrolling:", "trackpad[", "dock:",
                 "space (cursor display):", "spaces raw", "maccelerate mode:", "defaults:"] {
      #expect(report.contains(line), "missing \(line)")
    }
    DiagnosticLog.shared.log("test", "ignored while not started")
    #expect(!FileManager.default.fileExists(atPath: DiagnosticLog.shared.currentURL.path)
      || DiagnosticLog.shared.currentURL.path.contains("/Library/Logs/Maccelerate/"))
  }

  @Test func naturalScrollingIsMirroredIntoISS() {
    NaturalScrolling.refresh(reason: "test")
    var valid: DarwinBoolean = false
    let stored = CFPreferencesGetAppBooleanValue(
      "com.apple.swipescrolldirection" as CFString, kCFPreferencesAnyApplication, &valid)
    #expect(iss_natural_scrolling() == ((!valid.boolValue || stored) ? 1 : 0))
    iss_set_natural_scrolling(-1)
  }

  @Test func resultNamesAreReadable() {
    #expect(ISSSwitchResultSuccess.diagnosticName == "success")
    #expect(ISSSwitchResultTimedOut.diagnosticName == "timed-out")
  }
}
