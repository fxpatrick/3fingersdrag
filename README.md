# ThreeFingerDrag

A small native app that gives a Windows 11 Precision Touchpad macOS-style three-finger drag.

- Put three fingers down and move them: the primary button is pressed and whatever is under the cursor gets dragged.
- Lift your fingers and the item stays held (drag lock, like macOS "three-finger drag with drag lock"). Then:
  - tap once (or click) to drop it,
  - move it precisely with one finger,
  - or put three fingers back to keep dragging.
- With `drop_on=lift`, the item drops instead after a short pause (400 ms by default), and putting three fingers back during the pause continues the drag.
- A three-finger tap or a three-finger touch without movement does nothing.

## One-time setup (required)

Turn off Windows' own three-finger gestures, or they will compete with the drag:

**Settings → Bluetooth & devices → Touchpad → Three-finger gestures → Swipes: Nothing** (set Taps to Nothing as well).

## Run

Start `bin\ThreeFingerDrag.exe`. It runs as a tray icon. Right-click the icon for:
- Enabled (double-clicking the icon toggles this too)
- Start with Windows
- Edit settings... / Reload settings
- Re-learn touchpad speed
- Exit

To drag inside apps that run as administrator, ThreeFingerDrag must also run as administrator. Windows UIPI blocks injected input otherwise.

## Settings (`bin\ThreeFingerDrag.ini`, created on first run)

| key | default | meaning |
|---|---|---|
| `speed_scale` | 1.0 | drag speed relative to your normal touchpad cursor speed (1.2 = 20% faster) |
| `start_threshold_mm` | 0.01 | distance three fingers must move before the drag starts |
| `drop_on` | tap | `tap` = drag lock, tap to drop; `lift` = drop after lifting your fingers |
| `release_delay_ms` | 400 | with `drop_on=lift`: pause after lifting before the drop (0 = drop immediately) |

## Drag speed matches your touchpad

When you move the cursor normally with one finger, the app measures how many pixels Windows moves it per millimetre of finger travel, at each finger speed. That gives your system's own touchpad speed curve, which follows the touchpad sensitivity slider. Three-finger drags use the same curve, so they feel like normal cursor movement.

- The curve is saved to `bin\ThreeFingerDrag.curve`. It is reset automatically when you change the touchpad sensitivity in Settings, or you can reset it with **Re-learn touchpad speed** in the tray menu.
- Until it has learned, it uses an estimate. Moving the cursor around with one finger for a few seconds is enough to learn the curve.

## Performance design

- Native C++ and Win32 only. The exe is about 22 KB with no runtime dependencies and uses about 0.2 MB of RAM when idle.
- Fully event-driven through Raw Input (`WM_INPUT`), with no polling and no allocations while processing touch input.
- The device's HID layout is parsed once and cached. Both parallel and hybrid touchpad report modes are supported.
- Runs at above-normal priority and opts out of Windows 11 EcoQoS power throttling, so latency stays low while it is in the background.
- During a drag the cursor is placed at exact positions with sub-pixel tracking, so the mouse "Enhance pointer precision" curve is never added on top. It stays on your monitors, including when they are different sizes.

## Build

Run `build.bat`. It needs `clang++` or `g++` (MinGW-w64 / llvm-mingw) or MSVC `cl` on `PATH`.
