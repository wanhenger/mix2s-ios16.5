#!/usr/bin/env python3
"""Exercise the loader's board serial and XNUP fallback with simulated UEFI services."""
from pathlib import Path
import subprocess
import tempfile


loader = Path(__file__).resolve().parents[3] / "xnuloader"
source = (loader / "loader.c").read_text()


def section(start, end):
    left = source.index(start)
    return source[left:source.index(end, left)]


# Keep the production CRC, XNUP parser and per-boot selection logic. Substitute
# a memory buffer for the physical payload address and a mock for block_start.
program = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "efi.h"
#define print(...) ((void)0)
static _Alignas(8) uint8_t payload[192];
#define PAYLOAD_BASE payload
#define PAYLOAD_MAX_SIZE 0x04000000ULL
struct polaris_rtc_calibration { uint64_t magic, rtc, utc; };
"""
program += section("#define PAYLOAD_MAGIC", "#define KERNEL_VIRT_BASE")
program += section("static size_t\nstr_len(", "/*\n * Set once the loader")
program += section("static uint32_t\nufs_crc32(", "/*\n * A unit's GPT")
program += '\n#include "polaris_serial.h"\n'
program += section("struct payload_info {", "/* NVRAM image")
program += r"""
/* The first two vendor device paths are the raw LU0 and LU1 nodes. */
static const uint8_t lu0[20] = {
    1,4,20,0, 0xc1,0x45,0x08,0x86,0x09,0xbe,0x55,0x43,0x8b,0xc1,0x30,0xd6,0x4f,0xf8,0xe6,0x3a
};
static const uint8_t lu1[20] = {
    1,4,20,0, 0x77,0xd4,0x90,0x8d,0xa3,0x39,0x38,0x4a,0xab,0x9e,0x58,0x6f,0xf6,0x9e,0xd0,0x51
};
static struct polaris_card_info info;
static struct polaris_card_protocol card;
static int lookups, reads, missing;
static efi_status lookup_status, read_status;

static efi_status read_info(struct polaris_card_protocol *self, struct polaris_card_info *out) {
    assert(self == &card);
    reads++;
    *out = info;
    return read_status;
}
static efi_status lookup(efi_handle h, const efi_guid *guid, void **out) {
    const efi_guid expected = {0x85c1f7d2,0xbce6,0x4f31,{0x8f,0x4d,0xd3,0x7e,0x03,0xd0,0x5e,0xaa}};
    assert(h == &card && !memcmp(guid, &expected, sizeof(expected)));
    lookups++;
    *out = missing ? NULL : &card;
    return lookup_status;
}
static int probe(const uint8_t *path) {
    efi_boot_services bs = {.handle_protocol = lookup};
    return polaris_ufs_serial(&bs, &card, (const efi_device_path *)path, polaris_board_serial);
}
static void block_start(void) { probe(lu0); }
static int boot(struct payload_info pi, int ufs_requested) {
    static const int platform_polaris = 1;
    const int *PLAT = &platform_polaris;
"""
program += section("memset(polaris_board_serial,", "if (checkpoint == CHECKPOINT_SELFTEST)")
program += r"""
    return 1;
}

static int parse(struct payload_info *pi, const char *s, unsigned size, unsigned count) {
    memset(payload, 0, sizeof(payload));
    struct payload_header *h = (void *)payload;
    h->magic = PAYLOAD_MAGIC;
    unsigned at = sizeof(*h);
    for (unsigned i = 0; i < count; i++) {
        struct payload_entry *e = (void *)(payload + at);
        strcpy(e->name, "device.serial");
        e->size = size;
        memcpy(e + 1, s, size);
        at += sizeof(*e) + ((size + 15) & ~15u);
    }
    h->size = at + sizeof(struct payload_entry) - sizeof(*h);
    return parse_payload(pi, 0);
}

int main(void) {
    card.get_card_info = read_info;
    memcpy(info.card_type, "UFS", 4);
    assert(!probe(lu1));
    for (unsigned i = 0; i < 4; i++) {
        uint8_t bad[20];
        memcpy(bad, lu0, sizeof(bad));
        bad[i] ^= 1;
        assert(!probe(bad));
    }
    assert(!lookups && !reads);
    info.serial_bytes = 9;
    memcpy(info.serial, "123456789", 9);
    lookup_status = EFI_ERROR_BIT | 3;
    assert(!probe(lu0));
    lookup_status = 0;
    missing = 1;
    assert(!probe(lu0));
    missing = 0;
    card.get_card_info = NULL;
    assert(!probe(lu0) && !reads);
    card.get_card_info = read_info;
    read_status = EFI_ERROR_BIT | 7;
    assert(!probe(lu0) && reads == 1);
    read_status = 0;
    assert(probe(lu0) && !strcmp(polaris_board_serial, "cbf43926"));
    info.serial_bytes = 0;
    assert(!probe(lu0));
    info.serial_bytes = 253;
    assert(!probe(lu0));
    info.serial_bytes = 252;
    for (unsigned i = 0; i < 252; i++) info.serial[i] = i;
    assert(probe(lu0) && !strcmp(polaris_board_serial, "e845022"));
    /* Known IEEE CRC-32 vectors include embedded NULs and leading zero nibbles. */
    memcpy(info.serial, "\0A\0B\0\xf1", 6);
    info.serial_bytes = 6;
    assert(probe(lu0) && !strcmp(polaris_board_serial, "6df54b7e"));
    memcpy(info.serial, "\x9d\x0a\xd9\x6d", 4);
    info.serial_bytes = 4;
    assert(!probe(lu0));
    info.serial[0] = 38;
    info.serial_bytes = 1;
    assert(probe(lu0) && !strcmp(polaris_board_serial, "f6a70"));

    struct payload_info pi;
    #define ACCEPT(s) assert(parse(&pi, s, sizeof(s), 1) && !strcmp(pi.device_serial, s))
    #define REJECT(s) assert(!parse(&pi, s, sizeof(s), 1))
    ACCEPT("Z");
    ACCEPT("0123456789abcdefghijklmnopqrstu");
    REJECT("0123456789abcdefghijklmnopqrstuv");
    REJECT(""); REJECT("0000"); REJECT("UnKnOwN"); REJECT("XNULoader"); REJECT("NULL");
    REJECT("-x"); REJECT("_1"); REJECT("A B"); REJECT("B\n"); REJECT("A\0B"); REJECT("\xff");
    assert(!parse(&pi, "", 0, 1));
    assert(!parse(&pi, "AB", 2, 1));  /* NUL in the padding is outside the entry. */
    assert(!parse(&pi, "AB", 3, 2));
    ACCEPT("AbC_09-x");
    assert(boot(pi, 2) && !strcmp(polaris_board_serial, "f6a70"));
    missing = 1;
    assert(boot(pi, 2) && !strcmp(polaris_board_serial, "AbC_09-x"));
    assert(parse(&pi, "", 0, 0) && !pi.device_serial);
    assert(!boot(pi, 2) && !polaris_board_serial[0]);
    missing = 0;
    assert(boot(pi, 2) && !strcmp(polaris_board_serial, "f6a70"));
    assert(!boot(pi, 0) && !polaris_board_serial[0]);
    puts("PASS Polaris board serial, UFS LU0, XNUP validation and per-boot fallback");
}
"""

with tempfile.TemporaryDirectory() as temp:
    binary = Path(temp) / "board-serial"
    subprocess.run(["clang", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(loader), "-x", "c", "-",
                    "-o", str(binary)], input=program, text=True, check=True)
    subprocess.run([str(binary)], check=True)
