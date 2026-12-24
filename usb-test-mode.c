/**
 * Copyright (c) 2026 JH989876525
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <libusb.h>
#include <unistd.h>
#include <stdbool.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>

#ifndef GIT_REVISION
#define GIT_REVISION "unknown"
#endif

#define CTL_TIMEOUT_MS      5000
#define USB_CLASS_HUB       0x09
#define USB3_BCD            0x0300

// Hub class requests / descriptors
#define HUB_DESC_USB2       0x29
#define HUB_DESC_USB3       0x2A
#define HUB_DESC_MIN_LEN    3       // up to and including bNbrPorts

// Port features
#define FEAT_PORT_LINK_STATE 0x05
#define FEAT_PORT_TEST       0x15
#define FEAT_BH_PORT_RESET   0x1C   // USB 3.0 warm reset
#define LINK_COMPLIANCE_MODE 0x0A

// USB 2.0 Test Modes
enum {
    TEST_J = 1,
    TEST_K,
    TEST_SE0_NAK,
    TEST_PACKET,
    TEST_FORCE_ENABLE,
};

typedef struct {
    libusb_device *dev;
    uint8_t bus;
    uint8_t addr;
    char path[32];                  // sysfs-style name, e.g. "usb1" or "1-2.3"
    int ports;                      // downstream port count from sysfs, -1 if unknown
    bool is_root;                   // root hub of a host controller
    int depth;                      // hubs between it and the host controller, 0 for a root hub
    struct libusb_device_descriptor desc;
} DeviceInfo;

static void print_usage(const char *bin_name) {
    printf("Usage: sudo %s [OPTIONS]\n\n", bin_name);
    printf("Options:\n");
    printf("  -l, --list           List USB hubs and exit (root not required)\n");
    printf("  -j, --json           With --list, print the hubs as JSON\n");
    printf("  -d, --device VID:PID Select the hub by vendor/product ID (hex, as in lsusb)\n");
    printf("  -s, --address BUS:ADDR\n");
    printf("                       Select the hub by bus number and device address (decimal)\n");
    printf("  -t, --path PATH      Select the hub by topology path (as in sysfs / lsusb -t),\n");
    printf("                       e.g. 1-2.3, or usb1 for a root hub; stable across reboots\n");
    printf("  -p, --port N         Port to put into test mode\n");
    printf("  -m, --mode N         USB 2.0 test mode (1:J, 2:K, 3:SE0, 4:Packet, 5:Force)\n");
    printf("                       Ignored for USB 3.0 hubs (always Compliance Mode)\n");
    printf("  -a, --auto[=USB]     Auto mode on the hubs of one USB version: 3 (default) puts USB 3.0\n");
    printf("                       hubs into Compliance Mode, 2 puts USB 2.0 hubs into test mode\n");
    printf("                       (Packet unless -m is given). Without -d/-s/-t, set every such hub\n");
    printf("                       of the system, deepest hubs first and root hubs last; with -d/-s/-t,\n");
    printf("                       set all ports of that hub only. Ports go from high to low.\n");
    printf("                       Hubs of the other version are left untouched\n");
    printf("  -r, --reset          USB 3.0 hubs only: warm-reset the port(s) instead, which should\n");
    printf("                       leave Compliance Mode without resetting the system\n");
    printf("  -n, --dry-run        Show the control transfers without sending them (no root needed)\n");
    printf("  -y, --yes            Do not ask for confirmation\n");
    printf("  -V, --version        Display the software version\n");
    printf("  -h, --help           Display this help menu\n\n");
    printf("Anything not given on the command line is asked interactively.\n\n");
    printf("Description:\n");
    printf("  1. Lists USB hubs sorted by Bus and Address.\n");
    printf("  2. Auto Mode sets the hubs of one USB version only: -a / -a 3 puts USB 3.0 hubs\n");
    printf("     into Compliance Mode, -a 2 puts USB 2.0 hubs into Packet Test Mode (or -m).\n");
    printf("     The two are not mixed: on an xHCI controller a USB 2.0 test mode powers off\n");
    printf("     and halts the whole controller, which undoes Compliance Mode.\n");
    printf("  3. Ports are initialized from High (N) to Low (1),\n");
    printf("     where N is the port count reported by the hub.\n");
    printf("  4. Auto Mode on the whole system starts at the end of the tree: a hub is set\n");
    printf("     only after every hub below it, so the root hubs come last.\n\n");
    printf("Examples:\n");
    printf("  sudo %s -l\n", bin_name);
    printf("  sudo %s -s 1:3 -p 2 -m 4 -y\n", bin_name);
    printf("  sudo %s -t 1-2.3 -p 2 -m 4 -y\n", bin_name);
    printf("  sudo %s -d 05e3:0610 -a -y\n", bin_name);
    printf("  sudo %s -a -y\n", bin_name);
    printf("  sudo %s -a 2 -m 4 -y\n", bin_name);
}

/* --- Utility Functions --- */

