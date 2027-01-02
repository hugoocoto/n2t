# Android screenshot capture

These are direct Android framebuffer captures from the Iroh-enabled `org.n2t.android` release APK, version `0.1-alpha` and local version code 1. The emulator used an API 36 Google APIs Pixel 6 configuration with ARM64 translation and a 1080 × 1920 display override. The app ran in airplane mode with no default network and was signed locally with the Android debug key for installation.

Capture from the running app with `adb exec-out screencap -p`. The listing PNGs use 24-bit RGB. Removing alpha and metadata changed zero visible pixels.

- `01-terminal.png` shows the result of typing `help` and closing the keyboard.
- `02-graphics.png` shows the mint color selected and the shape dragged.
- `03-overview.png` shows both demo sessions and their thumbnails.
- `04-hosts.png` shows the clean Hosts screen with the demo entry and privacy link.
