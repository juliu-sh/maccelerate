import AppKit
import ApplicationServices
import ISS
import UniformTypeIdentifiers

/// Diagnostic log for test builds whose Info.plist sets MaccelerateDiagnostics.
/// Writes ~/Library/Logs/Maccelerate/Maccelerate-Diagnose.log with Space requests,
/// posted and physical gesture fields, settings and the system environment.
/// Typed text is never recorded: only shortcuts Maccelerate matched appear.
final class DiagnosticLog: @unchecked Sendable {
  static let shared = DiagnosticLog()

  static var isEnabled: Bool {
    Bundle.main.object(forInfoDictionaryKey: "MaccelerateDiagnostics") as? Bool == true
  }

  static var buildLabel: String {
    Bundle.main.object(forInfoDictionaryKey: "MaccelerateDiagnosticBuild") as? String ?? "diagnostic"
  }

  let directory = FileManager.default.homeDirectoryForCurrentUser
    .appendingPathComponent("Library/Logs/Maccelerate", isDirectory: true)
  var currentURL: URL { directory.appendingPathComponent("Maccelerate-Diagnose.log") }
  var previousURL: URL { directory.appendingPathComponent("Maccelerate-Diagnose.previous.log") }

  private let queue = DispatchQueue(label: "com.interversehq.Maccelerate.diagnostics")
  private var handle: FileHandle?
  private var started = false
  private let uptimeAtStart = ProcessInfo.processInfo.systemUptime
  private let maximumBytes: UInt64 = 8 * 1024 * 1024
  private let formatter: DateFormatter = {
    let formatter = DateFormatter()
    formatter.locale = Locale(identifier: "en_US_POSIX")
    formatter.dateFormat = "yyyy-MM-dd HH:mm:ss.SSS"
    return formatter
  }()

  @MainActor func start() {
    guard Self.isEnabled, !started else { return }
    queue.sync {
      try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
      let size = (try? FileManager.default.attributesOfItem(atPath: currentURL.path)[.size] as? UInt64) ?? 0
      if size > maximumBytes {
        try? FileManager.default.removeItem(at: previousURL)
        try? FileManager.default.moveItem(at: currentURL, to: previousURL)
      }
      if !FileManager.default.fileExists(atPath: currentURL.path) {
        FileManager.default.createFile(atPath: currentURL.path, contents: nil)
      }
      handle = try? FileHandle(forWritingTo: currentURL)
      _ = try? handle?.seekToEnd()
    }
    started = true
    iss_set_log_callback { line in
      guard let line else { return }
      DiagnosticLog.shared.log("iss", String(cString: line))
    }
    log("app", "==== session start, diagnostic build \(Self.buildLabel) ====")
    log("env", "\n" + Self.environmentReport())
  }

  func log(_ category: String, _ message: String) {
    guard started else { return }
    let date = Date()
    let uptime = ProcessInfo.processInfo.systemUptime - uptimeAtStart
    queue.async { [self] in
      let line = "\(formatter.string(from: date)) +\(String(format: "%.3f", uptime)) [\(category)] \(message)\n"
      if let data = line.data(using: .utf8) { try? handle?.write(contentsOf: data) }
    }
  }

  // MARK: Export