static bool is_usb3(const struct libusb_device_descriptor *desc) {
    return desc->bcdUSB >= USB3_BCD;
}

// Build the sysfs-style name of a device: "usbN" for a root hub, "N-p1.p2..." otherwise.
static void build_path(libusb_device *dev, char *out, size_t size) {
    uint8_t ports[8];
    int n = libusb_get_port_numbers(dev, ports, sizeof(ports));
    unsigned bus = libusb_get_bus_number(dev);

    if (n <= 0) {
        snprintf(out, size, n == 0 ? "usb%u" : "?", bus);
        return;
    }

    int len = snprintf(out, size, "%u-%u", bus, ports[0]);
    for (int i = 1; i < n && len > 0 && (size_t)len < size; i++)
        len += snprintf(out + len, size - len, ".%u", ports[i]);
}

// Read the downstream port count from sysfs (readable without root).
static int sysfs_port_count(const char *path) {
    char file[96];
    int n = -1;

    snprintf(file, sizeof(file), "/sys/bus/usb/devices/%s/maxchild", path);
    FILE *f = fopen(file, "r");
    if (!f)
        return -1;
    if (fscanf(f, "%d", &n) != 1 || n <= 0)
        n = -1;
    fclose(f);
    return n;
}

// Comparison function for qsort: Sort by Bus (Asc), then Address (Asc)
static int compare_devices(const void *a, const void *b) {
    const DeviceInfo *devA = a;
    const DeviceInfo *devB = b;

    if (devA->bus != devB->bus)
        return devA->bus - devB->bus;
    return devA->addr - devB->addr;
}

// Comparison function for qsort: deepest hubs first, so a hub always comes before the
// hub it hangs from and the root hubs are last. Ties: Bus (Asc), then Address (Asc).
static int compare_leaf_first(const void *a, const void *b) {
    const DeviceInfo *devA = a;
    const DeviceInfo *devB = b;

    if (devA->depth != devB->depth)
        return devB->depth - devA->depth;
    return compare_devices(a, b);
}

// Parse a whole string as an unsigned number (no sign, no trailing garbage).
static bool parse_ulong(const char *s, int base, unsigned long max,
                        char **end, unsigned long *out) {
    if (!isxdigit((unsigned char)*s))
        return false;
    unsigned long v = strtoul(s, end, base);
    if (*end == s || v > max)
        return false;
    *out = v;
    return true;
}

// Parse "A:B" with the given base. Both values must be <= max.
static bool parse_pair(const char *s, int base, unsigned long max,
                       unsigned long *a, unsigned long *b) {
    char *end;

    if (!parse_ulong(s, base, max, &end, a) || *end != ':')
        return false;
    s = end + 1;
    if (!parse_ulong(s, base, max, &end, b) || *end != '\0')
        return false;
    return true;
}

// Colored status output. Colors are used only when the stream is a terminal, TERM is not
// "dumb" and NO_COLOR is unset, so piped / scripted output stays plain.
static const struct { const char *text; const char *color; } color_tokens[] = {
    {"Error:", "1;31"}, {"Failed", "1;31"}, {"[FAIL]", "1;31"}, {"[OK]", "1;32"},
    {"Done.", "1;32"}, {"[DRY-RUN]", "36"}, {"DRY-RUN:", "36"}, {"Dry run done.", "36"},
    {"[SKIP]", "33"}, {"WARNING:", "1;33"}, {"Note:", "33"}, {"Aborted.", "33"},
};

static bool use_color(FILE *f) {
    const char *term = getenv("TERM"), *no_color = getenv("NO_COLOR");

    if ((no_color && *no_color) || (term && !strcmp(term, "dumb")))
        return false;
    return isatty(fileno(f));
}

// printf() to "f" that colors a status word (see color_tokens) at the start of a line.
static void say(FILE *f, const char *fmt, ...) {
    char buf[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (!use_color(f)) {
        fputs(buf, f);
        return;
    }
    for (const char *p = buf; *p;) {
        const char *q = p;

        while (*q == ' ')
            q++;
        fwrite(p, 1, (size_t)(q - p), f);
        p = q;
        for (size_t i = 0; i < sizeof(color_tokens) / sizeof(color_tokens[0]); i++) {
            size_t n = strlen(color_tokens[i].text);

            if (!strncmp(p, color_tokens[i].text, n)) {
                fprintf(f, "\033[%sm%s\033[0m", color_tokens[i].color, color_tokens[i].text);
                p += n;
                break;
            }
        }
        // Copy the rest of the line
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) + 1 : strlen(p);
        fwrite(p, 1, len, f);
        p += len;
    }
}

