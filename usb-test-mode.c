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
    char ctrl[PATH_MAX];            // sysfs directory of the host controller (root hubs only), "" if unknown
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
    printf("  -a, --auto           Auto mode: without -d/-s/-t, put every hub of the system into\n");
    printf("                       test mode, deepest hubs first and root hubs last; with -d/-s/-t,\n");
    printf("                       set all ports of that hub only. Ports go from high to low\n");
    printf("  -r, --reset          USB 3.0 hubs only: warm-reset the port(s) instead, which should\n");
    printf("                       leave Compliance Mode without resetting the system\n");
    printf("  -n, --dry-run        Show the control transfers without sending them (no root needed)\n");
    printf("  -y, --yes            Do not ask for confirmation\n");
    printf("  -V, --version        Display the software version\n");
    printf("  -h, --help           Display this help menu\n\n");
    printf("Anything not given on the command line is asked interactively.\n\n");
    printf("Description:\n");
    printf("  1. Lists USB hubs sorted by Bus and Address.\n");
    printf("  2. In Auto Mode, USB 3.0 hubs enter Compliance Mode,\n");
    printf("     and USB 2.0 hubs enter Packet Test Mode (unless -m is given).\n");
    printf("  3. Ports are initialized from High (N) to Low (1),\n");
    printf("     where N is the port count reported by the hub.\n");
    printf("  4. Auto Mode on the whole system starts at the end of the tree: a hub is set\n");
    printf("     only after every hub below it, so the root hubs come last. A USB 2.0 root hub\n");
    printf("     that shares its xHCI controller with a USB 3.0 root hub is skipped, because\n");
    printf("     its test mode powers off the whole controller (select it with -t instead).\n\n");
    printf("Examples:\n");
    printf("  sudo %s -l\n", bin_name);
    printf("  sudo %s -s 1:3 -p 2 -m 4 -y\n", bin_name);
    printf("  sudo %s -t 1-2.3 -p 2 -m 4 -y\n", bin_name);
    printf("  sudo %s -d 05e3:0610 -a -y\n", bin_name);
    printf("  sudo %s -a -y\n", bin_name);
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

// Find the host controller a root hub belongs to: the sysfs directory that holds it. The
// USB 2.0 and the USB 3.0 root hub of one xHCI controller (usb1/usb2) share it.
static void sysfs_controller(const char *path, char *out, size_t size) {
    char link[96], real[PATH_MAX];
    char *slash;

    out[0] = '\0';
    snprintf(link, sizeof(link), "/sys/bus/usb/devices/%s", path);
    if (!realpath(link, real) || !(slash = strrchr(real, '/')) || slash == real)
        return;
    *slash = '\0';
    snprintf(out, size, "%s", real);
}

