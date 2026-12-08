# Getting the Tracker 6 working with Tobii Game Hub

This takes about 20 minutes plus Tobii's setup and calibration. Everything
here can be undone (last section).

## What you need

- A **Tobii Tracker 6** plugged in.
- **Star Citizen installed with the LUG Helper**, working as normal. These
  steps use its default prefix, `~/Games/star-citizen`; replace it with your
  own path if it's elsewhere.
- A **LUG Wine runner that includes the Tracker 6 patches** (step 1).
- The **TurboJPEG** library:
  - Fedora / Nobara: `sudo dnf install turbojpeg`
  - Debian / Ubuntu / Mint / Pop!_OS: `sudo apt install libturbojpeg0`
  - Arch / CachyOS / Manjaro: `sudo pacman -S libjpeg-turbo`
- About 1 GB free in the prefix's drive (Game Hub and .NET).

If you use **tobii-faithful**, stop its adapter while you use Game Hub, or
Star Citizen may talk to it instead: `systemctl --user stop tobii-adapter.service`
(start it again afterwards).

Close Star Citizen and the RSI Launcher before each step below.

## 1. Switch to a runner with the Tracker 6 patches

In the LUG Helper, open **Manage Wine Runners**, install a LUG Wine runner
that includes the Tracker 6 patches, and select it for your Star Citizen
installation. Start Star Citizen once and check the game works on it.

`tracker6 status` (step 3) tells you whether the runner has the patches.

## 2. Install Tobii Game Hub into the prefix

1. Download **Tobii Game Hub** for Windows from Tobii's website.
2. Open a shell for the prefix with the launch script; it sets up the
   prefix and its Wine runner for you:

   ```
   ~/Games/star-citizen/sc-launch.sh shell
   ```

3. In that shell, run the installer:

   ```
   wine ~/Downloads/TobiiGameHub-win-Setup.exe
   ```

   Click **Install** for the Visual C++ and .NET runtimes it asks for, and
   accept Tobii's licence.
4. Game Hub starts when the installer finishes. Stop it and the prefix
   with `wineserver -k`, then `exit` the shell.

## 3. Install the camera bridge

1. Download `tracker6-gamehub-VERSION.tar.gz` and its `.sha256` from this
   repo's releases page, and check it:

   ```
   cd ~/Downloads
   sha256sum -c tracker6-gamehub-VERSION.tar.gz.sha256
   tar -xzf tracker6-gamehub-VERSION.tar.gz
   ```

2. Install:

   ```
   ~/Downloads/tracker6-gamehub-VERSION/tracker6 install
   ```

   Add `--prefix /path/to/prefix` if yours isn't `~/Games/star-citizen`. It
   finds the runner from your launch script, and asks for your password
   once, to install a udev rule that lets Wine open the tracker. It ends
   with a check of everything; anything marked **FIX** says what to do.

## 4. Play

1. Start Star Citizen as normal (LUG Helper or desktop entry). Game Hub now
   starts hidden, before the RSI Launcher.
2. **First time only:** open Game Hub from its icon in the system tray and
   run its setup: it asks whether the tracker is above or below your screen,
   then calibrates.
3. Play. Head tracking and eye tracking work as on Windows (enable them in
   the game's Tobii settings if they're off).
4. Quit the game and the RSI Launcher as usual; Game Hub and the prefix stop
   with them.

If you later update the launch script from the LUG Helper, it replaces the
lines that start Game Hub: run `tracker6 repair` afterwards. `repair` also
fixes anything `tracker6 status` reports.

## Problems and feedback

Open an issue on this repo with:

- what worked and what didn't (setup, calibration, head tracking, eye tracking);
- the output of `~/Downloads/tracker6-gamehub-VERSION/tracker6 status`;
- your distro, desktop (KDE, GNOME…, Wayland or X11) and GPU;
- if something failed, these logs from the prefix
  (`~/Games/star-citizen/…`):
  - `drive_c/ProgramData/tracker6/t6start.log` and `t6feed.log`
  - `gamehub-launch.log`
  - the newest file in `drive_c/users/<you>/AppData/Local/TobiiGameHubData/Logs/`

## Undo

1. Remove the bridge (restores Tobii's file, the launch script, Wine's
   display setting and the registry; removes the udev rule):

   ```
   ~/Downloads/tracker6-gamehub-VERSION/tracker6 uninstall
   ```

2. Optional: uninstall Game Hub (`~/Games/star-citizen/sc-launch.sh shell`,
   then `wine uninstaller`), and switch runners back in the LUG Helper.
