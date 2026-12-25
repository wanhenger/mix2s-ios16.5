/* IPv4 service for the one authenticated SoftAP station. All addresses in the
 * control plane are host-order integers. Wire buffers contain big-endian bytes.
 * The caller owns synchronization and supplies buffers of PH_FRAME bytes. */
#ifndef POLARIS_HOTSPOT_H
#define POLARIS_HOTSPOT_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <string.h>
#endif

#define PH_FRAME 1514
#define PH_FLOWS 512
#define PH_FIRST_PORT 40000  /* below XNU's 49152..65535 ephemeral range */
#define PH_LEASE 3600
struct ph_network {
    uint32_t client, mask, router, dns1, dns2, mtu;
    uint8_t server_mac[6], client_mac[6];
};
struct ph_flow {
    uint64_t until;
    uint32_t remote;
    uint16_t client_port, remote_port;
    uint8_t protocol;
    bool closing;
};
struct ph_gateway {
    struct ph_network lan;
    uint32_t wan;
    uint64_t lease_until;
    unsigned next;
    struct ph_flow flows[PH_FLOWS];
    /* Keep the phone's explicitly bound ports out of the translation pool. */
    uint64_t local_until[PH_FLOWS];
};
enum ph_action { PH_DROP, PH_HOST, PH_CLIENT, PH_UPLINK };

static inline uint16_t ph_read16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}
static inline uint32_t ph_read32(const uint8_t *p) {
    return (uint32_t)ph_read16(p) << 16 | ph_read16(p + 2);
}
static inline void ph_write16(uint8_t *p, uint32_t n) {
    p[0] = (uint8_t)(n >> 8); p[1] = (uint8_t)n;
}
static inline void ph_write32(uint8_t *p, uint32_t n) {
    ph_write16(p, n >> 16); ph_write16(p + 2, n);
}
static inline uint16_t ph_checksum(const uint8_t *p, size_t n, uint32_t sum) {
    for (; n >= 2; p += 2, n -= 2) sum += ph_read16(p);
    if (n) sum += (uint32_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 65535u) + (sum >> 16);
    return (uint16_t)~sum;
}
static inline uint16_t ph_l4_checksum(const uint8_t *ip, size_t ihl, size_t n) {
    uint32_t sum = 0;
    if (ip[9] != 1) {
        sum = ip[9] + (uint32_t)n;
        for (unsigned i = 12; i < 20; i += 2) sum += ph_read16(ip + i);
    }
    return ph_checksum(ip + ihl, n, sum);
}
static inline void ph_set_ip_checksum(uint8_t *ip, size_t ihl) {
    ph_write16(ip + 10, 0);
    ph_write16(ip + 10, ph_checksum(ip, ihl, 0));
}
static inline void ph_set_checksums(uint8_t *ip, size_t ihl, size_t n) {
    uint8_t *field = ip + ihl + (ip[9] == 6 ? 16 : ip[9] == 17 ? 6 : 2);
    ph_write16(field, 0);
    uint16_t c = ph_l4_checksum(ip, ihl, n);
    ph_write16(field, c == 0 && ip[9] == 17 ? 65535u : c);
    ph_set_ip_checksum(ip, ihl);
}
static inline size_t ph_ip_header(const uint8_t *ip, size_t available) {
    if (available < 20 || (ip[0] >> 4) != 4) return 0;
    size_t h = 4 * (ip[0] & 15u), total = ph_read16(ip + 2);
    return h >= 20 && total >= h && total <= available ? h : 0;
}
static inline void ph_ether(const struct ph_network *net, uint8_t *frame, unsigned type) {
    memcpy(frame, net->client_mac, 6); memcpy(frame + 6, net->server_mac, 6);
    ph_write16(frame + 12, type);
}

