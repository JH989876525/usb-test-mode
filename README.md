<!--
 Copyright (c) 2026 JH989876525
 
 This software is released under the MIT License.
 https://opensource.org/licenses/MIT
-->

- [Overview](#overview)
- [Requirement](#requirement)
- [Build](#build)
- [Run](#run)
- [FAQ](#faq)

# Overview
A simple tool for USB2.0 & USB3.0 compliance test under linux OS.

# Requirement
- [libusb](https://libusb.info/)

# Build
```bash
make 
```

# Run
Reset the power of system between each test.
1. Using `lsusb` to check the USB topology of the system.
    ```bash
    lsusb -t
    ```
2. Run `usb-test-mode`.
    ```bash
    sudo ./usb-test-mode
    ```
3. Select the USB device number according to bus ID & device ID from `lsusb`.
   ```bash
   Bus 001 Device 002: ID 05e3:0610 Genesys Logic, Inc. Hub
   ```
4. Select the test mode if device is USB2.0.
5. Select which port to enter the test mode. The number of port can follow the datasheet of the USB device.
6. Done, now user can check the wavefrom for the compliance test. 

- `Auto mode` : Set every hub of one USB version. `-a` (same as `-a 3`) puts the USB 3.0 hubs into Compliance Mode; `-a 2` puts the USB 2.0 hubs into test mode (Packet unless `-m` is given). Hubs of the other version are left untouched.
  The two versions are not mixed in one run: on an xHCI controller the kernel powers off and halts the whole controller before it sets a USB 2.0 test mode, which would undo Compliance Mode on the USB 3.0 ports.
  The tree is walked from the end: a hub is set only after all hubs below it, so the root hubs are the last ones. Ports go from the highest to 1.
    ```bash
    sudo ./usb-test-mode -a
    ```
  With `-d`, `-s` or `-t` only that hub is set.

## Options
Anything not given on the command line is asked interactively, so the tool can also be used in scripts.

| Option | Description |
| --- | --- |
| `-l`, `--list` | List USB hubs and exit (root is not required). |
| `-j`, `--json` | With `--list`, print the hubs as a JSON array (bus, address, vid, pid, usb, ports, root, path). |
| `-d`, `--device VID:PID` | Select the hub by vendor/product ID (hex, same as `lsusb`). Fails if more than one hub matches. |
| `-s`, `--address BUS:ADDR` | Select the hub by bus number and device address (decimal, same as `lsusb -s`). |
| `-p`, `--port N` | Port to put into test mode. |
| `-m`, `--mode N` | USB 2.0 test mode: `1`=J, `2`=K, `3`=SE0 NAK, `4`=Packet, `5`=Force Enable. Ignored for USB 3.0 hubs. |
| `-t`, `--path PATH` | Select the hub by topology path (as in sysfs and `lsusb -t`), e.g. `1-2.3`, or `usb1` for a root hub. Unlike `BUS:ADDR` it does not change across reboots. |
| `-a`, `--auto[=USB]` | Auto mode on the hubs of one USB version: `3` (default, Compliance Mode) or `2` (test mode, Packet unless `-m` is given); written `-a 2`, `-a2` or `--auto=2`. Without `-d`/`-s`/`-t`: set every hub of that version, deepest hubs first and root hubs last; the other version is skipped. With one of them: set all ports of that hub only, from the highest to 1 (error if the hub is of the other version). Cannot be combined with `-p`; `-m` needs `-a 2`, `-r` needs `-a 3`. |
| `-r`, `--reset` | USB 3.0 hubs only: warm-reset the port (or all ports with `-a`; USB 2.0 hubs are skipped when `-a` covers the whole system) instead of entering test mode. This should leave Compliance Mode without resetting the system; USB 2.0 test mode can only be left by a power cycle. |
| `-n`, `--dry-run` | Print the control transfers (`bmRequestType`, `wValue`, `wIndex`) without sending them. Root is not required. |
| `-y`, `--yes` | Skip the confirmation prompt. |
| `-V`, `--version` | Print the software version and exit. |

Status words (`[OK]`, `[FAIL]`, `WARNING:`, `Error:`, ...) are colored when the output is a terminal. Piped output stays plain; set `NO_COLOR` to turn colors off.

Examples:
```bash
./usb-test-mode -l                         # list hubs
sudo ./usb-test-mode -s 1:3 -p 2 -m 4 -y   # Packet test on port 2 of Bus 1 Addr 3
sudo ./usb-test-mode -t 1-2.3 -p 2 -m 4 -y # same, selected by topology path
sudo ./usb-test-mode -d 05e3:0610 -a -y    # all ports of the hub 05e3:0610
sudo ./usb-test-mode -a -y                 # every USB 3.0 hub of the system, root hubs last
sudo ./usb-test-mode -a 2 -m 4 -y          # every USB 2.0 hub of the system, Packet test
```

Before applying the test, the tool lists the devices below the selected hub (including those behind other hubs), or only those below the chosen port.
Entering test mode may disconnect them (keyboard, network adapter, ...), and the hub only leaves test mode after a system reset.
The confirmation prompt is shown only when running in a terminal; use `-y` to skip it.

# FAQ
- Which test case should I use.  
    Generally suggest using `Packet`.

- USB 3.0 Compliance Mode does not stay, or the port is reset right away.  
    The kernel hub driver may warm-reset a port that reports Compliance Mode. For a root hub port of an xHCI controller, try the debugfs interface instead (root, debugfs mounted):
    ```bash
    ls /sys/kernel/debug/usb/xhci/*/ports/
    echo compliance | sudo tee /sys/kernel/debug/usb/xhci/<controller>/ports/port<NN>/portsc
    ```
    `<NN>` is the xHCI port index, which is not always the port number shown by `lsusb`; check the `portsc` content of each port first.

- What if the function not working under linux OS.  
    Using `usb test` at u-boot, for example `usb test 1 1 P`
