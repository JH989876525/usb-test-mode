SUMMARY = "Simple tool to setup USB test mode"
DESCRIPTION = "A simple tool to setup USB test mode for USB2.0 and USB3.0 compliance test using libusb."
HOMEPAGE = "https://github.com/JH989876525/usb-test-mode"
BUGTRACKER = "https://github.com/JH989876525/usb-test-mode/issues"
SECTION = "utils"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://LICENSE;md5=9f4ba22f60edf2ae8a8e63e7a1cb70ed"

DEPENDS = "libusb1"

PV = "1.0+git"
SRC_URI = "git://github.com/JH989876525/usb-test-mode.git;branch=main;protocol=https"
# Track the latest commit of the branch by default.
SRCREV = "${AUTOREV}"
# To pin a specific version instead, comment out the line above and
# uncomment the one below with the desired commit hash:
#SRCREV = "70fd1c0094c606ba1965994a84c0b0a98217ef68"

CVE_PRODUCT = "usb-test-mode"

inherit pkgconfig

# The Makefile appends to CFLAGS/CPPFLAGS/LDFLAGS from the environment and
# gets libusb flags via pkg-config, so only the revision needs to be passed.
# Read it from the fetched checkout so it works for both AUTOREV and a pinned SRCREV.
do_compile() {
    GIT_REVISION="$(git -C ${S} rev-parse --short=7 HEAD 2>/dev/null || echo unknown)"
    oe_runmake GIT_REVISION="${GIT_REVISION}"
}

do_install() {
    oe_runmake install DESTDIR="${D}" BINDIR="${bindir}" MANDIR="${mandir}"
}

BBCLASSEXTEND = "native nativesdk"