/* en1 is point-to-point and uses proxy ARP. On the AP only the gateway answers. */
static inline size_t ph_arp(const struct ph_network *net, uint8_t *frame, size_t length, bool proxy) {
    if (length < 42 || ph_read16(frame + 12) != 0x0806) return 0;
    uint8_t *a = frame + 14;
    uint32_t target = ph_read32(a + 24);
    if (ph_read32(a) != 0x00010800 || ph_read32(a + 4) != 0x06040001 ||
        memcmp(a + 8, net->client_mac, 6) || memcmp(frame + 6, net->client_mac, 6) ||
        !target || target == net->client || (!proxy && target != net->router)) return 0;
    ph_ether(net, frame, 0x0806);
    ph_write16(a + 6, 2);
    memcpy(a + 18, a + 8, 10); memcpy(a + 8, net->server_mac, 6);
    ph_write32(a + 14, target);
    return 42;
}

static inline bool ph_is_dhcp(const uint8_t *ip, size_t h, size_t n) {
    return n >= 8 && ip[9] == 17 && ph_read32(ip + h) == 0x00440043;
}
/* A single assigned address per link. Return the reply size, or zero for a
 * different server, malformed input, release or decline. Never inspect padding. */
static inline size_t ph_dhcp(const struct ph_network *net, uint8_t *frame, size_t length,
                             uint8_t *event) {
    *event = 0;
    if (length < 14 + 20 + 8 + 240 || memcmp(frame + 6, net->client_mac, 6)) return 0;
    uint8_t *ip = frame + 14;
    size_t h = ph_ip_header(ip, length - 14);
    if (!h || (ph_read16(ip + 6) & 0xbfff) || ph_checksum(ip, h, 0)) return 0;
    size_t n = ph_read16(ip + 2) - h;
    if (n < 248 || !ph_is_dhcp(ip, h, n)) return 0;
    const uint8_t *udp = ip + h, *req = udp + 8;
    if (ph_read16(udp + 4) != n || (ph_read16(udp + 6) && ph_l4_checksum(ip, h, n)) ||
        req[0] != 1 || req[1] != 1 || req[2] != 6 || ph_read32(req + 24) ||
        memcmp(req + 28, net->client_mac, 6) || ph_read32(req + 236) != 0x63825363) return 0;
    uint32_t xid = ph_read32(req + 4), ciaddr = ph_read32(req + 12), want = 0, server = 0;
    uint16_t flags = ph_read16(req + 10);
    uint8_t kind = 0, client_id[255], id_length = 0;
    size_t i = 240, end = n - 8;
    for (; i < end; ) {
        uint8_t tag = req[i++];
        if (tag == 255) break;
        if (!tag) continue;
        if (i == end) return 0;
        size_t len = req[i++];
        if (len > end - i) return 0;
        if (tag == 53) { if (kind || len != 1) return 0; kind = req[i]; }
        if (tag == 50) { if (want || len != 4) return 0; want = ph_read32(req + i); }
        if (tag == 54) { if (server || len != 4) return 0; server = ph_read32(req + i); }
        if (tag == 61) {
            if (id_length || len < 2) return 0;
            id_length = (uint8_t)len;
            memcpy(client_id, req + i, len);
        }
        i += len;
    }
    if ((server && server != net->router) || (want && ciaddr && want != ciaddr)) return 0;
    if (!want) want = ciaddr;
    if (kind == 4 || kind == 7) {
        if (want == net->client) *event = kind;
        return 0;
    }
    if (kind != 1 && kind != 3) return 0;
    *event = kind == 1 ? 2 : (want && want != net->client) ? 6 : 5;
    /* Reply in place only after saving all request fields. DHCP minimum is 300. */
    memset(frame, 0, 342);
    ph_ether(net, frame, 0x0800);
    uint8_t *u = ip + 20, *b = u + 8, *o = b + 240;
    b[0] = 2; b[1] = 1; b[2] = 6;
    ph_write32(b + 4, xid); ph_write16(b + 10, flags & 0x8000);
    memcpy(b + 28, net->client_mac, 6); ph_write32(b + 236, 0x63825363);
    *o++ = 53; *o++ = 1; *o++ = *event;
    *o++ = 54; *o++ = 4; ph_write32(o, net->router); o += 4;
    if (*event != 6) {
        ph_write32(b + 16, net->client); ph_write32(b + 20, net->router);
        *o++ = 51; *o++ = 4; ph_write32(o, PH_LEASE); o += 4;
        *o++ = 1; *o++ = 4; ph_write32(o, net->mask); o += 4;
        *o++ = 3; *o++ = 4; ph_write32(o, net->router); o += 4;
        if (net->dns1 || net->dns2) {
            *o++ = 6; *o++ = (uint8_t)(net->dns1 && net->dns2 ? 8 : 4);
            if (net->dns1) { ph_write32(o, net->dns1); o += 4; }
            if (net->dns2) { ph_write32(o, net->dns2); o += 4; }
        }
        if (net->mtu >= 576 && net->mtu <= 1500) {
            *o++ = 26; *o++ = 2; ph_write16(o, net->mtu); o += 2;
        }
    }
    /* An explicit client identifier must be returned unchanged. Even the
     * longest option fits in a 576-byte IPv4 packet with both DNS servers. */
    if (id_length) {
        *o++ = 61; *o++ = id_length; memcpy(o, client_id, id_length); o += id_length;
    }
    *o++ = 255;
    uint32_t bytes = (uint32_t)(o - u);
    if (bytes < 308) bytes = 308;
    ph_write16(u, 67); ph_write16(u + 2, 68); ph_write16(u + 4, bytes);
    ip[0] = 0x45; ip[8] = 64; ip[9] = 17; ph_write16(ip + 2, 20 + bytes);
    ph_write32(ip + 12, net->router);
    ph_write32(ip + 16, *event == 5 && ciaddr == net->client ? ciaddr : 0xffffffffu);
    ph_set_checksums(ip, 20, bytes);
    return 34 + bytes;
}