// Parse a command line integer argument within [min, max].
static bool parse_int_arg(const char *s, const char *what, int min, int max, int *out) {
    char *end;
    unsigned long v;

    if (!parse_ulong(s, 10, (unsigned long)max, &end, &v) || *end != '\0' || (int)v < min) {
        say(stderr, "Error: invalid %s '%s' (expected %d-%d).\n", what, s, min, max);
        return false;
    }
    *out = (int)v;
    return true;
}

// Read an integer from stdin. Returns false on invalid input or out of range.
static bool read_int(const char *what, int min, int max, int *out) {
    int v;

    if (scanf("%d", &v) != 1) {
        say(stderr, "Error: Invalid input. Please enter a number.\n");
        return false;
    }
    if (v < min || v > max) {
        say(stderr, "Error: %s must be between %d and %d.\n", what, min, max);
        return false;
    }
    *out = v;
    return true;
}

static void print_hub_table(const DeviceInfo *hubs, int nhubs) {
    printf("\n%-4s %-10s %-10s %-15s %-10s %-6s %-6s %s\n",
           "ID", "Bus", "Address", "VID:PID", "Protocol", "Ports", "Type", "Path");
    printf("-----------------------------------------------------------------------------\n");
    for (int i = 0; i < nhubs; i++) {
        char ports[16] = "?";

        if (hubs[i].ports > 0)
            snprintf(ports, sizeof(ports), "%d", hubs[i].ports);
        printf("[%2d] Bus %03u    Addr %03u    %04x:%04x       USB %d.0    %-6s %-6s %s\n",
               i, hubs[i].bus, hubs[i].addr,
               hubs[i].desc.idVendor, hubs[i].desc.idProduct,
               is_usb3(&hubs[i].desc) ? 3 : 2, ports,
               hubs[i].is_root ? "root" : "hub", hubs[i].path);
    }
}

// Print the hubs as a JSON array (all values are numbers or plain ASCII strings).
static void print_hub_json(const DeviceInfo *hubs, int nhubs) {
    printf("[");
    for (int i = 0; i < nhubs; i++) {
        printf("%s\n  {\"bus\": %u, \"address\": %u, \"vid\": \"%04x\", \"pid\": \"%04x\", "
               "\"usb\": %d, \"ports\": %d, \"root\": %s, \"path\": \"%s\"}",
               i ? "," : "", hubs[i].bus, hubs[i].addr,
               hubs[i].desc.idVendor, hubs[i].desc.idProduct,
               is_usb3(&hubs[i].desc) ? 3 : 2, hubs[i].ports,
               hubs[i].is_root ? "true" : "false", hubs[i].path);
    }
    printf("%s]\n", nhubs ? "\n" : "");
}

// Find a hub by topology path. Returns the index, or -1 (message printed).
static int find_hub_by_path(const DeviceInfo *hubs, int nhubs, const char *path) {
    for (int i = 0; i < nhubs; i++) {
        if (strcmp(hubs[i].path, path) == 0)
            return i;
    }
    say(stderr, "Error: no USB hub at path '%s'. Use --list to see available hubs.\n", path);
    return -1;
}

// Find a hub by VID:PID or bus:address. Returns the index, or -1 (message printed).
static int find_hub(const DeviceInfo *hubs, int nhubs, bool by_vidpid,
                    unsigned long a, unsigned long b) {
    int found = -1, matches = 0;

    for (int i = 0; i < nhubs; i++) {
        bool hit = by_vidpid ? (hubs[i].desc.idVendor == a && hubs[i].desc.idProduct == b)
                             : (hubs[i].bus == a && hubs[i].addr == b);
        if (hit) {
            if (found < 0)
                found = i;
            matches++;
        }
    }

    if (matches == 0) {
        if (by_vidpid)
            say(stderr, "Error: no USB hub matches VID:PID %04lx:%04lx. "
                            "Use --list to see available hubs.\n", a, b);
        else
            say(stderr, "Error: no USB hub matches bus %lu address %lu. "
                            "Use --list to see available hubs.\n", a, b);
        return -1;
    }
    if (matches > 1) {
        say(stderr, "Error: %d hubs match VID:PID %04lx:%04lx. Use --address BUS:ADDR instead.\n",
                matches, a, b);
        return -1;
    }
    return found;
}

// Return the port of "hub" that "dev" hangs below (directly or through other hubs),
// or 0 if "dev" is not below "hub".
static int port_below_hub(libusb_device *dev, const libusb_device *hub) {
    for (libusb_device *p = libusb_get_parent(dev); p; dev = p, p = libusb_get_parent(dev)) {
        if (p == hub)
            return libusb_get_port_number(dev);
    }
    return 0;
}

