# fenriz-maintenance

One window that says whether an Arch system needs attention, and takes care of it: Arch packages, AUR, Flatpak,
firmware, and whether to restart. Works in any desktop; [fenriz](../README.md) is not required.

## What it does

- **Review:** every change is listed before anything is installed, with Arch news on top. Choose per source, not per
  package: Arch does not support partial upgrades.
- **Update:** Arch, AUR, Flatpak, then firmware, behind one progress bar. Anything unexpected, such as a package to
  remove, is asked in plain language. Closing the window does not stop it, and you are notified when it needs you.
- **AUR:** shows what changed in the build scripts and builds exactly what you reviewed. An update is ticked for you
  only when nothing but the version and checksums changed.
- **Free up space:** lists what can go and how much it frees: old package downloads, what yay and paru left behind,
  Flatpak runtimes no app needs, and packages nothing depends on. Each installed package keeps its newest two downloads.
- **Merge** `.pacnew` files in your own diff program.

Nothing is installed without your say, and the window never runs as root: package changes go through a separate process
that asks for your password.

## Background checks

Turn them on under System. They look for updates every four hours and after pacman changes something, and notify once
when something new turns up. A check missed during sleep is made up for. They only check. Offline or on a metered
connection they wait.

```sh
systemctl --user list-timers fenriz-maintenance.timer    # when it runs next
journalctl --user -u fenriz-maintenance                  # what it did
```

## Bar

```ini
# fenriz-desktop.conf
plugin = maintenance, fenriz-maintenance --bar
```

[fenriz-bar](../bar/README.md) then shows pending updates, firmware or a needed restart, and nothing when all is well.

## Build

```sh
make -C maintenance          # debug (default)
make -C maintenance test
make -C maintenance install
```

Or from the fenriz root: `make maintenance`, `make run-maintenance`, `make install-maintenance`.

Arch only. Needs GTK 4, json-glib, libsoup 3, libalpm, Flatpak and fwupd. Optional: `git` and `base-devel` for AUR
updates, `pacman-contrib` and `sudo` for merging config files. After a pacman release with a new libalpm version it has
to be rebuilt.

| command | effect |
|---------|--------|
| `fenriz-maintenance` | open the window |
| `fenriz-maintenance --check` | check now and print what was found |
| `fenriz-maintenance --bar` | the fenriz-bar plugin |

Theme and terminal come from `fenriz-desktop.conf`, if there is one. The log is
`~/.local/state/fenriz/fenriz-maintenance.log`.