static inline void ph_clear_lease(struct ph_gateway *g) {
    g->lease_until = 0;
    memset(g->flows, 0, sizeof(g->flows));
}
static inline void ph_link(struct ph_gateway *g, const struct ph_network *wan,
                           const uint8_t *ap, const uint8_t *peer) {
    ph_clear_lease(g);
    memset(&g->lan, 0, sizeof(g->lan)); g->wan = 0;
    if (!wan || !wan->client || !ap || !peer || (peer[0] & 1) || (ap[0] & 1) || !memcmp(ap, peer, 6)) return;
    g->wan = wan->client;
    g->lan.mask = 0xfffffff0u;
    /* Skip any /28 that would hide the cellular address or a carrier DNS. */
    uint32_t base = 0xac140a00u;
    while ((wan->client & g->lan.mask) == base || (wan->dns1 & g->lan.mask) == base ||
           (wan->dns2 & g->lan.mask) == base) base += 16;
    g->lan.router = base + 1; g->lan.client = base + 2;
    g->lan.dns1 = wan->dns1; g->lan.dns2 = wan->dns2; g->lan.mtu = wan->mtu;
    memcpy(g->lan.server_mac, ap, 6); memcpy(g->lan.client_mac, peer, 6);
}
static inline bool ph_leased(struct ph_gateway *g, uint64_t now) {
    if (g->lease_until && g->lease_until <= now) ph_clear_lease(g);
    return g->wan && g->lease_until > now;
}
static inline void ph_local_tx(struct ph_gateway *g, const uint8_t *ip, size_t h, size_t n, uint64_t now) {
    if (n < 8 || (ph_read16(ip + 6) & 0x1fff)) return;
    if (ip[9] != 6 && ip[9] != 17 && !(ip[9] == 1 && ip[h] == 8)) return;
    unsigned slot = ph_read16(ip + h + (ip[9] == 1 ? 4 : 0)) - (unsigned)PH_FIRST_PORT;
    if (slot < PH_FLOWS) {
        g->local_until[slot] = now + 7200;
        g->flows[slot].until = 0;
    }
}
static inline bool ph_transport(const uint8_t *ip, size_t h, size_t n, bool up) {
    const uint8_t *p = ip + h;
    if (n < 8 || !ip[8] || (ph_read16(ip + 6) & 0xbfff) || ph_checksum(ip, h, 0)) return false;
    if (ip[9] == 17) {
        if (ph_read16(p + 4) != n) return false;
        if (!ph_read16(p + 6)) return true;
    } else if (ip[9] == 6) {
        if (n < 20 || p[12] >> 4 < 5 || 4u * (p[12] >> 4) > n) return false;
    } else if (ip[9] != 1 || p[0] != (up ? 8 : 0) || p[1]) return false;
    return ph_l4_checksum(ip, h, n) == 0;
}
/* Do not advertise a TCP segment size larger than the IPv4 cellular link. */
static inline void ph_mss(uint8_t *tcp, uint32_t mtu) {
    if (!(tcp[13] & 2) || mtu < 576 || mtu > 1500) return;
    size_t end = (tcp[12] >> 4) * 4u;
    for (size_t i = 20; i < end; ) {
        uint8_t tag = tcp[i++];
        if (!tag) return;
        if (tag == 1) continue;
        if (i == end || tcp[i] < 2 || tcp[i] - 1u > end - i) return;
        if (tag == 2 && tcp[i] == 4 && ph_read16(tcp + i + 1) > mtu - 40)
            ph_write16(tcp + i + 1, mtu - 40);
        i += tcp[i] - 1u;
    }
}
static inline void ph_refresh(struct ph_flow *f, const uint8_t *p, uint64_t now) {
    unsigned ttl = f->protocol == 17 ? 120 : 30;
    if (f->protocol == 6) {
        /* A final ACK must not keep a closed TCP mapping for two hours. */
        if (p[13] & 5) f->closing = true;
        else if ((p[13] & 0x12) == 2) f->closing = false;
        ttl = f->closing ? 30 : (p[13] & 2) ? 120 : 7200;
    }
    f->until = now + ttl;
}
static inline struct ph_flow *ph_mapping(struct ph_gateway *g, uint8_t proto, uint32_t remote,
                                          uint16_t client, uint16_t port, uint64_t now) {
    struct ph_flow *free_slot = NULL;
    for (unsigned i = 0; i < PH_FLOWS; ++i) {
        unsigned j = (g->next + i) % PH_FLOWS;
        struct ph_flow *f = &g->flows[j];
        if (f->until > now) {
            if (f->protocol == proto && f->remote == remote && f->client_port == client &&
                f->remote_port == port) return f;
        } else if (!free_slot && g->local_until[j] <= now) free_slot = f;
    }
    if (!free_slot) return NULL;
    g->next = (unsigned)(free_slot - g->flows + 1) % PH_FLOWS;
    *free_slot = (struct ph_flow){ .protocol = proto, .remote = remote,
                                   .client_port = client, .remote_port = port };
    return free_slot;
}
/* The gateway returns an ICMP error for TTL and MTU problems so clients can
 * adapt without a permanent TCP/QUIC black hole. Include the original header. */
