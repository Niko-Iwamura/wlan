# Testing on a virtual screen (Xvfb, Kubuntu)

Tools: `xvfb-run`, `xdotool`, ImageMagick (`import`, `identify`).

## Screenshot that is not black

```bash
cat > /tmp/shot.sh <<'EOF'
./wifi-report-atlas data/map_sample.json >"$1/app.log" 2>&1 & P=$!
W=$(timeout 40 xdotool search --sync --onlyvisible --name 'Atlas' | head -1)
[ -n "$W" ] || { echo "no window"; kill $P; exit 1; }
xdotool windowmove $W 0 0 windowsize $W 1600 900
sleep 3
import -window root "$1/shot.png"
identify -format 'mean=%[fx:mean] colors=%k\n' "$1/shot.png"   # mean=0 is black
kill $P
EOF

T=$(mktemp -d)
env -u WAYLAND_DISPLAY GDK_BACKEND=x11 NO_AT_BRIDGE=1 \
    XDG_DATA_HOME=$T/data XDG_CACHE_HOME=$T/cache \
    timeout 80 xvfb-run -a -s "-screen 0 1600x900x24" bash /tmp/shot.sh $T
echo $T/shot.png
```

## Why a screen comes out black

- **Screenshot taken too early.** With an empty cache the window took 8–9 s to
  appear. Wait with `xdotool search --sync`, not a fixed short `sleep`.
- **Window opened on the real desktop.** In a Wayland session GTK may prefer
  Wayland. Unset `WAYLAND_DISPLAY` and set `GDK_BACKEND=x11`.
- **App and screenshot on different displays.** Run both inside the same
  `xvfb-run` script.
- **The app exited.** Read `app.log`.

## Good to know

- `XDG_DATA_HOME` keeps tests away from the real `networks.db`.
- There is no window manager, so set the window position and size yourself.
- `D-Bus` / `proxy` warnings in the log did not stop rendering. If they get in
  the way, wrap the command in `dbus-run-session --`.
- `xdotool` clicks did **not** switch tabs in our test on this setup (cause not
  found). Check clicks by hand, or try with a window manager.
