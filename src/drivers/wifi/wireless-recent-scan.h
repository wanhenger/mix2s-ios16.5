/* Used only by the single station worker. Keep public beacon data, never join requests. */
#define LX_RECENT_MAX 32
#define LX_RECENT_NS 9000000000ull
static struct lx_heard lx_recent[LX_RECENT_MAX];

static bool
lx_fresh(const struct lx_heard *b, uint64_t now)
{
	return b->name_length && b->elements_length && now - b->last <= LX_RECENT_NS;
}

static void
lx_remember(const struct lx_heard *b)
{
	unsigned slot = 0;
	for (unsigned j = 0; j < LX_RECENT_MAX; j++) {
		if (!memcmp(lx_recent[j].sender, b->sender, ETH_ALEN)) {
			slot = j;
			break;
		}
		if (lx_recent[j].last < lx_recent[slot].last)
			slot = j;
	}
	/* A changed or newly hidden BSSID supersedes its old advertisement. */
	lx_recent[slot] = *b;
}

static uint16_t
lx_scan_hint(const struct hakios_sta_join *what, uint64_t now)
{
	const struct lx_heard *best = NULL;
	for (unsigned j = 0; j < LX_RECENT_MAX; j++) {
		const struct lx_heard *b = &lx_recent[j];
		if (lx_fresh(b, now) && b->name_length == what->ssid_length &&
		    !memcmp(b->name, what->ssid, what->ssid_length) &&
		    (is_zero_ether_addr(what->bssid) || !memcmp(what->bssid, b->sender, ETH_ALEN)) &&
		    (!best || b->signal > best->signal))
			best = b;
	}
	return best ? best->frequency : 0;
}

/* For successive discovery sweeps, preserve a missed beacon for its real age.
 * Do not cross channel restrictions, change directed scans, or replace live data. */
static unsigned
lx_merge_recent(struct lx_radio *radio, const struct hakios_sta_scan *what, uint64_t now)
{
	unsigned live = radio->heard_count;
	for (unsigned i = 0; i < live; i++)
		lx_remember(&radio->heard[i]);
	if (what->ssid_length || radio->joined)
		return 0;
	for (unsigned j = 0; j < LX_RECENT_MAX && radio->heard_count < HEARD_MOST; j++) {
		const struct lx_heard *b = &lx_recent[j];
		if (!lx_fresh(b, now))
			continue;
		bool ok = !what->frequency_count;
		for (unsigned k = 0; k < what->frequency_count && !ok; k++)
			ok = what->frequencies[k] == b->frequency;
		for (unsigned i = 0; i < live && ok; i++)
			if (!memcmp(radio->heard[i].sender, b->sender, ETH_ALEN))
				ok = false;
		if (ok) {
			radio->heard[radio->heard_count] = *b;
			radio->heard[radio->heard_count++].cached = true;
		}
	}
	return radio->heard_count - live;
}