static inline size_t ph_icmp_error(const struct ph_network *net, uint8_t *frame,
                                    size_t h, bool mtu) {
    uint8_t *ip = frame + 14, *icmp = ip + 20;
    memmove(icmp + 8, ip, h + 8); memset(ip, 0, 28);
    ph_ether(net, frame, 0x0800);
    ip[0] = 0x45; ip[8] = 64; ip[9] = 1; ph_write16(ip + 2, 36 + (uint32_t)h);
    ph_write32(ip + 12, net->router); ph_write32(ip + 16, net->client);
    icmp[0] = mtu ? 3 : 11;
    if (mtu) { icmp[1] = 4; ph_write16(icmp + 6, net->mtu); }
    ph_set_checksums(ip, 20, h + 16);
    return 50 + h;
}

/* Route a complete frame from the authenticated station. A reply is an Ethernet
 * frame. A PH_UPLINK result is an IP datagram starting at frame + 14. */
static inline enum ph_action ph_from_client(struct ph_gateway *g, uint8_t *frame, size_t *len, uint64_t now) {
    struct ph_network *net = &g->lan;
    if (!g->wan || *len < 14 || *len > PH_FRAME || memcmp(frame + 6, net->client_mac, 6)) return PH_DROP;
    static const uint8_t all[6] = {255,255,255,255,255,255};
    bool unicast = !memcmp(frame, net->server_mac, 6);
    if (!unicast && memcmp(frame, all, 6)) return PH_DROP;
    uint16_t type = ph_read16(frame + 12);
    if (type == 0x0806) {
        *len = ph_arp(net, frame, *len, false);
        return *len ? PH_CLIENT : PH_DROP;
    }
    if (type != 0x0800) return PH_DROP;
    uint8_t *ip = frame + 14;
    size_t h = ph_ip_header(ip, *len - 14);
    if (!h) return PH_DROP;
    size_t total = ph_read16(ip + 2), n = total - h;
    uint32_t remote = ph_read32(ip + 16);
    if (ph_is_dhcp(ip, h, n)) {
        if (remote != 0xffffffffu && remote != net->router) return PH_DROP;
        (void)ph_leased(g, now); /* A late renewal starts without old mappings. */
        uint8_t event;
        *len = ph_dhcp(net, frame, *len, &event);
        if (event == 5) g->lease_until = now + PH_LEASE;
        else if (event == 4 || event == 7 || event == 6) ph_clear_lease(g);
        return *len ? PH_CLIENT : PH_DROP;
    }
    if (!unicast || !ph_leased(g, now) || ph_read32(ip + 12) != net->client ||
        !ph_transport(ip, h, n, true)) return PH_DROP;
    *len = 14 + total;
    uint8_t *p = ip + h;
    if (remote == net->router && ip[9] == 1) {
        ph_ether(net, frame, 0x0800);
        ph_write32(ip + 12, net->router); ph_write32(ip + 16, net->client);
        p[0] = 0; ip[8] = 64; ph_set_checksums(ip, h, n);
        return PH_CLIENT;
    }
    if (!ip[16] || ip[16] == 127 || ip[16] >= 224 || (ip[16] == 169 && ip[17] == 254) ||
        remote == g->wan || (remote & net->mask) == (net->router & net->mask)) return PH_DROP;
    if (ip[8] <= 1 || total > net->mtu) {
        *len = ph_icmp_error(net, frame, h, ip[8] > 1); return PH_CLIENT;
    }
    uint8_t *key = p + (ip[9] == 1 ? 4 : 0);
    struct ph_flow *flow = ph_mapping(g, ip[9], remote, ph_read16(key),
                                      ip[9] == 1 ? 0 : ph_read16(p + 2), now);
    if (!flow) return PH_DROP;
    ph_refresh(flow, p, now);
    ph_write16(key, PH_FIRST_PORT + (unsigned)(flow - g->flows));
    ph_write32(ip + 12, g->wan); --ip[8];
    if (ip[9] == 6) ph_mss(p, net->mtu);
    ph_set_checksums(ip, h, n);
    return PH_UPLINK;
}
/* A return packet must match the active lease, translated port, protocol,
 * remote address and remote port. Unrelated traffic belongs to the phone. */
