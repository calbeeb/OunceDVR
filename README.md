# OunceDVR

## About

A screen & audio capture program designed to provide near feature-parity with a dedicated capture card wirelessly, with no extra hardware required.

[exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce) is used to access a game's encoder session, capturing 1080p video at up to 120fps and additionally using `auddmg:u` and `audsmx:u` for 48kHz 16-bit stereo audio. Both are streamed to a client over TCP/USB.

This README is human-written, but the code & research behind this project is significantly AI-assisted.

## Features

* Streams H.264 video and stereo audio to a connected client in games
  * 1920x1080 capture at up to 120fps with bitrates between 6Mbps and 100Mbps (upper limits only recommended for USB/ethernet connections)
  * 48kHz & 16-bit audio with volume controls
* Tiled MJPEG video capture on the HOME menu
  * The screen is divided into tiles that are sent to the client. Tiles are only sent to the client when they change, so bandwidth usage is at most ~50Mbps rather than 200Mbps
  * 1080p (50-60fps) or 720p (60fps) capture on the HOME menu
  * Allows for every part of the system to be streamed, even OS overlays like the keyboard or controller selection 
* Connection via TCP or USB
  * A client can connect over a network to the Switch 2 using TCP, this supports seamlessly swapping between docked and handheld modes
  * Swapping between ethernet & wireless connections should automatically use the correct IP, and the client can simply connect to the new IP
  * The Switch 2 can be connected to the client through its bottom USB-C port, bypassing the requirement for an uncongested wireless network or ethernet.
* Client options:
  * Directly through a GUI with an executable, no required installations. Live FPS, bitrate, and capture mode are reported, and all settings can be configured from within the app. 
  * (Upcoming) Via OBS with a provided plugin
* Works in both docked and handheld mode
    * Stream continues without issue when swapping between docked and handheld, and minimal performance is lost when streaming in handheld mode.

## Known Issues

* Stream resolution cannot exceed 1080p
  * This is unfortunately a limitation of the Switch 2's OS, as its encoder is capped to exactly enough pixels per frame to encode 1080p. Ways to bypass this are being explored, but would likely be limited to 1440p60/4K30 if any pan out.

## Installation

### Switch 2 Installation
Make sure you are successfully able to boot into kaiHEN before attempting installation. Requires modified kaiHEN installation, provided in releases.

1. Download `switch2.zip` and extract its contents
2. Backup `sdmc:/kaihen/` as some files are replaced (see below).
3. Copy the contents of the `switch2.zip` to the root of your Switch 2's SD card
4. Delete `sdmc:/kaihen/plugin-packages/OunceDVR-module.nsp` if it exists
5. Reboot & reload kaiHEN

Until some features are added to kaiHEN, some files are replaced with patched versions. These versions will be kept as up-to-date as possible
* `/kaihen/bin/game/main` is replaced.
    * This is from an [ounce-hbloader](https://github.com/calbeeb/ounce-hbloader-dvr) fork used to enable H.264 streaming of homebrew applications. This feature will not be integrated into future ounce-hbloader updates, so the fork will be updated in line with the upstream branch.
* `/kaihen/bin/hen/main` is replaced.
    * This is from a [kaiHEN fork](https://github.com/calbeeb/kaihen-dvr) used to enable global loading of subsdks. The feature may be integrated into future kaiHEN releases, at which point the readme & latest release will be updated.  

### Client Installation

Download `stream_client-<PLATFORM>.zip` from the latest release according to the device you're on, and extract all the files within to the same folder.

## Usage

### Switch 2 Usage
 
With the correct files on the SD card, the stream should be available as soon as you have run your exploit again.

### Client Usage

Run the executable for your platform, enter your Switch 2's IP (or select the USB-C connection mode), adjust any settings, then click connect.
Move your mouse in the window to show quick acess buttons for settings, or open them by pressing `Tab`:

* Bitrate: Adjusts the quality of the stream and how much data will be transferred. Options above 20M are only recommended when:
  * The Switch 2 is connected via USB-C
  * Either the Switch 2 or the client device is connected via ethernet, and the other device has a strong and uncongested 5Ghz connection
  * Both devices are connected via ethernet
* Resolution: only applies to the "Home Tiles" capture method. Select 720p if your network sometimes struggles with the 50Mbps required by 1080p, or you'd like a more consistent 60fps
* Idle USB-C: setting to off allows other apps to make use of the USB-C port when no stream client is connected 

## Building
To-do

## Credits

* **[exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce)** (ouncebrew, GPLv2 License) - Switch 2 `subsdk9` hooking framework used by `ounce-subsdk/`, forked from **[exlaunch](https://github.com/shadowninja108/exlaunch)** (shadowninja108) and incorporating **oss-rtld** (Thog, ISC License).
* **[kaiHEN](https://github.com/ouncebrew/kaihen)** (kaiHEN contributors, ISC License) - Switch 2 homebrew & background plugin runtime (`libkaihen_plugin` / `libkaihen`).
* **[libounce](https://github.com/ouncebrew/ounce-devkit)** (libounce contributors & libnx Authors, ISC License) - Switch 2 system service and kernel bindings (`libounce_core`).
* **[devkitPro](https://devkitpro.org/)** - `devkitA64` toolchain and `elf2nso` / `switch-tools`.
* **[ns2jb](https://gitlab.com/kurumuz/ns2jb)** (kurumuz) - Userland entrypoint used during testing.
* **[seedsow-semi-untethered](https://gitlab.com/rushinz/seedsow-semi-untethered)** (rushinz) - Userland entrypoint used during testing.
* **[SwitchBrew](https://switchbrew.org/)** - Horizon OS service documentation.

## License

* `stream-module/` and `client/` are licensed under the **MIT License** (see [LICENSE](LICENSE)).
* `ounce-subsdk/` is built on [exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce) and is licensed under the **GNU General Public License v2.0** (see [ounce-subsdk/LICENSE](ounce-subsdk/LICENSE)).