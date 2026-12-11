# hypr-kdeconnect-fix

A small user-level `xdg-desktop-portal` RemoteDesktop backend that makes KDE
Connect and Deskflow remote input, plus KeePassXC auto-type, work on Wayland
compositors that expose virtual input protocols.

KDE Connect already uses `org.freedesktop.portal.RemoteDesktop` for remote
mouse and keyboard input on Wayland. Some compositor-specific portal backends
expose screenshots, screencast, and global shortcuts, but not RemoteDesktop
input. This bridge fills that one missing portal backend interface and injects
events through `zwp_virtual_keyboard_manager_v1` and
`zwlr_virtual_pointer_manager_v1`.

This is a compatibility shim, not a compositor plugin. It was written for
Hyprland, but the core requirement is protocol support; it can also work on
wlroots or protocol-compatible compositors such as sway, river, Wayfire, labwc,
phosh, niri, and Umbriel when their portal routing is configured.

## Status

Implemented:

- relative pointer motion
- absolute pointer motion
- pointer button events
- smooth and discrete scrolling
- keyboard keycode input
- keyboard keysym input with Shift/AltGr resolution through `xkbcommon`
- Unicode keyboard text through EIS text events and a bounded dynamic keymap
- libei `ConnectToEIS` sender clients through a minimal `libeis` bridge

Not implemented:

- touchscreen events
- InputCapture/share-input-devices edge capture
- a permission dialog

KDE Connect 26.04+ prefers `ConnectToEIS` on Wayland. This bridge accepts that
path and translates incoming libei pointer, scroll, and keyboard events into the
same virtual-input backend used by the RemoteDesktop `Notify*` methods.

KDE Connect 26.04 and 26.08 type text by looking each character up in the
keymap of the EIS keyboard and sending only the keycode they find, without
modifiers. For KDE Connect sessions the bridge therefore advertises a lookup
keymap in which uppercase letters, AltGr symbols, Latin-1, Latin Extended-A,
common punctuation, Greek, Cyrillic, currency signs and part of Latin
Extended-B each sit on their own key, and turns those keys back into the right
characters. libei limits keyboards to 768 keycodes, so characters outside that
set (for example CJK or emoji) still cannot be typed from these KDE Connect
versions. Newer KDE Connect sends text through the EIS text device instead and
is not affected. Deskflow keeps receiving the normal layout keymap.

Deskflow can use this backend to receive keyboard and pointer input on
Hyprland, including Omarchy installations whose existing portal backend does
not expose RemoteDesktop. See [Deskflow setup](docs/deskflow.md).

## Dependencies

Build-time:

- CMake
- a C++23 compiler
- Qt 6.5+ Core/DBus
- `pkg-config`
- `wayland-client` 1.20+
- `wayland-scanner`
- `xkbcommon` 1.5+
- system `libeis` 1.6+ and, when building tests, `libei` 1.6+ (optional)
- when suitable system libraries are unavailable: Meson 0.57+, Ninja, Python 3,
  and the Python `jinja2` module to build the bundled libei 1.6.0 submodule

Runtime:

- a Wayland compositor exposing `zwlr_virtual_pointer_manager_v1`
- a Wayland compositor exposing `zwp_virtual_keyboard_manager_v1`
- `xdg-desktop-portal`
- `libeis` when using the system-library build
- KDE Connect or Deskflow

On Arch-like systems the useful package set is roughly:

```sh
sudo pacman -S cmake gcc pkgconf qt6-base wayland libxkbcommon libei xdg-desktop-portal
```

