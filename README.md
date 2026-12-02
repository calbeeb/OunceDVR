# OunceDVR

## About

This repo makes use of [exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce) to hook into native Switch 2 & Switch 2 Edition games and capture 1080p60 video, alongside `auddmg:u` and `audsmx:u` for 48kHz 16-bit stereo audio, and streams both to a client over TCP.

This README is human-written, but the code & research behind this project are **significantly AI-assisted**.

Only tested with:
* a v23.0.1 Switch 2 jailbroken through kurumuz's [ns2jb](https://gitlab.com/kurumuz/ns2jb) & through rushinz's [seedsow-semi-untethered](https://gitlab.com/rushinz/seedsow-semi-untethered)
* kaiHEN 20261201.1
* Gameplay rendered at 1080p/1440p & 60fps (Mario Kart World, Nintendo Switch Sports Resort, Legends Z-A Switch 2 Edition)
* Windows client

## Features

* Streams H.264 video and stereo audio to a connected client
    * 1920x1080 capture at 60fps with bitrates between 2Mbps and 24Mbps
    * 48kHz & 16-bit audio with volume controls
* Connection via TCP
  * A client can connect over a network to the Switch 2 using TCP, this supports seamlessly swapping between docked and handheld modes.
  * Swapping between ethernet & wireless connections should automatically use the correct IP, and only the client will need to be restarted
* Client options:
  * Via GUI with `client-GUI.py`/`client-GUI.exe`, or through a terminal with `ffplay-client.py`. Live controls through buttons and key inputs respectively.
  * (Upcoming) Via OBS as a browser source, with live controls through a custom browser dock
* On-device configuration:
    * `OunceDVR-config.nro` allows for changing various stream options and checking plugin status 
* Switching apps and visiting the home menu are handled safely
    * The capture method used is not able to function on the home screen or during a game's black boot screen, but deals with these transitions safely to prevent system panics
* Works in both docked and handheld mode
    * Stream continues without issue when swapping between docked and handheld, and minimal performance is lost when streaming in handheld mode.

## Known Issues

* Home menu is currently not captured
  * This is a limitation of how capture is done, requiring that a game is running to provide encoder access. Methods to include home menu capture are being explored
* Only Switch 2 games are supported
  * Currently a limitation of stock kaiHEN, future updates should allow for patches to apply to Switch 1 games. Once implemented the project should be able to work on all games, though Switch 1 game capture has not been tested.
* Stream resolution cannot exceed 1080p or 60fps
  * Unfortunately a hardware limitation, as the system module `gsv:s1` used hard caps encoder output to 1080p and there isn't enough performance to push higher resolutions or framerates either way.
* USB support is gone
  * An intentional change with it seeming to be a niche option. Its removal is just to simplify testing, and may come back in future updates.

Only a small subset of Switch 2/Switch 2 Edition games have been tested; please reach out with logs & details on what visually went wrong in the client/on the Switch 2 (either create an issue on the repo or contact over discord). 

## Installation

### Switch 2 Installation
Make sure you are successfully able to boot into kaiHEN before attempting installation. Requires kaiHEN 20261201.1 or later

1. Download `OunceDVR-module.nso` (and optionally `OunceDVR-config.nro`) and `subsdk9` from the latest release 
2. Copy `OunceDVR-module.nso` to `sdmc:/kaihen/plugins`, creating the `plugins` folder if needed. (if downloaded, copy `OunceDVR-config.nro` to `sdmc:/switch/OunceDVR`)
    * If updating or replacing `OunceDVR-module.nso`, delete `sdmc:/kaihen/plugin-packages/OunceDVR-module.nsp`. You currently must reboot for changes to take effect
3. For each game you want to stream, copy `subsdk9` to `sdmc:/kaihen/contents/<TITLE_ID>/exefs/subsdk9`, replacing `<TITLE_ID>`. The install path for Mario Kart World would be `sdmc:/kaihen/contents/0400C3F00006E000/exefs/subsdk9` for example.
    * Currently, this must be done for each game individually. Updates may add functionality to do this semi-automatically through `OunceDVR-config.nro`, or be applied globally if kaiHEN updates to allow this

### Client Installation

Download `stream-client.zip` from the latest release, and extract all the files within to the same folder.

## Usage

### Switch 2 Usage
 
With the correct files on the SD card, the stream should be available as soon as a game with a `subsdk9` patch is launched. Plugin status can be checked with `OunceDVR-config.nro` (checking if specific games are enabled is not yet implemented)

#### Streamer Config

`OunceDVR-module.nso` ships with all features enabled and default values for video & audio stream ports, but these can be edited at `sdmc:/switch/OunceDVR/streamer.cfg`. 
If the file does not exist it will be created on first load, and any changes require a restart to apply.
If any issues are found the default values will be used and the problematic line will be logged in `sdmc:/switch/OunceDVR/logs/streamer.log`
The default `sdmc:/switch/OunceDVR/streamer.cfg` is as seen below:

```
# OunceDVR boot configuration
# Booleans accept: true, false, 1, 0
# Ports accept: 1-65535 (video_port and audio_port must differ)
# Delete this file to regenerate defaults.
streaming_enabled = true
audio_enabled = true
video_port = 8080
audio_port = 8081
```

### Client Usage
For GUI interface usage on Windows:
1. Open `client-GUI.py`
2. Enter your console's IP address
3. Change the starting volume or toggle audio streaming as required
4. Click start! The stream client will open and connect to your console, and the GUI will switch to its controls. Capture will display as soon as a game with `subsdk9` patched in has launched.
  * Change volume and bitrate with their sliders, by scrolling or by click & drag
  * Mute/unmute the stream with a button
5. When you're done streaming, or want to change connection settings, use the provided button to cleanly close the stream. Alternatively, press `Esc` or `q` whilst focused on the stream window to do the same.

[CustomTKinter](https://github.com/TomSchimansky/CustomTkinter) is required for the GUI.

For `ffplay-client.py`: 
1. Ensure `ffmpeg` is installed
2. Run `python ffplay-client.py <SWITCH2-IP>`
    * Press `Up/Down Arrow` to increase and decrease stream volume in steps of 5%.
    * Press `+/-` or `[/]` to increase and decrease the bitrate in steps of 2Mbps.
    * Press `m` to mute/unmute the stream. 
    * Controls require you to click on the terminal first.
3. Press `Esc` or `q` to quit the stream.

## Building
Only tested on Windows.
Ensure you have installed [devkitPro](https://devkitpro.org/) and [ounce-devkit](https://github.com/ouncebrew/ounce-devkit) properly.

### MSYS2/Bash
Run `make` in `stream-conf/` and `stream-module` to build `OunceDVR-config.nro` and `OunceDVR-module.nso`.
Building `subsdk9` is not yet implemented

### Powershell
Run `.\build.ps1` in `stream-conf/`, `stream-module/`, and `stream-hook/` to build `OunceDVR-config.nro`, `OunceDVR-module.nso`, and `subsdk9` respectively

## Untested Environments
The following are some environments I have not tested the project in, and would love feedback on! Feel free to reach out to me in the r/switch2hacks discord and let me know how things work out, especially if part of your setup matches anything below.

* Other Switch 2/Switch 2 Edition games:
  * Only tested with Mario Kart World, Nintendo Switch Sports Resort, and Pokémon Legends: Z-A - Nintendo Switch 2 Edition.
  * Feedback on compatibility with other games, as well as compatibility with games running at 1440p, 4K, or 120fps

## Credits

* **[exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce)** (ouncebrew, GPLv2 License) - Switch 2 `subsdk9` hooking framework used by `stream-hook/`, forked from **[exlaunch](https://github.com/shadowninja108/exlaunch)** (shadowninja108) and incorporating **oss-rtld** (Thog, ISC License).
* **[kaiHEN](https://github.com/ouncebrew/kaihen)** (kaiHEN contributors, ISC License) - Switch 2 homebrew & background plugin runtime (`libkaihen_plugin` / `libkaihen`).
* **[libounce](https://github.com/ouncebrew/ounce-devkit)** (libounce contributors & libnx Authors, ISC License) - Switch 2 system service and kernel bindings (`libounce_core`).
* **[devkitPro](https://devkitpro.org/)** - `devkitA64` toolchain and `elf2nso` / `switch-tools`.
* **[ns2jb](https://gitlab.com/kurumuz/ns2jb)** (kurumuz) - Userland entrypoint used during testing.
* **[seedsow-semi-untethered](https://gitlab.com/rushinz/seedsow-semi-untethered)** (rushinz) - Userland entrypoint used during testing.
* **[SwitchBrew](https://switchbrew.org/)** - Horizon OS service documentation.
* **PC Client Dependencies:**
  * [FFmpeg / ffplay](https://ffmpeg.org/)
  * [NumPy](https://numpy.org/) (BSD 3-Clause, optional for audio volume scaling)
  * [CustomTKinter](https://github.com/TomSchimansky/CustomTkinter)

## License

* `stream-module/`, `stream-conf/`, and `client/` are licensed under the **MIT License** (see [LICENSE](LICENSE)).
* `stream-hook/` (`subsdk9`) is built on [exlaunch-ounce](https://github.com/ouncebrew/exlaunch-ounce) and is licensed under the **GNU General Public License v2.0** (see [stream-hook/LICENSE](stream-hook/LICENSE)).