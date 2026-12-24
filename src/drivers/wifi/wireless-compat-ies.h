#ifndef POLARIS_WIRELESS_COMPAT_IES_H
#define POLARIS_WIRELESS_COMPAT_IES_H

/* Keep whole information elements when a beacon exceeds the station or
 * Apple80211 buffer. Reserve space for security and basic join information
 * before copying optional data such as vendor IEs. */
static inline unsigned
polaris_ie_priority(const uint8_t *ie)
{
	if (ie[0] == 48 || ie[0] == 244 ||
	    (ie[0] == 221 && ie[1] >= 4 && memcmp(ie + 2, "\x00\x50\xf2\x01", 4) == 0))
		return 2;
	return ie[0] == 0 || ie[0] == 1 || ie[0] == 3 || ie[0] == 50;
}

static inline unsigned
polaris_copy_ies(uint8_t *dst, unsigned room, const uint8_t *src, unsigned length)
{
	unsigned valid = 0, needed[3] = { 0 }, used = 0;
	while (length - valid >= 2) {
		const uint8_t *ie = src + valid;
		unsigned size = 2u + ie[1];
		if (length - valid < size)
			break;
		needed[polaris_ie_priority(ie)] += size;
		valid += size;
	}
	if (valid <= room) {
		memcpy(dst, src, valid);
		return valid;
	}
	for (unsigned pos = 0; pos < valid;) {
		const uint8_t *ie = src + pos;
		unsigned size = 2u + ie[1], priority = polaris_ie_priority(ie);
		unsigned reserve = priority < 2 ? needed[2] : 0;
		if (priority == 0)
			reserve += needed[1];
		if (reserve <= room - used && size <= room - used - reserve) {
			memcpy(dst + used, ie, size);
			used += size;
		}
		needed[priority] -= size;
		pos += size;
	}
	return used;
}

#endif
