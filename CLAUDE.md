# usb-test-mode

CLI tool (C, libusb-1.0) that puts USB 2.0 / USB 3.0 hub ports into compliance test mode.
Single source file: `usb-test-mode.c`. Man page: `usb-test-mode.1`. Yocto recipe: `usb-test-mode_git.bb`.

## Build

```bash
make                                 # build ./usb-test-mode
CFLAGS="-O2 -Werror" make            # what CI runs; the build must stay warning-free
make install DESTDIR=<dir>           # binary to $(BINDIR), man page to $(MANDIR)/man1
```

The Makefile appends to `CFLAGS`/`CPPFLAGS`/`LDFLAGS` (so Yocto's values survive) and gets libusb flags from
`pkg-config`. There are no unit tests by design; do not add a test target or split the code into more files.

## Testing safely on a dev machine

Entering test mode can disconnect the keyboard, mouse or network adapter, and a USB 2.0 hub only leaves
test mode after a power cycle. Never run the tool without `-n/--dry-run` or `-l/--list` on the host unless the
user explicitly asks. `-n` and `-l` need no root.

```bash
./usb-test-mode -l                      # list hubs (also -j for JSON)
./usb-test-mode -n -t 1-3 -p 2 -m 4     # print the control transfers, send nothing
```

## Code notes

- Only hub-class devices are listed; USB 3.0 is detected from `bcdUSB >= 0x0300`.
- Port count comes from the hub descriptor (`get_hub_port_count`); `--dry-run` and `--list` use sysfs `maxchild` instead.
- Hub paths follow sysfs naming (`usb1` for a root hub, `1-2.3` otherwise) and are built in `build_path`.
- Requests: USB 2.0 test mode is SetPortFeature `PORT_TEST` with the mode in the high byte of `wIndex`; USB 3.0 uses
  `PORT_LINK_STATE` with Compliance Mode (0x0A); `--reset` sends `BH_PORT_RESET` (USB 3.0 only, untested on hardware).
- Error paths in `main` go through the single `out:` label, which frees everything.
- stdout is meant to stay script-friendly (no banner; version only via `-V`).

## Conventions

- Commit messages follow the history: one line, `type: summary` (`feat`, `fix`, `chore`, `docs`, `ci`).
- Do not push to GitHub unless the user asks.
- `README.md` uses CRLF line endings; keep them when editing (do not let a tool normalise them).
- New options must be documented in three places: `print_usage`, the README options table and `usb-test-mode.1`.
- `usb-test-mode.1` is a hand-written source file, not a build artifact; it is tracked and must not be git-ignored.
- Copyright header: `Copyright (c) 2026 JH989876525` (MIT).

## Yocto

`usb-test-mode_git.bb` fetches `main` over https with `SRCREV = "${AUTOREV}"` (a pinned hash is left commented out)
and passes `GIT_REVISION` read from the fetched checkout. `LIC_FILES_CHKSUM` must be updated if `LICENSE` changes.