static inline enum ph_action ph_from_modem(struct ph_gateway *g, uint8_t *frame, size_t len,
                                           uint64_t now) {
    if (!ph_leased(g, now) || len < 34 || len > PH_FRAME) return PH_HOST;
    uint8_t *ip = frame + 14;
    size_t h = ph_ip_header(ip, len - 14);
    if (!h || ph_read32(ip + 16) != g->wan || (ph_read16(ip + 6) & 0x1fff)) return PH_HOST;
    size_t n = ph_read16(ip + 2) - h;
    if (n < 8 || (ip[9] != 6 && ip[9] != 17 && !(ip[9] == 1 && ip[h] == 0))) return PH_HOST;
    uint8_t *p = ip + h, *key = p + (ip[9] == 1 ? 4 : 2);
    unsigned slot = ph_read16(key) - (unsigned)PH_FIRST_PORT;
    if (slot >= PH_FLOWS) return PH_HOST;
    struct ph_flow *f = &g->flows[slot];
    if (f->until <= now || f->protocol != ip[9] || f->remote != ph_read32(ip + 12) ||
        (ip[9] != 1 && f->remote_port != ph_read16(p))) return PH_HOST;
    if (ip[8] <= 1 || !ph_transport(ip, h, n, false)) return PH_DROP;
    ph_refresh(f, p, now);
    ph_ether(&g->lan, frame, 0x0800);
    ph_write16(key, f->client_port); ph_write32(ip + 16, g->lan.client); --ip[8];
    if (ip[9] == 6) ph_mss(p, g->lan.mtu);
    ph_set_checksums(ip, h, n);
    return PH_CLIENT;
}
#endif
