# Tobii Game Hub (Tracker 6) lines for LUG's sc-launch.sh.
# Uses the script's own $WINEPREFIX and $wine_path. Does nothing unless Game
# Hub is installed in the prefix.

# --- A: after the "wineserver -k" cleanup, before the RSI Launcher line ---
# Start Game Hub hidden (in the tray), as Windows does at login. t6start.exe
# waits for the tracker to be ready in the prefix first. The game's overlays
# (MangoHud, vkBasalt) are not for Game Hub.
if [ -f "$WINEPREFIX/drive_c/ProgramData/tracker6/t6start.exe" ]; then
    env -u MANGOHUD -u ENABLE_VKBASALT "$wine_path"/wine 'C:\ProgramData\tracker6\t6start.exe' \
        > "$WINEPREFIX/gamehub-launch.log" 2>&1 &
    gamehub_started=1
fi

# --- B: after the RSI Launcher line ---
# The launcher has exited. Game Hub would keep the prefix running (it has no
# quit path under Wine: a logoff message makes it restart itself), so once
# the game has exited too, stop the prefix - what this script's next launch
# would do anyway.
if [ -n "$gamehub_started" ]; then
    while "$wine_path"/winedbg --command "info proc" 2>/dev/null | grep -qi 'StarCitizen\.exe'; do
        sleep 5
    done
    "$wine_path"/wineserver -k
fi
