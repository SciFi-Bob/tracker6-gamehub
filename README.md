# Tobii Tracker 6 + Tobii Game Hub for Star Citizen on Linux

Runs the official **Tobii Game Hub** in a LUG Star Citizen Wine prefix, so
the game gets head and eye tracking from a **Tobii Tracker 6** through Tobii's
own software: Tobii's setup, calibration and tracking, unchanged.

**Status:** this needs a LUG Wine runner that includes the Tracker 6 Wine
patches. They have been proposed to the LUG project; once a LUG runner ships
them, [INSTALL.md](INSTALL.md) is how you get it working. Until then
`tracker6 status` reports that the runner doesn't have them.

## How it fits together

Two parts are needed:

1. **A LUG Wine runner with the Tracker 6 patches.** Seven generic Wine
   fixes (named-pipe listing, see-through WPF windows, monitor names under
   XWayland and Wayland, a fullscreen resize loop, DirectShow camera
   monikers and a .NET WMI stub). You pick the runner in the LUG Helper as
   usual.
2. **The camera bridge**, installed into the prefix by the `tracker6`
   script in this repo:

| Piece | What it does |
|---|---|
| `t6cam.sys` + `t6cam.inf` | A tiny Wine driver that registers the Tracker 6's camera interfaces, so Game Hub finds the camera on any USB port |
| `MediaCaptureClientLib.dll` | Stands in for Tobii's camera library, which needs Windows' camera stack (Wine has none), and gives Tobii's tracking software the camera frames from the Linux side |
| `t6feed` | Linux program that reads the Tracker 6 (UVC camera) and shares its frames with the stand-in; turns the picture for a bottom-mounted tracker |
| `t6camctl.dll` | Answers Game Hub's camera-orientation (top or bottom mount) requests |
| `t6start.exe` | Starts Game Hub once the tracker is ready in the prefix, and puts the stand-in back after a Game Hub update |
| `tracker6` | Installs, checks, repairs and removes all of the above |

None of Tobii's files are included or changed on disk apart from the one
camera library the stand-in replaces (Tobii's copy is kept beside it and put
back on uninstall). You install Game Hub yourself from Tobii's installer,
under Tobii's licence terms.

## Getting it

Download `tracker6-gamehub-VERSION.tar.gz` from the releases page and follow
[INSTALL.md](INSTALL.md). The bundle's own README lists every command and
everything `install` changes.

## Building

The release bundle is built in a Ubuntu 24.04 container (glibc 2.39, the
oldest LUG's runners support):

```
tools/make-release.sh VERSION
```

needs podman and a clean git tree; it writes
`dist/tracker6-gamehub-VERSION.tar.gz` and its `.sha256`. The same commit and
version always give the same bytes. For development, `bridge/build.sh` and
`driver/build.sh` build in place (g++, mingw-w64), and `./tracker6` from a
checkout uses those outputs.

## Known limits

- Game Hub doesn't work with Wine's Wayland display driver yet. `tracker6
  install` sets the prefix to Wine's X11 driver (XWayland), which also
  applies to Star Citizen in that prefix; uninstall puts it back.
- Tested on one machine so far: Nobara, KDE Plasma (Wayland session), NVIDIA.
- Not affiliated with Tobii, Cloud Imperium Games or the LUG.
