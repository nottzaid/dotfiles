# Dotfiles

My CachyOS / Niri desktop configuration.

From this checkout, with GNU Stow installed:

```sh
stow --no-folding -t ~ home
stow --no-folding -d hosts -t ~ desktop
systemctl --user enable launcher-curate.path launcher-curate.service earshotd emacs
```

Existing files can conflict with Stow; review them before replacing them.
These links make checkout edits live.

- [home/.config/niri/config.kdl](home/.config/niri/config.kdl): Niri compositor, keybindings, borders, and startup daemons.
- [home/.config/waybar/](home/.config/waybar/) & [home/.local/bin/niri-bar-map](home/.local/bin/niri-bar-map): romanticized i3bar bottom bar with a proportional 2D active-row filmstrip map.
- [home/.config/fuzzel/fuzzel.ini](home/.config/fuzzel/fuzzel.ini), [home/.config/fnott/fnott.ini](home/.config/fnott/fnott.ini), [home/.config/swaylock/config](home/.config/swaylock/config): matching square `#131318` / `#4c7899` / `#bdc2ff` theme.
- [hosts/desktop/.local/bin/display-mode](hosts/desktop/.local/bin/display-mode): `HDMI-A-2` mirror/extend via `wl-mirror` (`Super+Shift+M` or bar right-click) and link off/on (`Super+Alt+M` or bar left-click).
- [packages/](packages/): package lists.
- [system/](system/): install manually as root; `etc/` maps to `/etc/`, `libexec/` to `/usr/local/libexec/`.
- [tests/](tests/): run the shell scripts individually.
