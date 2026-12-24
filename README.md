# LDTMI Proton Fix

[![Tests](https://github.com/PericlesSavio/ldtmi-proton-fix/actions/workflows/tests.yml/badge.svg?branch=main)](https://github.com/PericlesSavio/ldtmi-proton-fix/actions/workflows/tests.yml)

Makes [*Ladies, Don't Tempt My Immortality*](https://store.steampowered.com/app/4190070/) playable on Linux.

Proton runs the game itself without trouble, but the game crashes as soon as it opens its first video. This project
replaces the one file responsible, the video plugin. It is an unofficial fix, not affiliated with the developer.

This is an early version and may have bugs. Reports are welcome: see [Problems](#problems).

You need your own copy of the game from Steam. No game files are included.

**Made with AI assistance:** Claude Code (model Claude Opus 5.6), directed and tested by the author.

## Install

With the game closed, paste this in a terminal:

    curl -fsSL https://github.com/PericlesSavio/ldtmi-proton-fix/releases/latest/download/ldtmi-proton-fix | bash

Then start the game from Steam. That is all: the script finds the game, keeps the original plugin and needs no
administrator password or launch options.

If Steam does not offer to run the game, choose a Proton version in *Properties > Compatibility*.

**Without the terminal:** download the zip from the
[latest release](https://github.com/PericlesSavio/ldtmi-proton-fix/releases/latest), extract it and open the file
`ldtmi-proton-fix` with a double click, choosing to execute it.

**By hand:** the fix is a single file, so you can also replace it yourself.

1. Download `AVProVideoWinRT.dll` from the
   [latest release](https://github.com/PericlesSavio/ldtmi-proton-fix/releases/latest).
2. In Steam, right-click the game and choose *Manage > Browse local files*.
3. Open the folder `LDTMI_Data/Plugins/x86_64`.
4. Rename the `AVProVideoWinRT.dll` that is there to `AVProVideoWinRT.dll.orig`.
5. Copy the downloaded file to that folder.

After a game update, prefer the command: it checks that the fix still matches the game.

## Undo

In Steam, use *Properties > Installed Files > Verify integrity of game files*. Or, in a terminal:

    curl -fsSL https://github.com/PericlesSavio/ldtmi-proton-fix/releases/latest/download/ldtmi-proton-fix | bash -s remove

## After a game update

An update may bring the original plugin back, and the crash with it. Install again. If the update changed the plugin
itself, the script changes nothing and says so.

## Compatibility

Tested on 23 December 2026 with game version 1.0.3.296, on Fedora 45 with an AMD Radeon RX 7600.

| Proton | Result |
|---|---|
| 9.0-4 | Works |
| 10.0-4 | Works |
| 11.0-3 | Works |
| Experimental (11.0-20261209) | Works |
| Hotfix (20261207-2) | Works |

In each version: opening, menu, sound, a full story scene with subtitles, a choice and the scene that follows it.

The game has not been played from start to finish. Other graphics cards, distributions and the Steam Deck have not been
tested.

## How it works

The game is made with Unity and plays its videos with the AVPro Video plugin. Its file `AVProVideoWinRT.dll` uses a
Windows component, `Windows.Media.Streaming.Adaptive`, that Wine and Proton do not have.

The replacement offers the same functions to the game and does the work with FFmpeg (decoding), Direct3D 11 (picture)
and WASAPI (sound). Everything else stays with Proton. The function list comes from the C# source in the public
AVPro Video 3.0.1 trial package.

Many of the videos are encrypted. The game gives the key to the plugin while it runs, and the replacement uses it as the
original does. This repository contains no keys, and the program does not save or log them.

## Build

Building needs the MinGW-w64 compiler for 64-bit Windows, `nasm`, `make`, `curl`, `xz` and `zip`.

| Distribution | Command |
|---|---|
| Fedora | `sudo dnf install mingw64-gcc nasm make curl xz zip` |
| Debian, Ubuntu | `sudo apt install gcc-mingw-w64-x86-64 nasm make curl xz-utils zip` |
| Arch | `sudo pacman -S mingw-w64-gcc nasm make curl xz zip` |

`make` builds the plugin, and `./ldtmi-proton-fix` then installs it. `make dist` makes the files of a release. The first
build downloads the FFmpeg source and compiles a small part of it.

## Tests

- `make check` makes a short encrypted video and checks picture, timing, seeking, audio tracks, speed, looping and
  errors.
- `make stress` opens and swaps five videos at once.

Both need Wine and FFmpeg (with `libx264`), and run on GitHub at each push. The game itself is not part of them.

## Problems

**The script does not find the game:** give its folder at the end, as in
`./ldtmi-proton-fix install "/path/to/Ladies Dont Tempt My Immortality"`.

**The game still crashes or shows a bad picture:** set the launch options in Steam to the line below, repeat
what you did, and attach `/tmp/ldtmi.log` to an [issue](https://github.com/PericlesSavio/ldtmi-proton-fix/issues):

    LDTMI_LOG='Z:\tmp\ldtmi.log' %command%

## License

[GPL-3.0-or-later](LICENSE). The plugin includes parts of [FFmpeg](https://ffmpeg.org) 9.0.3, unmodified, under the
LGPL-2.1-or-later. `tools/build-ffmpeg.sh` shows where its source comes from and how it is built.
