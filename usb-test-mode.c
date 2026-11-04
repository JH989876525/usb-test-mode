/**
 * Copyright (c) 2026 innodisk Corp.
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <libusb.h>
#include <unistd.h>
#include <stdbool.h>
#include <getopt.h>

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
#define HUB_MAX_PORTS       255

// Port features
#define FEAT_PORT_LINK_STATE 0x05
#define FEAT_PORT_TEST       0x15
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
    struct libusb_device_descriptor desc;
} DeviceInfo;

static void print_usage(const char *bin_name) {
    printf("Usage: sudo %s [OPTIONS]\n\n", bin_name);
    printf("Options:\n");
    printf("  -a, --auto      Enable auto mode (sets all ports of the hub, high to low)\n");
    printf("  -h, --help      Display this help menu\n\n");
    printf("Description:\n");
    printf("  1. Lists USB hubs sorted by Bus and Address.\n");
    printf("  2. In Auto Mode, USB 3.0 hubs enter Compliance Mode,\n");
    printf("     and USB 2.0 hubs enter Packet Test Mode.\n");
    printf("  3. Ports are initialized from High (N) to Low (1),\n");
    printf("     where N is the port count reported by the hub.\n");
}

/* --- Utility Functions --- */

static bool is_usb3(const struct libusb_device_descriptor *desc) {
    return desc->bcdUSB >= USB3_BCD;
}

// Comparison function for qsort: Sort by Bus (Asc), then Address (Asc)
static int compare_devices(const void *a, const void *b) {
    const DeviceInfo *devA = a;
    const DeviceInfo *devB = b;

    if (devA->bus != devB->bus)
        return devA->bus - devB->bus;
    return devA->addr - devB->addr;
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

static int set_usb_test_mode(libusb_device_handle *handle, int test_mode, int port, uint16_t wValue) {
    // Standard Hub/Port request constants
    uint8_t bmRequestType = 0x23;
    uint8_t bRequest = LIBUSB_REQUEST_SET_FEATURE;
    uint16_t wIndex = (uint16_t)((test_mode << 8) | port);

    int ret = libusb_control_transfer(handle, bmRequestType, bRequest, wValue, wIndex,
                                      NULL, 0, CTL_TIMEOUT_MS);

    if (ret >= 0) {
        printf("  [OK] Port %d entered test mode 0x%02X\n", port, test_mode);
    } else {
        fprintf(stderr, "  [FAIL] Port %d, Error: %s\n", port, libusb_strerror(ret));
    }
    return ret;
}

/* --- Core Logic --- */

int main(int argc, char **argv) {
    libusb_context *ctx = NULL;
    libusb_device **dev_list = NULL;
    libusb_device_handle *handle = NULL;
    DeviceInfo *hubs = NULL;
    bool auto_mode = false;
    int rc = EXIT_FAILURE;
    int opt;

    printf("Software Version: %s\n", GIT_REVISION);

    // Command line parsing
    static const struct option long_options[] = {
        {"auto", no_argument, 0, 'a'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };

    while ((opt = getopt_long(argc, argv, "ah", long_options, NULL)) != -1) {
        switch (opt) {
            case 'a': auto_mode = true; break;
            case 'h': print_usage(argv[0]); return EXIT_SUCCESS;
            default:  print_usage(argv[0]); return EXIT_FAILURE;
        }
    }

    if (geteuid() != 0) {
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
        nhubs++;
    }

    if (nhubs == 0) {
        printf("No USB hubs found.\n");
        rc = EXIT_SUCCESS;
        goto out;
    }

    // List hubs by sequence of bus and address
    qsort(hubs, nhubs, sizeof(DeviceInfo), compare_devices);

    printf("\n%-4s %-10s %-10s %-15s %-10s\n", "ID", "Bus", "Address", "VID:PID", "Protocol");
    printf("---------------------------------------------------\n");
    for (int i = 0; i < nhubs; i++) {
        printf("[%2d] Bus %03u    Addr %03u    %04x:%04x       USB %d.0\n",
               i, hubs[i].bus, hubs[i].addr,
               hubs[i].desc.idVendor, hubs[i].desc.idProduct,
               is_usb3(&hubs[i].desc) ? 3 : 2);
    }

    int selection;
    printf("\nSelect hub ID (0-%d): ", nhubs - 1);
    if (!read_int("Hub ID", 0, nhubs - 1, &selection))
        goto out;

    err = libusb_open(hubs[selection].dev, &handle);
    if (err != 0) {
        fprintf(stderr, "Failed to open device: %s\n", libusb_strerror(err));
        goto out;
    }

    bool usb3 = is_usb3(&hubs[selection].desc);

    int nports = get_hub_port_count(handle, usb3);
    if (nports < 0) {
        fprintf(stderr, "Failed to read hub descriptor: %s\n",
                nports == -1 ? "invalid descriptor" : libusb_strerror(nports));
        goto out;
    }
    printf("Hub reports %d port(s).\n", nports);

    int test_mode;
    uint16_t wValue;

    // Determine Protocol and Mode
    if (usb3) {
        test_mode = LINK_COMPLIANCE_MODE;
        wValue = FEAT_PORT_LINK_STATE;
    } else {
        wValue = FEAT_PORT_TEST;
        if (auto_mode) {
            test_mode = TEST_PACKET;
        } else {
            printf("Select USB 2.0 Mode (1:J, 2:K, 3:SE0, 4:Packet, 5:Force): ");
            if (!read_int("Mode", TEST_J, TEST_FORCE_ENABLE, &test_mode))
                goto out;
        }
    }

    int failures = 0;

    if (auto_mode) {
        printf("Auto-mode: Setting ports %d down to 1...\n", nports);
        for (int p = nports; p >= 1; p--) {
            if (set_usb_test_mode(handle, test_mode, p, wValue) < 0)
                failures++;
        }
    } else {
        int target_port;

        printf("Enter Port (1-%d): ", nports);
        if (!read_int("Port", 1, nports, &target_port))
            goto out;
        if (set_usb_test_mode(handle, test_mode, target_port, wValue) < 0)
            failures++;
    }

    if (failures > 0) {
        fprintf(stderr, "\n%d port(s) failed to enter test mode.\n", failures);
        goto out;
    }

    printf("\nDone. Please reset the system to exit test mode.\n");
    rc = EXIT_SUCCESS;

out:
    if (handle) libusb_close(handle);
    free(hubs);
    if (dev_list) libusb_free_device_list(dev_list, 1);
    libusb_exit(ctx);
    return rc;
}
