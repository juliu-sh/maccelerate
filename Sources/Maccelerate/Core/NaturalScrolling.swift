import Foundation
import ISS

/// On macOS 27 and later the Dock reads posted horizontal swipes through
/// System Settings → Trackpad → Natural scrolling (physical swipes keep their sign). Maccelerate mirrors
/// that preference into ISS so switches go in the requested direction either way.
/// A missing preference is the macOS default: natural scrolling on.
@MainActor
enum NaturalScrolling {
  private static var lastValue: Bool?
  private static var observer: NSObjectProtocol?
  /// Posted by System Settings when the scroll direction changes.
  private static let changeNotification = Notification.Name("SwipeScrollDirectionDidChangeNotification")

  static func refresh(reason: String) {
    CFPreferencesAppSynchronize(kCFPreferencesAnyApplication)
    var valid: DarwinBoolean = false
    let stored = CFPreferencesGetAppBooleanValue(
      "com.apple.swipescrolldirection" as CFString, kCFPreferencesAnyApplication, &valid)
    let natural = !valid.boolValue || stored
    guard natural != lastValue else { return }
    lastValue = natural
    iss_set_natural_scrolling(natural ? 1 : 0)
    DiagnosticLog.shared.log(
      "settings",
      "natural scrolling \(natural ? "on" : "off") (\(valid.boolValue ? "set" : "macOS default")) reason=\(reason) direction_factor=\(iss_horizontal_direction_factor())")
  }

  static func observe() {
    guard observer == nil else { return }
    observer = DistributedNotificationCenter.default().addObserver(
      forName: changeNotification, object: nil, queue: .main
    ) { _ in
      Task { @MainActor in NaturalScrolling.refresh(reason: "notification") }
    }
  }
}