// Warn that the test may disconnect devices below the hub (all of them, or only
// those below "port" when it is not 0) and ask to continue. A NULL hub means the whole
// system in auto mode: every device that hangs from a hub of USB version "usb" (2 or 3).
static bool confirm_disruption(libusb_device **list, ssize_t cnt, const DeviceInfo *hub,
                               int port, int usb, bool assume_yes) {
    int children = 0;

    for (ssize_t i = 0; i < cnt; i++) {
        int via;

        if (hub) {
            via = port_below_hub(list[i], hub->dev);
            if (via == 0 || (port && via != port))
                continue;
        } else {
            libusb_device *parent = libusb_get_parent(list[i]);
            struct libusb_device_descriptor pd;

            if (!parent || libusb_get_device_descriptor(parent, &pd) != 0 ||
                (is_usb3(&pd) ? 3 : 2) != usb)
                continue;
            via = libusb_get_port_number(list[i]);
        }

        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if (children == 0)
            say(stdout, "\nWARNING: entering test mode may disconnect the devices below %s\n"
                   "(keyboard, mouse, network adapter, storage...):\n",
                   port ? "this port" : hub ? "this hub" : usb == 3 ? "any USB 3.0 hub" : "any USB 2.0 hub");
        printf("  - Bus %03u Addr %03u  %04x:%04x  (hub port %d)\n", libusb_get_bus_number(list[i]),
               libusb_get_device_address(list[i]), d.idVendor, d.idProduct, via);
        children++;
    }
    if (children == 0)
        say(stdout, "\nNote: the hub can only leave test mode by resetting the system.\n");

    // Never block scripts: only ask when a person is at the terminal.
    if (assume_yes || !isatty(STDIN_FILENO))
        return true;

    char c = 0;
    printf("Continue? [y/N]: ");
    fflush(stdout);
    if (scanf(" %c", &c) != 1 || (c != 'y' && c != 'Y')) {
        say(stdout, "Aborted.\n");
        return false;
    }
    return true;
}

// Host controller behind a bus, as the sysfs path of the parent of its root hub
// ("usb1" and "usb2" of one xHCI controller share the same parent).
static bool controller_of_bus(int bus, char *out, size_t size) {
    char link[48], real[PATH_MAX];

    snprintf(link, sizeof(link), "/sys/bus/usb/devices/usb%d", bus);
    if (!realpath(link, real))
        return false;
    char *slash = strrchr(real, '/');
    if (!slash)
        return false;
    *slash = '\0';
    snprintf(out, size, "%s", real);
    return true;
}

// Bus number of a USB 3.0 root hub on the same host controller as "bus", or 0 if none.
static int usb3_bus_sharing_controller(const DeviceInfo *hubs, int nhubs, int bus) {
    char mine[PATH_MAX], other[PATH_MAX];

    if (!controller_of_bus(bus, mine, sizeof(mine)))
        return 0;
    for (int i = 0; i < nhubs; i++) {
        if (hubs[i].is_root && is_usb3(&hubs[i].desc) && hubs[i].bus != bus &&
            controller_of_bus(hubs[i].bus, other, sizeof(other)) && strcmp(mine, other) == 0)
            return hubs[i].bus;
    }
    return 0;
}

// A USB 2.0 test mode on a root hub halts the whole host controller, which also drives
// the USB 3.0 root hub next to it: Compliance Mode set there earlier is lost and its hubs
// stop answering until the system is reset. Warn before that happens. "sel" is the one hub
// to be set, or NULL for the whole system (every USB 2.0 root hub). Returns the number
// of USB 2.0 root hubs affected; the caller's confirmation prompt follows.
static int warn_shared_controller(const DeviceInfo *hubs, int nhubs, const DeviceInfo *sel) {
    int shared = 0;

    for (int i = 0; i < nhubs; i++) {
        if (!hubs[i].is_root || is_usb3(&hubs[i].desc) || (sel && sel != &hubs[i]))
            continue;
        int bus3 = usb3_bus_sharing_controller(hubs, nhubs, hubs[i].bus);
        if (!bus3)
            continue;
        if (shared++ == 0)
            say(stdout, "\nWARNING: a USB 2.0 test mode on a root hub halts its whole host controller.\n");
        printf("  - %s (Bus %03u) shares its controller with USB 3.0 Bus %03u: Compliance Mode set\n"
               "    there is lost and that bus stops responding until the system is reset.\n",
               hubs[i].path, hubs[i].bus, (unsigned)bus3);
    }
    if (shared)
        printf("  Test USB 3.0 and USB 2.0 in separate runs, resetting the system in between.\n");
    return shared;
}

