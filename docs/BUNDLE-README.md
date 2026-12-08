# Tracker 6 bridge for Tobii Game Hub under Wine

Version @VERSION@ (source commit @COMMIT@).

Lets the official Tobii Game Hub use a Tobii Tracker 6 inside a Wine prefix,
so Star Citizen gets head and eye tracking from Tobii's own software. Contains
none of Tobii's files: you install Game Hub from Tobii's installer, and this
bundle adds the camera bridge next to it.

## What you need

- A Tobii Tracker 6 (USB 2104:0410).
- A LUG Star Citizen prefix with a Wine runner that has the Tracker 6
  patches (`tracker6 status` checks).
- Game Hub installed in that prefix (run Tobii's installer in it).
- The TurboJPEG library (Fedora: `turbojpeg`, Debian/Ubuntu: `libturbojpeg0`,
  Arch: `libjpeg-turbo`).

## Commands

```
./tracker6 install     add the bridge to the prefix (safe to run again)
./tracker6 status      check everything; changes nothing
./tracker6 repair      put back anything missing or replaced
./tracker6 uninstall   remove the bridge and restore Tobii's file
./tracker6 version     print the bundle version
```

Options: `--prefix DIR` (default `$WINEPREFIX`, else `~/Games/star-citizen`),
`--wine DIR` (the runner's `bin` folder; default: `wine_path` from the
prefix's `sc-launch.sh`), `--no-udev`, `--no-launch`. Close Star Citizen, the
RSI Launcher and Game Hub before `install`, `repair` or `uninstall`.

After installing, start Star Citizen as usual. Game Hub starts hidden before
the RSI Launcher, and the prefix stops when the launcher and the game have
closed. The first time, open Game Hub and run its setup: it asks whether the
tracker is above or below the screen.

## What install changes

All of it is undone by `uninstall`:

- `C:\ProgramData\tracker6\`: `t6feed` (reads the camera on the Linux side),
  `t6start.exe` (starts Game Hub once the tracker is ready, and puts the
  stand-in back after a Game Hub update), `t6camctl.dll` (answers Game Hub's
  camera-orientation requests), a copy of the stand-in, and logs.
- The camera driver: `t6cam.inf` in `C:\windows\inf`, `t6cam.sys` in
  `C:\windows\system32\drivers`. Wine installs it for the tracker by itself.
- Game Hub's `MediaCaptureClientLib.dll` is replaced by the stand-in; Tobii's
  file is kept beside it as `MediaCaptureClientLib_real.dll`.
- Registry: the `t6camctl` COM class, `DOTNET_SYSTEM_GLOBALIZATION_USENLS=1`
  in the user environment, and the VC++ 2013 runtime marker if it's missing.
- Wine's display driver is set to X11 for the prefix (`Graphics=x11`):
  Game Hub doesn't work with Wine's Wayland driver yet, which LUG's newer
  runners use by default. Star Citizen in that prefix then also runs
  through XWayland. Uninstall puts the previous setting back.
- `sc-launch.sh`: lines that start Game Hub before the RSI Launcher and stop
  the prefix after the game, between `# >>> tracker6` marker lines. Your
  original is kept as `sc-launch.sh.tracker6-backup`.
- `/etc/udev/rules.d/60-tobii-tracker6.rules`, so Wine can open the
  tracker's USB device (asks for your password).

## For the LUG Helper

The bundle is self-contained: unpack it anywhere and run `tracker6` from
there. It needs bash and coreutils, and starts Wine only for `regedit`.

1. Download `tracker6-gamehub-VERSION.tar.gz` and its `.sha256`, and check
   it: `sha256sum -c tracker6-gamehub-VERSION.tar.gz.sha256`.
2. Unpack: `tar -xzf tracker6-gamehub-VERSION.tar.gz`.
3. Make sure Game Hub is installed in the prefix (Tobii's installer).
4. Run:

   ```
   tracker6-gamehub-VERSION/tracker6 install --prefix "$WINEPREFIX" --wine "$runner/bin"
   ```

   - The udev rule is installed with `pkexec` (else `sudo`). To install it
     yourself, pass `--no-udev` and copy `files/60-tobii-tracker6.rules` to
     `/etc/udev/rules.d/`, then `udevadm control --reload` and
     `udevadm trigger --action=change --subsystem-match=usb --attr-match=idVendor=2104 --attr-match=idProduct=0410`.
   - Recommended: carry the Game Hub lines in your `sc-launch.sh` template
     (`files/sc-launch-gamehub.sh`: block A after `wineserver -k`, block B
     after the RSI Launcher line). They do nothing unless the bridge is
     installed, and a launch-script update that replaces the user's script
     with the template would otherwise drop the lines `install` adds. When
     the script already has them, `install` leaves it alone (or pass
     `--no-launch`).
5. Exit status: 0 when everything checks out; 1 when something needs fixing
   (each problem is printed with a `FIX` line in plain words). `status` uses
   the same codes and never changes anything.

Re-run `install` (or `repair`) with a newer bundle to update. `uninstall`
takes the same options.

## Files

| File | What it is |
|---|---|
| `tracker6` | The install / status / repair / uninstall script |
| `files/t6feed` | Linux program: streams the Tracker 6 into `/dev/shm` for the stand-in |
| `files/MediaCaptureClientLib.dll` | The camera stand-in Game Hub loads in place of Tobii's camera library |
| `files/t6camctl.dll` | Answers Game Hub's camera-orientation (roll) requests |
| `files/t6start.exe` | Starts Game Hub once the tracker is ready; repairs the stand-in after updates |
| `files/t6cam.inf`, `files/t6cam.sys` | Camera driver: registers the tracker's camera interfaces in Wine |
| `files/60-tobii-tracker6.rules` | udev rule for the tracker's USB device |
| `files/sc-launch-gamehub.sh` | The lines `install` adds to `sc-launch.sh` |
| `SHA256SUMS` | Checksums of the files above |

## When something goes wrong

Run `./tracker6 status` first. Logs, in the prefix:

- `drive_c/ProgramData/tracker6/t6start.log`: Game Hub starts and stand-in repairs;
- `drive_c/ProgramData/tracker6/t6feed.log`: the camera feed;
- `gamehub-launch.log`: Wine's output for Game Hub;
- `drive_c/users/<you>/AppData/Local/TobiiGameHubData/Logs/`: Game Hub's own logs.
