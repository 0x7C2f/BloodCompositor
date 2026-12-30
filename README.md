# BloodCompositor (`bc`)

A standalone DRM/KMS dynamic tiling Wayland compositor written in [Blood](https://blood-lang.org) (`0.0.26`).

## Features
- Standalone DRM/KMS output via `libdrm` + `libseat` (works with `seatd` and `systemd-logind`) — no `wlroots` dependency
- `wayland-server` + `xdg-shell` + `wl_shm` software compositing
- Dynamic **dwindle** and **master** tiling layouts with gaps, floating toggle, and 9 workspaces
- Blood crimson theme defaults (`#dc2626` active border, `#27272a` inactive border, `#0b0b0e` background)
- Keyboard input via `libinput` + `xkbcommon` with `Ctrl+Alt+F1..F12` VT switching
- Config file at `~/.config/bloodcompositor/config` (or `~/.bcrc`)

## Build & Verify
```sh
blood check
blood test
blood build --release --lto full -o ~/.local/bin/bc
bc --check-config
bc --test-layout
```

## Keybindings
| Binding | Action |
|---|---|
| `Super + Return` | Launch terminal (default: `bs`) |
| `Super + Q` | Close focused window |
| `Super + J` / `K` | Focus next / previous window |
| `Super + L` | Toggle `dwindle` / `master` layout |
| `Super + V` | Toggle floating on focused window |
| `Super + 1..9` | Switch workspace |
| `Super + Shift + 1..9` | Move focused window to workspace |
| `Super + Shift + E` | Exit BloodCompositor |
| `Ctrl + Alt + F1..F12` | Switch VT |

## Wayland Session
Copy `bloodcompositor.desktop` to `/usr/share/wayland-sessions/` or run `bc` directly from a Linux TTY.