// Query the number of downstream ports from the hub descriptor.
// Returns the port count (>0), or a negative libusb error / -1 on bad data.
static int get_hub_port_count(libusb_device_handle *handle, bool usb3) {
    uint8_t buf[16];
    uint8_t type = usb3 ? HUB_DESC_USB3 : HUB_DESC_USB2;

    // bmRequestType: device-to-host | class | device
    int ret = libusb_control_transfer(handle, 0xA0, LIBUSB_REQUEST_GET_DESCRIPTOR,
                                      (uint16_t)(type << 8), 0, buf, sizeof(buf),
                                      CTL_TIMEOUT_MS);
    if (ret < 0)
        return ret;
    if (ret < HUB_DESC_MIN_LEN || buf[1] != type || buf[2] == 0)
        return -1;
    return buf[2];
}

// Send SetPortFeature(wValue) to a port; "selector" goes in the high byte of wIndex
// (test mode / link state, 0 if unused). "what" is printed after the port number.
// skip_busy: a STALL on a Compliance Mode request is reported as [SKIP], not a failure.
// xHCI refuses Compliance Mode on a root hub port that has a device connected.
static int set_port_feature(libusb_device_handle *handle, int port, uint16_t wValue,
                            int selector, const char *what, bool dry_run, bool skip_busy) {
    // Standard Hub/Port request constants
    uint8_t bmRequestType = 0x23;
    uint8_t bRequest = LIBUSB_REQUEST_SET_FEATURE;
    uint16_t wIndex = (uint16_t)((selector << 8) | port);

    if (dry_run) {
        say(stdout, "  [DRY-RUN] Port %d: SET_FEATURE bmRequestType=0x%02X bRequest=0x%02X "
               "wValue=0x%04X wIndex=0x%04X\n", port, bmRequestType, bRequest, wValue, wIndex);
        return 0;
    }

    int ret = libusb_control_transfer(handle, bmRequestType, bRequest, wValue, wIndex,
                                      NULL, 0, CTL_TIMEOUT_MS);

    if (ret >= 0) {
        say(stdout, "  [OK] Port %d %s\n", port, what);
    } else if (skip_busy && ret == LIBUSB_ERROR_PIPE && wValue == FEAT_PORT_LINK_STATE) {
        say(stdout, "  [SKIP] Port %d: the host controller refuses Compliance Mode while a device "
               "is connected\n", port);
        return 0;
    } else {
        say(stderr, "  [FAIL] Port %d, Error: %s\n", port, libusb_strerror(ret));
    }
    return ret;
}

// Text printed after "Port N" when a request succeeded.
static void describe_request(char *what, size_t size, bool reset, int test_mode) {
    if (reset)
        snprintf(what, size, "warm reset requested");
    else
        snprintf(what, size, "entered test mode 0x%02X", test_mode);
}

// Auto mode on the whole system: every hub of USB version "usb" (2 or 3), deepest first,
// root hubs last. USB 3.0: Compliance Mode (or warm reset); USB 2.0: opt_mode or Packet.
// Hubs of the other version are left untouched.
// A hub that fails is reported and skipped; returns the number of failures, -1 if there
// is no hub of that version at all.
static int run_system(DeviceInfo *hubs, int nhubs, int usb, bool reset, int opt_mode,
                      bool dry_run) {
    bool usb3 = usb == 3;
    int failures = 0, nsel = 0;

    for (int i = 0; i < nhubs; i++)
        nsel += is_usb3(&hubs[i].desc) == usb3;
    if (nsel == 0) {
        say(stderr, "Error: no USB %d.0 hub found.\n", usb);
        return -1;
    }

    qsort(hubs, nhubs, sizeof(DeviceInfo), compare_leaf_first);
    printf("Auto-mode: %s %d USB %d.0 hub(s), deepest first, root hubs last.\n",
           reset ? "resetting" : "setting", nsel, usb);

    for (int i = 0; i < nhubs; i++) {
        const DeviceInfo *hub = &hubs[i];
        libusb_device_handle *handle = NULL;
        char what[48];
        uint16_t wValue;
        int test_mode = 0, nports, err;

        if (is_usb3(&hub->desc) != usb3)
            continue;

        printf("\nHub %s (Bus %03u Addr %03u %04x:%04x, USB %d.0)\n", hub->path, hub->bus,
               hub->addr, hub->desc.idVendor, hub->desc.idProduct, usb);

        if (reset) {
            wValue = FEAT_BH_PORT_RESET;
        } else if (usb3) {
            wValue = FEAT_PORT_LINK_STATE;
            test_mode = LINK_COMPLIANCE_MODE;
        } else {
            wValue = FEAT_PORT_TEST;
            test_mode = opt_mode ? opt_mode : TEST_PACKET;
        }

        if (dry_run) {
            nports = hub->ports;
            if (nports < 0) {
                say(stderr, "  [FAIL] cannot read the port count of %s from sysfs.\n", hub->path);
                failures++;
                continue;
            }
        } else {
            err = libusb_open(hub->dev, &handle);
            if (err != 0) {
                say(stderr, "  [FAIL] cannot open %s: %s\n", hub->path, libusb_strerror(err));
                failures++;
                continue;
            }
            nports = get_hub_port_count(handle, usb3);
            if (nports < 0) {
                say(stderr, "  [FAIL] cannot read the hub descriptor of %s: %s\n", hub->path,
                        nports == -1 ? "invalid descriptor" : libusb_strerror(nports));
                libusb_close(handle);
                failures++;
                continue;
            }
        }

        describe_request(what, sizeof(what), reset, test_mode);
        for (int p = nports; p >= 1; p--) {
            if (set_port_feature(handle, p, wValue, test_mode, what, dry_run, hub->is_root) < 0)
                failures++;
        }
        if (handle)
            libusb_close(handle);
    }
    return failures;
}