  @MainActor func export() {
    log("app", "export requested")
    log("env", "\n" + Self.environmentReport())
    queue.sync { try? handle?.synchronize() }

    let stamp: String = {
      let formatter = DateFormatter()
      formatter.locale = Locale(identifier: "en_US_POSIX")
      formatter.dateFormat = "yyyy-MM-dd-HHmm"
      return formatter.string(from: Date())
    }()
    NSApp.activate(ignoringOtherApps: true)
    let panel = NSSavePanel()
    panel.title = "Export Diagnostic Log"
    panel.message = "Save the log, then send this file to the developer. It contains no typed text."
    panel.nameFieldStringValue = "Maccelerate-Diagnose-\(stamp).txt"
    panel.directoryURL = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask).first
    panel.allowedContentTypes = [.plainText]
    panel.canCreateDirectories = true
    guard panel.runModal() == .OK, let url = panel.url else {
      log("app", "export cancelled")
      return
    }
    var text = "Maccelerate diagnostic export \(stamp), build \(Self.buildLabel)\n\n"
    for (title, file) in [("previous log", previousURL), ("current log", currentURL)] {
      guard let data = try? Data(contentsOf: file) else { continue }
      // Keep exports small enough for a messenger: the newest 6 MB per file.
      let tail = data.count > 6_000_000 ? data.suffix(6_000_000) : data
      text += "==== \(title) (\(data.count) bytes) ====\n"
      text += String(decoding: tail, as: UTF8.self) + "\n"
    }
    do {
      try text.write(to: url, atomically: true, encoding: .utf8)
      log("app", "exported \(text.utf8.count) bytes")
      NSWorkspace.shared.activateFileViewerSelecting([url])
    } catch {
      let alert = NSAlert()
      alert.messageText = "The log could not be saved."
      alert.informativeText = error.localizedDescription
      alert.runModal()
    }
  }

  // MARK: Environment

  @MainActor static func environmentReport() -> String {
    var lines: [String] = []
    let info = Bundle.main.infoDictionary ?? [:]
    lines.append("app: \(info["CFBundleName"] ?? "?") \(info["CFBundleShortVersionString"] ?? "?") (\(info["CFBundleVersion"] ?? "?")) commit=\(info["GitCommitHash"] ?? "?") channel=\(info["MaccelerateBuildChannel"] ?? "?") diagnostic=\(buildLabel)")
    lines.append("bundle: \(Bundle.main.bundleIdentifier ?? "?") at \(Bundle.main.bundleURL.path)")
    #if arch(arm64)
    let arch = "arm64"
    #else
    let arch = "x86_64"
    #endif
    lines.append("macOS: \(sysctlString("kern.osproductversion")) build \(sysctlString("kern.osversion")) (\(ProcessInfo.processInfo.operatingSystemVersionString))")
    lines.append("hardware: \(sysctlString("hw.model")) cpu=\(sysctlString("machdep.cpu.brand_string")) arch=\(arch) translated=\(sysctlInt("sysctl.proc_translated") ?? 0) uptime=\(Int(ProcessInfo.processInfo.systemUptime))s")
    lines.append("locale: \(Locale.current.identifier) languages=\(Locale.preferredLanguages.prefix(3).joined(separator: ","))")
    lines.append("permissions: accessibility=\(AXIsProcessTrusted()) post_events=\(CGPreflightPostEventAccess()) listen_events=\(CGPreflightListenEventAccess()) tap_active=\(iss_is_active()) requires_restart=\(iss_input_requires_restart())")

    let naturalRaw = preference("com.apple.swipescrolldirection", kCFPreferencesAnyApplication as String)
    lines.append("natural scrolling: raw=\(naturalRaw) resolved=\(iss_natural_scrolling()) modern_path=\(iss_uses_modern_horizontal_switching()) direction_factor=\(iss_horizontal_direction_factor()) direction_mode=\(iss_direction_mode())")
    for domain in ["com.apple.AppleMultitouchTrackpad", "com.apple.driver.AppleBluetoothMultitouch.trackpad"] {
      let keys = ["TrackpadThreeFingerHorizSwipeGesture", "TrackpadFourFingerHorizSwipeGesture",
                  "TrackpadThreeFingerVertSwipeGesture", "TrackpadFourFingerVertSwipeGesture",
                  "TrackpadThreeFingerDrag", "TrackpadFourFingerPinchGesture"]
      lines.append("trackpad[\(domain)]: " + keys.map { "\($0)=\(preference($0, domain))" }.joined(separator: " "))
    }
    lines.append("trackpad[global]: " + ["com.apple.trackpad.threeFingerHorizSwipeGesture",
                                         "com.apple.trackpad.fourFingerHorizSwipeGesture",
                                         "AppleEnableSwipeNavigateWithScrolls"]
      .map { "\($0)=\(preference($0, kCFPreferencesAnyApplication as String))" }.joined(separator: " "))
    lines.append("dock: " + ["mru-spaces", "workspaces-swoosh-animation-off", "expose-animation-duration",
                             "showMissionControlGestureEnabled", "showAppExposeGestureEnabled",
                             "expose-group-apps", "autohide", "orientation"]
      .map { "\($0)=\(preference($0, "com.apple.dock"))" }.joined(separator: " "))
    lines.append("spaces: spans-displays=\(preference("spans-displays", "com.apple.spaces")) stage_manager=\(preference("GloballyEnabled", "com.apple.WindowManager")) window_manager_speed=\(preference("AnimationSpeed", "com.apple.WindowManager"))")
    lines.append("accessibility display: reduce_motion=\(NSWorkspace.shared.accessibilityDisplayShouldReduceMotion) reduce_transparency=\(NSWorkspace.shared.accessibilityDisplayShouldReduceTransparency)")

    for screen in NSScreen.screens {
      let number = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber
      let id = CGDirectDisplayID(number?.uint32Value ?? 0)
      lines.append("display: \(screen.localizedName) frame=\(NSStringFromRect(screen.frame)) scale=\(screen.backingScaleFactor) fps=\(screen.maximumFramesPerSecond) builtin=\(CGDisplayIsBuiltin(id) != 0) main=\(screen == NSScreen.main)")
    }
    var cursorInfo = ISSSpaceInfo()
    var menuInfo = ISSSpaceInfo()
    let cursorOK = iss_get_space_info(&cursorInfo)
    let menuOK = iss_get_menubar_space_info(&menuInfo)
    lines.append("space (cursor display): \(cursorOK ? "\(cursorInfo.currentIndex + 1) of \(cursorInfo.spaceCount)" : "unavailable")")
    lines.append("space (menu bar display): \(menuOK ? "\(menuInfo.currentIndex + 1) of \(menuInfo.spaceCount)" : "unavailable")")
    var buffer = [CChar](repeating: 0, count: 4096)
    iss_copy_spaces_description(&buffer, buffer.count)
    lines.append("spaces raw (id:type, * current): \(String(cString: buffer))")

    let mode = SwitchingMode.current()
    lines.append("maccelerate mode: \(SwitchingMode.titles[mode.segment]) velocity=\(mode.velocity) swipe_override=\(UserDefaults.standard.bool(forKey: "swipeOverride")) system_shortcuts=\(SystemSpaceShortcuts.isAccelerationEnabled)")
    let system = SystemSpaceShortcuts.current()
    let spaceShortcuts = system.spaces.sorted { $0.key.rawValue < $1.key.rawValue }
      .map { "\(shortcutName($0.key))=\($0.value.displayString)" }
    let overlayShortcuts = system.overlays.sorted { $0.key.rawValue < $1.key.rawValue }
      .map { "\($0.key == ISSOverlayModeMissionControl ? "mission-control" : "app-expose")=\($0.value.displayString)" }
    lines.append("macOS shortcuts enabled: \((spaceShortcuts + overlayShortcuts).joined(separator: " "))")
    let store = HotkeyStore.shared
    lines.append("maccelerate shortcuts: " + HotkeyIdentifier.allCases.map {
      "\($0.rawValue)=\(store.combination(for: $0).displayString)\(store.isActive($0) ? "" : "(off)")"
    }.joined(separator: " "))
    if let identifier = Bundle.main.bundleIdentifier,
      let defaults = UserDefaults.standard.persistentDomain(forName: identifier) {
      let values = defaults.keys.sorted().map { key -> String in
        let value = String(describing: defaults[key]!).replacingOccurrences(of: "\n", with: " ")
        return "\(key)=\(value.count > 160 ? String(value.prefix(160)) + "…" : value)"
      }
      lines.append("defaults: " + values.joined(separator: "; "))
    } else {
      lines.append("defaults: none stored")
    }
    let official = NSRunningApplication.runningApplications(withBundleIdentifier: "com.interversehq.Maccelerate")
    lines.append("other Maccelerate processes: official=\(official.count)")
    return lines.joined(separator: "\n")
  }

  private static func shortcutName(_ shortcut: ISSSystemShortcut) -> String {
    switch shortcut {
    case ISSSystemShortcutLeft: return "move-left"
    case ISSSystemShortcutRight: return "move-right"
    default: return "desktop-\(shortcut.rawValue - ISSSystemShortcutDesktop1.rawValue + 1)"
    }
  }

  private static func preference(_ key: String, _ domain: String) -> String {
    CFPreferencesAppSynchronize(domain as CFString)
    guard let value = CFPreferencesCopyAppValue(key as CFString, domain as CFString) else { return "unset" }
    return String(describing: value)
  }

  private static func sysctlString(_ name: String) -> String {
    var size = 0
    guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0 else { return "?" }
    var buffer = [CChar](repeating: 0, count: size)
    guard sysctlbyname(name, &buffer, &size, nil, 0) == 0 else { return "?" }
    return String(cString: buffer)
  }

  private static func sysctlInt(_ name: String) -> Int32? {
    var value: Int32 = 0
    var size = MemoryLayout<Int32>.size
    guard sysctlbyname(name, &value, &size, nil, 0) == 0 else { return nil }
    return value
  }
}

extension ISSSwitchResult {
  var diagnosticName: String {
    switch self {
    case ISSSwitchResultSuccess: return "success"
    case ISSSwitchResultAlreadyReached: return "already-reached"
    case ISSSwitchResultSuperseded: return "superseded"
    case ISSSwitchResultCancelled: return "cancelled"
    case ISSSwitchResultInvalidTarget: return "invalid-target"
    case ISSSwitchResultPostFailed: return "post-failed"
    case ISSSwitchResultTimedOut: return "timed-out"
    default: return "result-\(rawValue)"
    }
  }
}