// True if a USB 3.0 root hub of the same host controller as "hub" is among the hubs.
static bool has_usb3_sibling(const DeviceInfo *hubs, int nhubs, const DeviceInfo *hub) {
    if (!hub->ctrl[0])
        return false;
    for (int i = 0; i < nhubs; i++) {
        if (hubs[i].is_root && is_usb3(&hubs[i].desc) && strcmp(hubs[i].ctrl, hub->ctrl) == 0)
            return true;
    }
    return false;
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

// Parse a command line integer argument within [min, max].
static bool parse_int_arg(const char *s, const char *what, int min, int max, int *out) {
    char *end;
    unsigned long v;

    if (!parse_ulong(s, 10, (unsigned long)max, &end, &v) || *end != '\0' || (int)v < min) {
        fprintf(stderr, "Error: invalid %s '%s' (expected %d-%d).\n", what, s, min, max);
        return false;
    }
    *out = (int)v;
    return true;
}

// Read an integer from stdin. Returns false on invalid input or out of range.
static bool read_int(const char *what, int min, int max, int *out) {
    int v;

    if (scanf("%d", &v) != 1) {
        fprintf(stderr, "Error: Invalid input. Please enter a number.\n");
        return false;
    }
    if (v < min || v > max) {
        fprintf(stderr, "Error: %s must be between %d and %d.\n", what, min, max);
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
    fprintf(stderr, "Error: no USB hub at path '%s'. Use --list to see available hubs.\n", path);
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
            fprintf(stderr, "Error: no USB hub matches VID:PID %04lx:%04lx. "
                            "Use --list to see available hubs.\n", a, b);
        else
            fprintf(stderr, "Error: no USB hub matches bus %lu address %lu. "
                            "Use --list to see available hubs.\n", a, b);
        return -1;
    }
    if (matches > 1) {
        fprintf(stderr, "Error: %d hubs match VID:PID %04lx:%04lx. Use --address BUS:ADDR instead.\n",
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
// system: every device that hangs from a hub.
static bool confirm_disruption(libusb_device **list, ssize_t cnt,
                               const DeviceInfo *hub, int port, bool assume_yes) {
    int children = 0;

    for (ssize_t i = 0; i < cnt; i++) {
        int via;

        if (hub) {
            via = port_below_hub(list[i], hub->dev);
            if (via == 0 || (port && via != port))
                continue;
        } else {
            if (!libusb_get_parent(list[i]))
                continue;
            via = libusb_get_port_number(list[i]);
        }

        struct libusb_device_descriptor d;
        if (libusb_get_device_descriptor(list[i], &d) != 0)
            continue;
        if (children == 0)
            printf("\nWARNING: entering test mode may disconnect the devices below %s\n"
                   "(keyboard, mouse, network adapter, storage...):\n",
                   port ? "this port" : hub ? "this hub" : "any hub");
        printf("  - Bus %03u Addr %03u  %04x:%04x  (hub port %d)\n", libusb_get_bus_number(list[i]),
               libusb_get_device_address(list[i]), d.idVendor, d.idProduct, via);
        children++;
    }
    if (children == 0)
        printf("\nNote: the hub can only leave test mode by resetting the system.\n");

    // Never block scripts: only ask when a person is at the terminal.
    if (assume_yes || !isatty(STDIN_FILENO))
        return true;

    char c = 0;
    printf("Continue? [y/N]: ");
    fflush(stdout);
    if (scanf(" %c", &c) != 1 || (c != 'y' && c != 'Y')) {
        printf("Aborted.\n");
        return false;
    }
    return true;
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
static int set_port_feature(libusb_device_handle *handle, int port, uint16_t wValue,
                            int selector, const char *what, bool dry_run) {
    // Standard Hub/Port request constants
    uint8_t bmRequestType = 0x23;
    uint8_t bRequest = LIBUSB_REQUEST_SET_FEATURE;
    uint16_t wIndex = (uint16_t)((selector << 8) | port);

    if (dry_run) {
        printf("  [DRY-RUN] Port %d: SET_FEATURE bmRequestType=0x%02X bRequest=0x%02X "
               "wValue=0x%04X wIndex=0x%04X\n", port, bmRequestType, bRequest, wValue, wIndex);
        return 0;
    }

    int ret = libusb_control_transfer(handle, bmRequestType, bRequest, wValue, wIndex,
                                      NULL, 0, CTL_TIMEOUT_MS);

    if (ret >= 0) {
        printf("  [OK] Port %d %s\n", port, what);
    } else {
        fprintf(stderr, "  [FAIL] Port %d, Error: %s\n", port, libusb_strerror(ret));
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

// Auto mode on the whole system: every hub, deepest first, root hubs last.
// Each hub uses its own request (USB 3.0: Compliance Mode, USB 2.0: opt_mode or Packet).
// A hub that fails is reported and skipped; returns the number of failures.
static int run_system(DeviceInfo *hubs, int nhubs, bool reset, int opt_mode, bool dry_run) {
    int failures = 0;

    qsort(hubs, nhubs, sizeof(DeviceInfo), compare_leaf_first);
    printf("Auto-mode: %s %d hub(s), deepest first, root hubs last.\n",
           reset ? "resetting" : "setting", nhubs);

    for (int i = 0; i < nhubs; i++) {
        const DeviceInfo *hub = &hubs[i];
        bool usb3 = is_usb3(&hub->desc);
        libusb_device_handle *handle = NULL;
        char what[48];
        uint16_t wValue;
        int test_mode = 0, nports, err;

        printf("\nHub %s (Bus %03u Addr %03u %04x:%04x, USB %d.0)\n", hub->path, hub->bus,
               hub->addr, hub->desc.idVendor, hub->desc.idProduct, usb3 ? 3 : 2);

        if (reset && !usb3) {
            printf("  Skipped: --reset is only supported on USB 3.0 hubs.\n");
            continue;
        }
        // The kernel (xhci_enter_test_mode) powers off every port of the controller and halts
        // it before it sets a USB 2.0 test mode, so the USB 3.0 ports of that controller would
        // lose Compliance Mode, or never get it if they come later.
        if (!usb3 && hub->is_root && has_usb3_sibling(hubs, nhubs, hub)) {
            printf("  Skipped: USB 2.0 test mode on this xHCI root hub powers off and halts the whole\n"
                   "  controller, which would undo Compliance Mode on its USB 3.0 root hub.\n"
                   "  Select it with -t %s to test it on its own.\n", hub->path);
            continue;
        }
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
                fprintf(stderr, "  [FAIL] cannot read the port count of %s from sysfs.\n", hub->path);
                failures++;
                continue;
            }
        } else {
            err = libusb_open(hub->dev, &handle);
            if (err != 0) {
                fprintf(stderr, "  [FAIL] cannot open %s: %s\n", hub->path, libusb_strerror(err));
                failures++;
                continue;
            }
            nports = get_hub_port_count(handle, usb3);
            if (nports < 0) {
                fprintf(stderr, "  [FAIL] cannot read the hub descriptor of %s: %s\n", hub->path,
                        nports == -1 ? "invalid descriptor" : libusb_strerror(nports));
                libusb_close(handle);
                failures++;
                continue;
            }
        }

        describe_request(what, sizeof(what), reset, test_mode);
        for (int p = nports; p >= 1; p--) {
            if (set_port_feature(handle, p, wValue, test_mode, what, dry_run) < 0)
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
    const char *by_path = NULL;
    unsigned long sel_a = 0, sel_b = 0;
    int opt_port = 0, opt_mode = 0;      // 0 = not given

    static const struct option long_options[] = {
        {"auto",    no_argument,       0, 'a'},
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

    while ((opt = getopt_long(argc, argv, "aljd:s:t:p:m:rnyVh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'a': auto_mode = true; break;
            case 'l': list_only = true; break;
            case 'j': json = true; break;
            case 'r': reset = true; break;
            case 'n': dry_run = true; break;
            case 'y': assume_yes = true; break;
            case 'd':
                if (!parse_pair(optarg, 16, 0xFFFF, &sel_a, &sel_b)) {
                    fprintf(stderr, "Error: invalid VID:PID '%s' (expected hex, e.g. 05e3:0610).\n", optarg);
                    return EXIT_FAILURE;
                }
                by_vidpid = true;
                break;
            case 's':
                if (!parse_pair(optarg, 10, 255, &sel_a, &sel_b)) {
                    fprintf(stderr, "Error: invalid BUS:ADDR '%s' (expected decimal, e.g. 1:3).\n", optarg);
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

    if ((by_vidpid + by_addr + (by_path != NULL)) > 1) {
        fprintf(stderr, "Error: --device, --address and --path cannot be used together.\n");
        return EXIT_FAILURE;
    }
    if (json && !list_only) {
        fprintf(stderr, "Error: --json can only be used together with --list.\n");
        return EXIT_FAILURE;
    }
    if (reset && opt_mode) {
        fprintf(stderr, "Error: --reset and --mode cannot be used together.\n");
        return EXIT_FAILURE;
    }
    if (auto_mode && opt_port) {
        fprintf(stderr, "Error: --auto and --port cannot be used together.\n");
        return EXIT_FAILURE;
    }

    // Listing only reads descriptors, so it works without root.
    if (!list_only && !dry_run && geteuid() != 0) {
        fprintf(stderr, "Error: Root privileges required. Please use sudo.\n");
        return EXIT_FAILURE;
    }

    int err = libusb_init(&ctx);
    if (err < 0) {
        fprintf(stderr, "Error: libusb_init failed: %s\n", libusb_strerror(err));
        return EXIT_FAILURE;
    }

    ssize_t cnt = libusb_get_device_list(ctx, &dev_list);
    if (cnt < 0) {
        fprintf(stderr, "Error: cannot list USB devices: %s\n", libusb_strerror((int)cnt));
        goto out;
    }

    // Collect hubs only: test mode is a hub/port feature
    hubs = calloc(cnt > 0 ? cnt : 1, sizeof(DeviceInfo));
    if (!hubs) {
        fprintf(stderr, "Error: out of memory.\n");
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
        if (hubs[nhubs].is_root)
            sysfs_controller(hubs[nhubs].path, hubs[nhubs].ctrl, sizeof(hubs[nhubs].ctrl));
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
            printf("DRY-RUN: no control transfer will be sent.\n");
        if (!confirm_disruption(dev_list, cnt, NULL, 0, assume_yes || dry_run))
            goto out;

        int failures = run_system(hubs, nhubs, reset, opt_mode, dry_run);

        if (failures > 0) {
            fprintf(stderr, "\n%d failure(s).\n", failures);
            goto out;
        }
        if (dry_run)
            printf("\nDry run done. Nothing was sent to any hub.\n");
        else if (reset)
            printf("\nDone. The ports were warm-reset; check that the hubs left Compliance Mode.\n");
        else
            printf("\nDone. Please reset the system to exit test mode.\n");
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

    if (dry_run) {
        // Nothing is sent, so the hub is not opened: use the port count from sysfs.
        nports = hubs[selection].ports;
        if (nports < 0) {
            fprintf(stderr, "Error: cannot read the port count of this hub from sysfs.\n");
            goto out;
        }
        printf("DRY-RUN: no control transfer will be sent.\n");
    } else {
        err = libusb_open(hubs[selection].dev, &handle);
        if (err != 0) {
            fprintf(stderr, "Failed to open device: %s\n", libusb_strerror(err));
            goto out;
        }

        nports = get_hub_port_count(handle, usb3);
        if (nports < 0) {
            fprintf(stderr, "Failed to read hub descriptor: %s\n",
                    nports == -1 ? "invalid descriptor" : libusb_strerror(nports));
            goto out;
        }
    }
    printf("Hub reports %d port(s).\n", nports);

    if (opt_port > nports) {
        fprintf(stderr, "Error: port %d is out of range (1-%d).\n", opt_port, nports);
        goto out;
    }

    int test_mode = 0;
    uint16_t wValue;

    // Determine Protocol and Mode
    if (reset) {
        if (!usb3) {
            fprintf(stderr, "Error: --reset is only supported on USB 3.0 hubs. "
                            "A USB 2.0 hub leaves test mode only by a power cycle.\n");
            goto out;
        }
        wValue = FEAT_BH_PORT_RESET;
    } else if (usb3) {
        if (opt_mode)
            fprintf(stderr, "Note: --mode is ignored for USB 3.0 hubs (Compliance Mode is used).\n");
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

    if (!confirm_disruption(dev_list, cnt, &hubs[selection], target_port,
                           assume_yes || dry_run))
        goto out;

    int failures = 0;
    char what[48];

    describe_request(what, sizeof(what), reset, test_mode);

    if (auto_mode) {
        printf("Auto-mode: %s ports %d down to 1...\n", reset ? "Resetting" : "Setting", nports);
        for (int p = nports; p >= 1; p--) {
            if (set_port_feature(handle, p, wValue, test_mode, what, dry_run) < 0)
                failures++;
        }
    } else {
        if (set_port_feature(handle, target_port, wValue, test_mode, what, dry_run) < 0)
            failures++;
    }

    if (failures > 0) {
        fprintf(stderr, "\n%d port(s) failed.\n", failures);
        goto out;
    }

    if (dry_run)
        printf("\nDry run done. Nothing was sent to the hub.\n");
    else if (reset)
        printf("\nDone. The ports were warm-reset; check that the hub left Compliance Mode.\n");
    else
        printf("\nDone. Please reset the system to exit test mode.\n");
    rc = EXIT_SUCCESS;

out:
    if (handle) libusb_close(handle);
    free(hubs);
    if (dev_list) libusb_free_device_list(dev_list, 1);
    libusb_exit(ctx);
    return rc;
}