/* --- Core Logic --- */

int main(int argc, char **argv) {
    libusb_context *ctx = NULL;
    libusb_device **dev_list = NULL;
    libusb_device_handle *handle = NULL;
    DeviceInfo *hubs = NULL;
    int rc = EXIT_FAILURE;
    int opt;

    // Options
    bool auto_mode = false, list_only = false, assume_yes = false, json = false, dry_run = false, reset = false;
    bool by_vidpid = false, by_addr = false;
    int auto_usb = 3;                    // USB version auto mode works on
    const char *by_path = NULL;
    unsigned long sel_a = 0, sel_b = 0;
    int opt_port = 0, opt_mode = 0;      // 0 = not given

    static const struct option long_options[] = {
        {"auto",    optional_argument, 0, 'a'},
        {"list",    no_argument,       0, 'l'},
        {"json",    no_argument,       0, 'j'},
        {"device",  required_argument, 0, 'd'},
        {"address", required_argument, 0, 's'},
        {"path",    required_argument, 0, 't'},
        {"port",    required_argument, 0, 'p'},
        {"mode",    required_argument, 0, 'm'},
        {"reset",   no_argument,       0, 'r'},
        {"dry-run", no_argument,       0, 'n'},
        {"yes",     no_argument,       0, 'y'},
        {"version", no_argument,       0, 'V'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    while ((opt = getopt_long(argc, argv, "a::ljd:s:t:p:m:rnyVh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'a':
                auto_mode = true;
                // getopt only sees an optional argument written as -a2 / --auto=2;
                // also take "-a 2" / "--auto 3" when the next word is a USB version.
                if (!optarg && optind < argc &&
                    (strcmp(argv[optind], "2") == 0 || strcmp(argv[optind], "3") == 0))
                    optarg = argv[optind++];
                if (optarg && !parse_int_arg(optarg, "USB version for --auto", 2, 3, &auto_usb))
                    return EXIT_FAILURE;
                break;
            case 'l': list_only = true; break;
            case 'j': json = true; break;
            case 'r': reset = true; break;
            case 'n': dry_run = true; break;
            case 'y': assume_yes = true; break;
            case 'd':
                if (!parse_pair(optarg, 16, 0xFFFF, &sel_a, &sel_b)) {
                    say(stderr, "Error: invalid VID:PID '%s' (expected hex, e.g. 05e3:0610).\n", optarg);
                    return EXIT_FAILURE;
                }
                by_vidpid = true;
                break;
            case 's':
                if (!parse_pair(optarg, 10, 255, &sel_a, &sel_b)) {
                    say(stderr, "Error: invalid BUS:ADDR '%s' (expected decimal, e.g. 1:3).\n", optarg);
                    return EXIT_FAILURE;
                }
                by_addr = true;
                break;
            case 't': by_path = optarg; break;
            case 'p':
                if (!parse_int_arg(optarg, "port", 1, 255, &opt_port))
                    return EXIT_FAILURE;
                break;
            case 'm':
                if (!parse_int_arg(optarg, "mode", TEST_J, TEST_FORCE_ENABLE, &opt_mode))
                    return EXIT_FAILURE;
                break;
            case 'V': printf("usb-test-mode %s\n", GIT_REVISION); return EXIT_SUCCESS;
            case 'h': print_usage(argv[0]); return EXIT_SUCCESS;
            default:  print_usage(argv[0]); return EXIT_FAILURE;
        }
    }

    if (optind < argc) {
        say(stderr, "Error: unexpected argument '%s' (--auto takes 2 or 3).\n", argv[optind]);
        return EXIT_FAILURE;
    }
    if ((by_vidpid + by_addr + (by_path != NULL)) > 1) {
        say(stderr, "Error: --device, --address and --path cannot be used together.\n");
        return EXIT_FAILURE;
    }
    if (json && !list_only) {
        say(stderr, "Error: --json can only be used together with --list.\n");
        return EXIT_FAILURE;
    }
    if (reset && opt_mode) {
        say(stderr, "Error: --reset and --mode cannot be used together.\n");
        return EXIT_FAILURE;
    }
    if (auto_mode && opt_port) {
        say(stderr, "Error: --auto and --port cannot be used together.\n");
        return EXIT_FAILURE;
    }
    if (auto_mode && auto_usb == 3 && opt_mode) {
        say(stderr, "Error: --auto=3 sets USB 3.0 hubs (Compliance Mode only); "
                        "use --auto=2 with --mode.\n");
        return EXIT_FAILURE;
    }
    if (auto_mode && auto_usb == 2 && reset) {
        say(stderr, "Error: --reset is only supported on USB 3.0 hubs; it cannot be used with --auto=2.\n");
        return EXIT_FAILURE;
    }

    // Listing only reads descriptors, so it works without root.
    if (!list_only && !dry_run && geteuid() != 0) {
        say(stderr, "Error: Root privileges required. Please use sudo.\n");
        return EXIT_FAILURE;
    }

    int err = libusb_init(&ctx);
    if (err < 0) {
        say(stderr, "Error: libusb_init failed: %s\n", libusb_strerror(err));
        return EXIT_FAILURE;
    }

    ssize_t cnt = libusb_get_device_list(ctx, &dev_list);
    if (cnt < 0) {
        say(stderr, "Error: cannot list USB devices: %s\n", libusb_strerror((int)cnt));
        goto out;
    }

    // Collect hubs only: test mode is a hub/port feature
    hubs = calloc(cnt > 0 ? cnt : 1, sizeof(DeviceInfo));
    if (!hubs) {
        say(stderr, "Error: out of memory.\n");
        goto out;
    }

    int nhubs = 0;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor desc;

        if (libusb_get_device_descriptor(dev_list[i], &desc) != 0)
            continue;
        if (desc.bDeviceClass != USB_CLASS_HUB)
            continue;

        hubs[nhubs].dev = dev_list[i];
        hubs[nhubs].bus = libusb_get_bus_number(dev_list[i]);
        hubs[nhubs].addr = libusb_get_device_address(dev_list[i]);
        hubs[nhubs].desc = desc;
        build_path(dev_list[i], hubs[nhubs].path, sizeof(hubs[nhubs].path));
        hubs[nhubs].ports = sysfs_port_count(hubs[nhubs].path);
        hubs[nhubs].is_root = libusb_get_parent(dev_list[i]) == NULL;
        uint8_t nums[8];
        int depth = libusb_get_port_numbers(dev_list[i], nums, sizeof(nums));
        hubs[nhubs].depth = depth > 0 ? depth : 0;
        nhubs++;
    }

    if (nhubs == 0) {
        if (json)
            printf("[]\n");
        else
            printf("No USB hubs found.\n");
        rc = list_only ? EXIT_SUCCESS : EXIT_FAILURE;
        goto out;
    }

    // List hubs by sequence of bus and address
    qsort(hubs, nhubs, sizeof(DeviceInfo), compare_devices);

    if (list_only) {
        if (json)
            print_hub_json(hubs, nhubs);
        else
            print_hub_table(hubs, nhubs);
        rc = EXIT_SUCCESS;
        goto out;
    }

    // Auto mode without a hub selector: the whole system, from the end of the tree
    if (auto_mode && !by_vidpid && !by_addr && !by_path) {
        if (dry_run)
            say(stdout, "DRY-RUN: no control transfer will be sent.\n");
        if (auto_usb == 2 && !reset)
            warn_shared_controller(hubs, nhubs, NULL);
        if (!confirm_disruption(dev_list, cnt, NULL, 0, auto_usb, assume_yes || dry_run))
            goto out;

        int failures = run_system(hubs, nhubs, auto_usb, reset, opt_mode, dry_run);

        if (failures < 0)
            goto out;
        if (failures > 0) {
            say(stderr, "\nFailed: %d hub(s).\n", failures);
            goto out;
        }
        if (dry_run)
            say(stdout, "\nDry run done. Nothing was sent to any hub.\n");
        else if (reset)
            say(stdout, "\nDone. The ports were warm-reset; check that the hubs left Compliance Mode.\n");
        else
            say(stdout, "\nDone. Please reset the system to exit test mode.\n");
        rc = EXIT_SUCCESS;
        goto out;
    }

    // Select the hub: from the command line, or interactively
    int selection;
    if (by_vidpid || by_addr || by_path) {
        selection = by_path ? find_hub_by_path(hubs, nhubs, by_path)
                            : find_hub(hubs, nhubs, by_vidpid, sel_a, sel_b);
        if (selection < 0)
            goto out;
    } else {
        print_hub_table(hubs, nhubs);
        printf("\nSelect hub ID (0-%d): ", nhubs - 1);
        if (!read_int("Hub ID", 0, nhubs - 1, &selection))
            goto out;
    }
    printf("Selected hub: Bus %03u Addr %03u %04x:%04x (%s)\n", hubs[selection].bus,
           hubs[selection].addr, hubs[selection].desc.idVendor,
           hubs[selection].desc.idProduct, hubs[selection].path);

    bool usb3 = is_usb3(&hubs[selection].desc);
    int nports;

    if (auto_mode && (usb3 ? 3 : 2) != auto_usb) {
        say(stderr, "Error: this is a USB %d.0 hub; auto mode is set to USB %d.0 (use -a %d).\n",
                usb3 ? 3 : 2, auto_usb, usb3 ? 3 : 2);
        goto out;
    }

    if (dry_run) {
        // Nothing is sent, so the hub is not opened: use the port count from sysfs.
        nports = hubs[selection].ports;
        if (nports < 0) {
            say(stderr, "Error: cannot read the port count of this hub from sysfs.\n");
            goto out;
        }
        say(stdout, "DRY-RUN: no control transfer will be sent.\n");
    } else {
        err = libusb_open(hubs[selection].dev, &handle);
        if (err != 0) {
            say(stderr, "Failed to open device: %s\n", libusb_strerror(err));
            goto out;
        }

        nports = get_hub_port_count(handle, usb3);
        if (nports < 0) {
            say(stderr, "Failed to read hub descriptor: %s\n",
                    nports == -1 ? "invalid descriptor" : libusb_strerror(nports));
            goto out;
        }
    }
    printf("Hub reports %d port(s).\n", nports);

    if (opt_port > nports) {
        say(stderr, "Error: port %d is out of range (1-%d).\n", opt_port, nports);
        goto out;
    }

    int test_mode = 0;
    uint16_t wValue;

    // Determine Protocol and Mode
    if (reset) {
        if (!usb3) {
            say(stderr, "Error: --reset is only supported on USB 3.0 hubs. "
                            "A USB 2.0 hub leaves test mode only by a power cycle.\n");
            goto out;
        }
        wValue = FEAT_BH_PORT_RESET;
    } else if (usb3) {
        if (opt_mode)
            say(stderr, "Note: --mode is ignored for USB 3.0 hubs (Compliance Mode is used).\n");
        test_mode = LINK_COMPLIANCE_MODE;
        wValue = FEAT_PORT_LINK_STATE;
    } else {
        wValue = FEAT_PORT_TEST;
        if (opt_mode) {
            test_mode = opt_mode;
        } else if (auto_mode) {
            test_mode = TEST_PACKET;
        } else {
            printf("Select USB 2.0 Mode (1:J, 2:K, 3:SE0, 4:Packet, 5:Force): ");
            if (!read_int("Mode", TEST_J, TEST_FORCE_ENABLE, &test_mode))
                goto out;
        }
    }

    int target_port = opt_port;
    if (!auto_mode && !target_port) {
        printf("Enter Port (1-%d): ", nports);
        if (!read_int("Port", 1, nports, &target_port))
            goto out;
    }

    if (!usb3)
        warn_shared_controller(hubs, nhubs, &hubs[selection]);
    if (!confirm_disruption(dev_list, cnt, &hubs[selection], target_port, auto_usb,
                           assume_yes || dry_run))
        goto out;

    int failures = 0;
    char what[48];

    describe_request(what, sizeof(what), reset, test_mode);

    if (auto_mode) {
        printf("Auto-mode: %s ports %d down to 1...\n", reset ? "Resetting" : "Setting", nports);
        for (int p = nports; p >= 1; p--) {
            if (set_port_feature(handle, p, wValue, test_mode, what, dry_run,
                                 hubs[selection].is_root) < 0)
                failures++;
        }
    } else {
        if (set_port_feature(handle, target_port, wValue, test_mode, what, dry_run, false) < 0)
            failures++;
    }

    if (failures > 0) {
        say(stderr, "\nFailed: %d port(s).\n", failures);
        goto out;
    }

    if (dry_run)
        say(stdout, "\nDry run done. Nothing was sent to the hub.\n");
    else if (reset)
        say(stdout, "\nDone. The ports were warm-reset; check that the hub left Compliance Mode.\n");
    else
        say(stdout, "\nDone. Please reset the system to exit test mode.\n");
    rc = EXIT_SUCCESS;

out:
    if (handle) libusb_close(handle);
    free(hubs);
    if (dev_list) libusb_free_device_list(dev_list, 1);
    libusb_exit(ctx);
    return rc;
}
