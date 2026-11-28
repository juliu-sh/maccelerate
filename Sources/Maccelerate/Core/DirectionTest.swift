import AppKit
import ISS

/// Diagnostics: finds which posted sign moves this Mac's Dock to the requested
/// neighbouring Space, then records the sign macOS reports for two guided
/// physical swipes. Results go to the diagnostic log and an alert.
@MainActor
final class DirectionTest {
  static let shared = DirectionTest()

  private var running = false
  private var pendingSwitch: ((ISSSwitchResult) -> Void)?
  private var samples: [(phase: UInt32, progress: Double)] = []

  private static let switchCompletion: ISSSwitchCompletion = { _, result in
    DispatchQueue.main.async { DirectionTest.shared.switchFinished(result) }
  }

  private static let physicalObserver: ISSPhysicalSwipeObserver = { motion, phase, progress, _ in
    guard motion == 1 else { return }
    DispatchQueue.main.async { DirectionTest.shared.samples.append((phase, progress)) }
  }

  func run() {
    guard !running else { return }
    NSApp.activate(ignoringOtherApps: true)
    var info = ISSSpaceInfo()
    guard iss_is_active() else {
      inform("Accessibility is not connected", "Allow Maccelerate Source in System Settings → Privacy & Security → Accessibility, then quit and reopen it.")
      return
    }
    guard iss_get_space_info(&info), info.spaceCount >= 2 else {
      inform("Two Spaces needed", "Open Mission Control (⌃↑), add a second desktop with +, then run the test again.")
      return
    }
    let confirm = NSAlert()
    confirm.messageText = "Direction test"
    confirm.informativeText = """
      Maccelerate now switches Spaces a few times (about 15 seconds) and tests both directions. \
      A black screen for a moment is expected. Please don't touch the keyboard or trackpad until \
      the next message appears. Afterwards you'll be asked for two swipes.
      """
    confirm.addButton(withTitle: "Start")
    confirm.addButton(withTitle: "Cancel")
    guard confirm.runModal() == .alertFirstButtonReturn else { return }
    running = true
    DiagnosticLog.shared.log("test", "direction test started")
    Task { @MainActor in
      let summary = await perform()
      iss_set_direction_mode(0)
      running = false
      DiagnosticLog.shared.log("test", "direction test result:\n" + summary)
      inform("Direction test finished", summary + "\n\nNow choose “Export Diagnostic Log…” in the menu bar panel and send the file.")
    }
  }

  // MARK: Steps

  private func perform() async -> String {
    var lines = ["natural scrolling \(iss_natural_scrolling() == 1 ? "on" : "off"), automatic sign \(iss_horizontal_direction_factor() < 0 ? "inverted (−)" : "historical (+)")"]
    var working: Int32?
    for mode: Int32 in [1, 2] {
      let name = mode == 1 ? "historical (+)" : "inverted (−)"
      var info = ISSSpaceInfo()
      guard iss_get_space_info(&info) else { lines.append("\(name): Space unavailable"); continue }
      let from = info.currentIndex
      let target = from > 0 ? from - 1 : from + 1
      iss_set_direction_mode(mode)
      let result = await requestSwitch(to: target)
      await pause(1.0)
      let now = currentIndex() ?? UInt32.max
      let correct = now == target
      if correct, working == nil { working = mode }
      lines.append("\(name): Space \(from + 1) → \(target + 1): \(result.diagnosticName), now on \(now == .max ? "?" : String(now + 1)) \(correct ? "✓" : "✗")")
      DiagnosticLog.shared.log("test", lines.last!)
      if now != from && now != .max {
        // Back to the start: the same sign if it moved correctly, else the other one.
        iss_set_direction_mode(correct ? mode : (mode == 1 ? 2 : 1))
        let back = await requestSwitch(to: from)
        await pause(1.0)
        DiagnosticLog.shared.log("test", "restore to \(from + 1): \(back.diagnosticName), now on \((currentIndex() ?? 98) + 1)")
      }
      iss_set_direction_mode(0)
    }
    if let working {
      let automatic: Int32 = iss_horizontal_direction_factor() < 0 ? 2 : 1
      lines.append(working == automatic ? "automatic choice matches ✓" : "automatic choice differs ✗")
    } else {
      lines.append("no sign reached the neighbouring Space ✗")
    }
    lines += await capturePhysicalSwipes()
    return lines.joined(separator: "\n")
  }

  private func capturePhysicalSwipes() async -> [String] {
    var lines: [String] = []
    let steps = [
      ("fingers right", "Swipe once from LEFT to RIGHT with the fingers you use to switch Spaces (three or four)."),
      ("fingers left", "Now swipe once from RIGHT to LEFT with the same fingers."),
    ]
    for (label, instruction) in steps {
      let alert = NSAlert()
      alert.messageText = "Swipe test: \(label)"
      alert.informativeText = instruction + " Click OK first, then swipe within 8 seconds. macOS handles this swipe itself."
      alert.addButton(withTitle: "OK")
      alert.addButton(withTitle: "Skip")
      guard alert.runModal() == .alertFirstButtonReturn else {
        lines.append("\(label): skipped")
        break
      }
      samples = []
      iss_set_swipe_override(false)
      iss_set_physical_swipe_observer(Self.physicalObserver)
      let deadline = Date().addingTimeInterval(8)
      while Date() < deadline && !samples.contains(where: { $0.progress != 0 && $0.phase == 2 }) {
        await pause(0.05)
      }
      await pause(0.3)
      iss_set_physical_swipe_observer(nil)
      SwitchingMode.apply()
      if let first = samples.first(where: { $0.progress != 0 && $0.phase == 2 }) {
        // As the trackpad override reads it: physical progress is never flipped.
        let read = first.progress > 0 ? "right" : "left"
        let expected = label == "fingers right" ? "left" : "right"
        lines.append("\(label): first progress \(String(format: "%+.4f", first.progress)) → Maccelerate reads \(read) (expected \(expected)) \(read == expected ? "✓" : "✗")")
      } else {
        lines.append("\(label): no horizontal swipe seen (\(samples.count) samples)")
      }
      DiagnosticLog.shared.log("test", lines.last!)
      await pause(1.2)
    }
    return lines
  }

  // MARK: Helpers

  private func requestSwitch(to index: UInt32) async -> ISSSwitchResult {
    await withCheckedContinuation { continuation in
      var resumed = false
      let finish: (ISSSwitchResult) -> Void = { result in
        guard !resumed else { return }
        resumed = true
        continuation.resume(returning: result)
      }
      pendingSwitch = finish
      if iss_request_switch_to_index(index, ISSSwitchSourceExplicit, Self.switchCompletion) == 0 {
        pendingSwitch = nil
        finish(ISSSwitchResultPostFailed)
        return
      }
      DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in
        guard let self, let pending = self.pendingSwitch else { return }
        self.pendingSwitch = nil
        pending(ISSSwitchResultTimedOut)
      }
    }
  }

  private func switchFinished(_ result: ISSSwitchResult) {
    let pending = pendingSwitch
    pendingSwitch = nil
    pending?(result)
  }

  private func currentIndex() -> UInt32? {
    var info = ISSSpaceInfo()
    return iss_get_space_info(&info) ? info.currentIndex : nil
  }

  private func pause(_ seconds: Double) async {
    try? await Task.sleep(nanoseconds: UInt64(seconds * 1_000_000_000))
  }

  private func inform(_ title: String, _ text: String) {
    let alert = NSAlert()
    alert.messageText = title
    alert.informativeText = text
    alert.runModal()
  }
}