Arch Linux users can also install the community-maintained
[`hypr-kdeconnect-fix-git`](https://aur.archlinux.org/packages/hypr-kdeconnect-fix-git)
AUR package.

## Build

Clone with submodules, or initialize them in an existing checkout:

```sh
git clone --recurse-submodules https://github.com/gfhdhytghd/hypr-kdeconnect-fix.git
cd hypr-kdeconnect-fix
# For an existing checkout:
git submodule update --init --recursive
```

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/.local"
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
cmake --install build
```

CMake prefers system libeis/libei 1.6+. If a required library is missing or too
old, it builds the pinned `third_party/libei` submodule with Meson and links it
statically. The bundled build does not install or replace system libraries and
does not require libsystemd/libelogind; upstream tools, documentation and tests
are not built. Our own tests remain enabled by default.

On Debian/Devuan, the additional bundled-build tools can be installed with:

```sh
sudo apt install meson ninja-build python3-jinja2
```

To force the bundled build even when suitable system libraries exist, add
`-DHKCF_USE_BUNDLED_LIBEI=ON` to the CMake configure command. After changing this
option or `BUILD_TESTING`, use a fresh build directory.

This installs:

- `~/.local/bin/hypr-kdeconnect-portal`
- `~/.local/share/xdg-desktop-portal/portals/hypr-kdeconnect.portal`
- `~/.local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.hypr_kdeconnect.service`
- `~/.local/share/systemd/user/hypr-kdeconnect-portal.service`

The default build enables compiler/linker hardening on Linux, including PIE,
RELRO/BIND_NOW, stack protector, and fortify checks when the compiler supports
them.

The systemd user unit uses `RestrictNamespaces=true` and `SystemCallFilter=`
to limit namespace operations and system calls while preserving
[native client verification](docs/deskflow.md#native-client-refused-with-an-empty-app-id).

By default, the generated portal metadata is visible when `XDG_CURRENT_DESKTOP`
is one of `wlroots`, `Hyprland`, `sway`, `Wayfire`, `river`, `phosh`, `niri`,
`labwc`, or `umbriel`. If your compatible compositor uses a different desktop
id, set it at configure time:

```sh
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
  -DHKCF_PORTAL_USE_IN='wlroots;Hyprland;sway;Wayfire;river;phosh;niri;labwc;umbriel;your-desktop-id'
```

With Nix flakes:

```sh
nix build
nix flake check -L
```

Install the flake package into a user or system profile when you want the raw
package without the NixOS module:

```sh
nix profile install .#
```

The flake also provides a development shell with the CMake and Qt dependencies:

```sh
nix develop
```

NixOS flake example:

```nix
{
  inputs.hypr-kdeconnect-fix.url = "github:gfhdhytghd/hypr-kdeconnect-fix";

  outputs = { nixpkgs, hypr-kdeconnect-fix, ... }: {
    nixosConfigurations.my-host = nixpkgs.lib.nixosSystem {
      system = "x86_64-linux";
      modules = [
        hypr-kdeconnect-fix.nixosModules.default
        {
          services.hypr-kdeconnect-fix.enable = true;
        }
      ];
    };
  };
}
```

By default, the NixOS module installs the package, enables `xdg.portal`, adds the
backend to `xdg.portal.extraPortals`, and routes only
`org.freedesktop.impl.portal.RemoteDesktop` to `hypr-kdeconnect`. Keep your
existing portal defaults for screenshots, screencast, file chooser, and other
interfaces in `xdg.portal.config` or your desktop environment module.

If your compositor uses a different `XDG_CURRENT_DESKTOP` id, set it through the
module before rebuilding:

```nix
services.hypr-kdeconnect-fix = {
  enable = true;
  portalUseIn = [ "Hyprland" "your-desktop-id" ];
};
```

Note: Flake was tested only on NixOS x86_64 on Hyprland.

## Portal Configuration

Configure `xdg-desktop-portal` to route only RemoteDesktop to this backend, while
leaving your normal portal providers in charge of screenshot, screencast, global
shortcuts, file chooser, and other interfaces.

Hyprland example:

`~/.config/xdg-desktop-portal/portals.conf`:

```ini
[preferred]
default=gtk
org.freedesktop.impl.portal.ScreenCast=hyprland
org.freedesktop.impl.portal.Screenshot=hyprland
org.freedesktop.impl.portal.GlobalShortcuts=hyprland
org.freedesktop.impl.portal.RemoteDesktop=hypr-kdeconnect
```

niri example:

```ini
[preferred]
default=gnome;gtk;
org.freedesktop.impl.portal.Access=gtk
org.freedesktop.impl.portal.Notification=gtk
org.freedesktop.impl.portal.Secret=gnome-keyring
org.freedesktop.impl.portal.RemoteDesktop=hypr-kdeconnect
```

For other wlroots/protocol-compatible compositors, keep your existing
`portals.conf` defaults and add only:

```ini
org.freedesktop.impl.portal.RemoteDesktop=hypr-kdeconnect
```

Reload user units and restart the portal frontend after changing metadata or
`portals.conf`:

```sh
systemctl --user daemon-reload
systemctl --user restart xdg-desktop-portal
```

If D-Bus already activated an older bridge process, stop the user unit first:

```sh
systemctl --user stop hypr-kdeconnect-portal.service
```

If it was started by plain D-Bus activation instead of systemd, verify the
binary path before killing it:

```sh
pid="$(busctl --user status org.freedesktop.impl.portal.desktop.hypr_kdeconnect 2>/dev/null | awk -F= '/^PID=/{print $2; exit}')"
if [ -n "$pid" ] && [ "$(readlink -f "/proc/$pid/exe" 2>/dev/null)" = "$HOME/.local/bin/hypr-kdeconnect-portal" ]; then
  kill "$pid"
fi
```

## Verification

Check that the public portal frontend exposes RemoteDesktop:

```sh
busctl --user introspect \
  org.freedesktop.portal.Desktop \
  /org/freedesktop/portal/desktop \
  org.freedesktop.portal.RemoteDesktop
```

Check direct virtual pointer injection. These commands will move the pointer in
the current Wayland session:

```sh
hypr-kdeconnect-portal --self-test-motion 120 0
hypr-kdeconnect-portal --self-test-absolute 1440 900
hypr-kdeconnect-portal --self-test-scroll 0 120
hypr-kdeconnect-portal --self-test-scroll-discrete 0 3
```

On Hyprland, you can also check that the compositor sees the virtual devices:

```sh
hyprctl devices | rg 'hypr-kdeconnect|virtual|unknown-device'
```

## How It Works

1. KDE Connect calls the public portal frontend at
   `org.freedesktop.portal.Desktop`.
2. `xdg-desktop-portal` reads `portals.conf` and forwards RemoteDesktop backend
   calls to `org.freedesktop.impl.portal.desktop.hypr_kdeconnect`.
3. This bridge accepts KDE Connect sessions from the portal frontend and starts
   virtual input devices.
4. If KDE Connect calls `ConnectToEIS`, libei events are received through
   `libeis` and translated to the same virtual input path.
5. If a client uses the older RemoteDesktop `Notify*` calls, those are handled
   directly.
6. Pointer events are sent through `zwlr_virtual_pointer_v1`.
7. Keyboard events are sent through `zwp_virtual_keyboard_v1`.

The protocol XML files are included in this repository and compiled with
`wayland-scanner`, so the build does not depend on a local compositor source
tree.

## Security Notes

Compositors that expose the virtual input protocols usually expose them to
trusted local Wayland clients. This bridge does not add a graphical permission
prompt on top of that, so it narrows the D-Bus attack surface instead:

- RemoteDesktop and Session methods are accepted only from the current
  `org.freedesktop.portal.Desktop` owner.
- Sessions are bound to that D-Bus sender and capped in number.
- Accepted app ids are exact KDE Connect desktop ids,
  `org.deskflow.deskflow`, and `org.keepassxc.KeePassXC`; substring matches are
  rejected. Native clients with an empty or `surface-transient` app id must pass
  additional process checks.
  KDE Connect must own its D-Bus name and use a known daemon path. Deskflow's
  originating D-Bus process must match `/usr/bin/deskflow-core` or the exact
  absolute path set by `HKCF_DESKFLOW_EXECUTABLE` at build time; a matching
  basename or build-directory suffix is insufficient.
- Notify calls are checked against the selected device mask and bounded before
  being forwarded to Wayland.

Use it as a local-session compatibility bridge. Do not install it system-wide on
multi-user machines unless that trust model is acceptable.

## Troubleshooting

If KDE Connect still does not move the pointer:

```sh
busctl --user status org.freedesktop.impl.portal.desktop.hypr_kdeconnect
journalctl --user _COMM=hypr-kdeconnect --since '10 min ago' --no-pager
```

Restart KDE Connect whenever `xdg-desktop-portal` or this backend was
(re)started after `kdeconnectd`. KDE Connect keeps its old RemoteDesktop session
handle and never recreates it, so remote input silently stops and
`xdg-desktop-portal` logs `g_hash_table_lookup: assertion 'hash_table != NULL'
failed` for every movement:

```sh
kquitapp6 kdeconnectd || pkill -x kdeconnectd
kdeconnectd >/dev/null 2>&1 & disown   # or reopen KDE Connect / log in again
```

Then reopen Remote Input on the phone and move your finger once to create a
new session. If it still fails, collect both sides:

```sh
journalctl --user _COMM=hypr-kdeconnect --since '10 min ago' --no-pager
QT_LOGGING_RULES='kdeconnect.plugin.mousepad.debug=true' kdeconnectd
```

If the RemoteDesktop interface is missing from the public frontend, check:

```sh
cat ~/.config/xdg-desktop-portal/portals.conf
ls ~/.local/share/xdg-desktop-portal/portals/hypr-kdeconnect.portal
systemctl --user restart xdg-desktop-portal
```

If an old binary keeps running after reinstall:

```sh
systemctl --user stop hypr-kdeconnect-portal.service
pid="$(busctl --user status org.freedesktop.impl.portal.desktop.hypr_kdeconnect 2>/dev/null | awk -F= '/^PID=/{print $2; exit}')"
if [ -n "$pid" ] && [ "$(readlink -f "/proc/$pid/exe" 2>/dev/null)" = "$HOME/.local/bin/hypr-kdeconnect-portal" ]; then
  kill "$pid"
fi
```

## Uninstall

```sh
rm -f ~/.local/bin/hypr-kdeconnect-portal
rm -f ~/.local/share/xdg-desktop-portal/portals/hypr-kdeconnect.portal
rm -f ~/.local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.hypr_kdeconnect.service
rm -f ~/.local/share/systemd/user/hypr-kdeconnect-portal.service
systemctl --user daemon-reload
systemctl --user restart xdg-desktop-portal
```

Also remove the `org.freedesktop.impl.portal.RemoteDesktop=hypr-kdeconnect` line
from `~/.config/xdg-desktop-portal/portals.conf`.

## AI-powered maintenance

This repository uses AI-powered automated maintenance, shared with the maintainer's other
Hyprland plugins and the [Hyprland fork](https://github.com/gfhdhytghd/Hyprland). An agent
checks new issues, pull requests and comments every two hours (replies and reviews within
about ten minutes), so your [issues](https://github.com/gfhdhytghd/hypr-kdeconnect-
fix/issues) and [pull requests](https://github.com/gfhdhytghd/hypr-kdeconnect-fix/pulls)
will usually be handled or receive a response within three hours. Human maintainers
periodically review the project and its changes to ensure code quality.

The agent may reply, review, request changes, fix reproducible bugs, merge contributor pull
requests, and push to the long-lived branches (`master`). Before anything is merged or
pushed, the change is built and tested in a sandbox against the exact Hyprland revision each
branch targets, and reviewed independently. Larger changes (hooks or ABI, config semantics,
Hyprland pin bumps, packaging) are opened as a pull request for the maintainer instead.
Releases, tags and marketplace submissions stay manual.

If you want a human to look at something, say so in the issue or pull request; the agent
then steps back and briefs the maintainer. The pipeline is documented in
[hymission/maintenance](https://github.com/gfhdhytghd/hymission/tree/master/maintenance).
