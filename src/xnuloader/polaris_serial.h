/* Read the same board serial as Qualcomm BootLib's BoardSerialNum on UFS.
 * The raw product serial is binary. Never log it or treat it as a C string. */
#ifndef POLARIS_SERIAL_H
#define POLARIS_SERIAL_H

struct polaris_card_info {
	uint8_t manufacturer[12];
	uint8_t serial[252];
	uint32_t serial_bytes;
	uint8_t inquiry[29];
	uint32_t rpmb_size, reliable_write_count;
	uint8_t card_type[4];
};

struct polaris_card_protocol {
	uint64_t revision;
	efi_status (EFIAPI *get_card_info)(struct polaris_card_protocol *, struct polaris_card_info *);
};

_Static_assert(offsetof(struct polaris_card_info, serial_bytes) == 264, "CardInfo serial length offset");
_Static_assert(sizeof(struct polaris_card_info) == 312, "CardInfo protocol layout");

static char polaris_board_serial[32];

static int
polaris_ufs_serial(efi_boot_services *bs, efi_handle handle, const efi_device_path *path, char out[32])
{
	static const efi_guid lu0 = { 0x860845c1, 0xbe09, 0x4355, { 0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a } };
	static const efi_guid card = { 0x85c1f7d2, 0xbce6, 0x4f31, { 0x8f, 0x4d, 0xd3, 0x7e, 0x03, 0xd0, 0x5e, 0xaa } };
	struct polaris_card_protocol *protocol = NULL;
	struct polaris_card_info info = { 0 };

	/* Polaris identifies its raw UFS LUNs by hardware vendor device paths. */
	if (path->type != 1 || path->subtype != 4 || path->length[0] != sizeof(*path) + sizeof(lu0) ||
	    path->length[1] != 0 || memcmp(path + 1, &lu0, sizeof(lu0)) != 0)
		return 0;
	if (bs->handle_protocol(handle, &card, (void **)&protocol) != 0 || !protocol ||
	    !protocol->get_card_info || protocol->get_card_info(protocol, &info) != 0 ||
	    !info.serial_bytes || info.serial_bytes > sizeof(info.serial))
		return 0;

	uint32_t id = ufs_crc32(info.serial, info.serial_bytes);
	if (!id) return 0;
	unsigned n = 0;
	for (int shift = 28; shift >= 0; shift -= 4) {
		unsigned digit = (id >> shift) & 15;
		if (digit || n) out[n++] = "0123456789abcdef"[digit];
	}
	out[n] = 0;
	return 1;
}

/* A verified Recovery serial is available on builds whose UEFI lacks CardInfo. */
static int
polaris_valid_serial(const char *s, uint32_t size)
{
	if (size < 2 || size > 32 || s[size - 1] != 0) return 0;
	int nonzero = 0;
	char lower[32];
	for (uint32_t i = 0; i < size - 1; i++) {
		char c = s[i];
		if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
		    (i && (c == '-' || c == '_')))) return 0;
		nonzero |= c != '0';
		lower[i] = c;
	}
	lower[size - 1] = 0;
	return nonzero && !str_eq(lower, "unknown") && !str_eq(lower, "xnuloader") && !str_eq(lower, "null");
}
#endif
