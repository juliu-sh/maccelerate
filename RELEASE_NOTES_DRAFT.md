# Maccelerate 1.6.0, Free release, build 36

Maccelerate 1.6.0 fixes Space switching on macOS 27 with natural scrolling and
makes Mission Control and App Exposé faster on macOS 27.

## Fixed

- **Space switching on macOS 27 with natural scrolling:** With natural scrolling on, which is the macOS default, a switch could show a black screen and bounce back instead of moving to the next Space. This affected shortcuts, trackpad swipes and the menu bar panel. Maccelerate now follows the natural scrolling setting, and a change to that setting takes effect right away.
- **Mission Control and App Exposé on macOS 27:** macOS 27 draws these overviews in a different system process. Maccelerate recognizes them again, so pressing the shortcut again closes the overview.

## Changed

- **Faster Mission Control and App Exposé on macOS 27:** macOS 27 always animates these overviews itself, so they can no longer open instantly as on earlier versions. Maccelerate now uses the fastest way it found. The overview opens about a third faster than with macOS alone and settles without bouncing. Before, the shortcuts on macOS 27 were no faster than macOS. On macOS 26 and earlier nothing changes.

## Compatibility

Tested on macOS 27.2.1 with Apple Silicon. On macOS 26 and earlier, Space
switching and the overviews work as in 1.5.0. Live coverage of Intel Macs,
other macOS versions and display arrangements remains limited.

## Installation

Download the signed and notarized universal DMG for Apple Silicon and Intel,
open it and drag Maccelerate to Applications. Minimum system version is macOS 13.
Existing installations can use **Check for Updates**. Automatic update checks
remain off by default.
