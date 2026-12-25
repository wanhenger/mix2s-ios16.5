/* Host-only replay of en1 + AP + IPA, using the same driver and packet code. */
#define POLARIS_CELL_HOST_TEST 1
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define HAKIOS_NET_FRAME_MAX 1514
#define LCK_GRP_DECLARE(name, label) int name
#define LCK_MTX_DECLARE(name, grp) int *name = grp
static int depth;
static void lck_mtx_lock(int **m) { assert(m && !depth); depth++; }
static void lck_mtx_unlock(int **m) { assert(m && depth == 1); depth--; }
static uint64_t seconds = 123;
static void clock_get_uptime(uint64_t *p) { *p = seconds; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *p) { *p = t * 1000000000u; }
typedef const uint8_t *mbuf_t;
static int mbuf_copydata(mbuf_t m, unsigned off, size_t n, void *p) { memcpy(p, m + off, n); return 0; }
struct hakios_net_link {
    const char *name; unsigned unit; uint8_t address[6]; bool wireless, up;
    bool (*transmit)(mbuf_t, size_t); unsigned (*poll)(void);
};
struct polaris_ipa_path {
    unsigned failure, diag_fault_bits, rx_ready, tx_ready, tx_posted, tx_completed, rx_bad;
};
static bool attach_ok, online, up;
static unsigned attach_count, polled, lost, tx, ap_tx, en1_tx;
static uint8_t modem[1514], ap_reply[1514], os_reply[1514], response[1514];
static size_t modem_size, ap_size, os_size, response_size;
static uint8_t response_mux = 1;
static bool hakios_net_attach(struct hakios_net_link *l) {
    assert(!depth && l->unit == 1 && !l->wireless && !l->up); ++attach_count; return attach_ok;
}
static void hakios_net_link_state_unit(unsigned u, bool enabled) { assert(!depth && u == 1); up = enabled; }
static void hakios_net_input_unit(unsigned u, const uint8_t *f, size_t n) {
    assert(!depth && u == 1 && n <= sizeof(os_reply)); ++en1_tx; os_size = n; memcpy(os_reply, f, n);
}
static int polaris_hotspot_tx(const unsigned char *f, unsigned long n) {
    assert(!depth && n <= sizeof(ap_reply)); ++ap_tx; ap_size = n; memcpy(ap_reply, f, n); return 0;
}
static void polaris_ipa_path_poll(struct polaris_ipa_path *p) { assert(depth == 1 && p); ++polled; }
static unsigned polaris_ipa_path_receive(struct polaris_ipa_path *p, void (*fn)(uint8_t,const uint8_t *,size_t)) {
    assert(depth == 1 && p); if (!response_size) return 0;
    fn(response_mux, response, response_size); memset(response, 0xa5, sizeof(response)); response_size = 0; return 1;
}
static bool polaris_ipa_path_transmit(struct polaris_ipa_path *p, uint8_t mux, const void *ip, size_t n) {
    assert(depth == 1 && p && mux == 1 && n <= 1500 && n >= 20);
    if (p->tx_posted - p->tx_completed >= 4) return false;
    ++p->tx_posted; ++tx; modem_size = n; memcpy(modem, ip, n); return true;
}
bool polaris_cell_online(void) { return online; }
void polaris_hotspot_lost_uplink(void) { assert(!depth); ++lost; }
/* Darwin uses unsigned long long for uint64_t. Suppress only its logging in this Linux harness. */
#define printf(...) ((void)0)
#include "hakios.polaris_cell.c"
#undef printf
static const uint8_t ap[6] = { 2, 0, 0, 0, 1, 1 }, peer[6] = { 2, 0, 0, 0, 1, 2 };
static const uint32_t wan = 0x64400701, remote = 0xc6336409;
static uint8_t frame[PH_FRAME];
static size_t packet(uint8_t *f, const uint8_t *dst, const uint8_t *src,
                     unsigned proto, uint32_t from, uint32_t to, uint16_t sport, uint16_t dport, size_t n) {
    assert(n >= 8 && n <= 1480);
    memset(f, 0, PH_FRAME); memcpy(f, dst, 6); memcpy(f + 6, src, 6); ph_write16(f + 12, 0x0800);
    uint8_t *ip = f + 14, *p = ip + 20;
    ip[0] = 0x45; ip[8] = 64; ip[9] = (uint8_t)proto; ph_write16(ip + 2, 20 + n);
    ph_write32(ip + 12, from); ph_write32(ip + 16, to);
    if (proto == 1) { p[0] = 8; ph_write16(p + 4, sport); }
    else {
        ph_write16(p, sport); ph_write16(p + 2, dport);
        if (proto == 17) ph_write16(p + 4, n);
        else { assert(n >= 24); p[12] = 0x60; p[13] = 2; p[20] = 2; p[21] = 4; ph_write16(p + 22, 1460); }
    }
    ph_set_checksums(ip, 20, n);
    return 34 + n;
}
static size_t dhcp(const uint8_t *mac, uint8_t type, uint32_t want, uint32_t server) {
    static const uint8_t all[] = {255,255,255,255,255,255};
    size_t n = packet(frame, all, mac, 17, 0, 0xffffffffu, 68, 67, 308);
    uint8_t *b = frame + 42, *o = b + 240;
    b[0] = 1; b[1] = 1; b[2] = 6; ph_write32(b + 4, 0x12345678); memcpy(b + 28, mac, 6);
    ph_write32(b + 236, 0x63825363);
    *o++ = 53; *o++ = 1; *o++ = type;
    if (want) { *o++ = 50; *o++ = 4; ph_write32(o, want); o += 4; }
    if (server) { *o++ = 54; *o++ = 4; ph_write32(o, server); o += 4; }
    *o = 255;
    ph_set_checksums(frame + 14, 20, 308);
    return n;
}
static void check_packet(const uint8_t *ip, size_t n) {
    assert(ph_read16(ip + 2) == n && !ph_checksum(ip, 20, 0) && !ph_l4_checksum(ip, 20, n - 20));
}
static void arp(const uint8_t *mac, uint32_t target) {
    memset(frame, 0, sizeof(frame)); memset(frame, 255, 6); memcpy(frame + 6, mac, 6);
    ph_write16(frame + 12, 0x0806); ph_write32(frame + 14, 0x00010800); ph_write32(frame + 18, 0x06040001);
    memcpy(frame + 22, mac, 6); ph_write32(frame + 38, target);
}
static void reply(uint8_t proto, uint16_t sport, uint16_t key, uint32_t source, size_t n) {
    packet(frame, ap, peer, proto, source, wan, proto == 1 ? key : sport, key, n);
    if (proto == 1) { frame[34] = 0; ph_set_checksums(frame + 14, 20, n); }
    response_size = n + 20; memcpy(response, frame + 14, response_size);
    assert(cell_link.poll());
}
static void lease(void) {
    size_t n = dhcp(peer, 3, hotspot.lan.client, hotspot.lan.router);
    polaris_hotspot_rx(frame, n);
    assert(hotspot.lease_until == seconds + PH_LEASE && ap_reply[284] == 5);
}
int main(void) {
    struct polaris_ipa_path path = { .rx_ready = 1, .tx_ready = 1 };
    polaris_cell_poll(&path); assert(polled == 1);
    assert(!polaris_cell_start(&path)); attach_ok = true;
    assert(polaris_cell_start(&path) && attach_count == 2);
    polaris_cell_poll(&path); assert(polled == 1);
    online = true; hakios_cell_session(true, wan, 0, 0, 0x09090909, 0x01010101, 1420);
    assert(up && session.router == wan + 1);
    size_t n = dhcp(cell_mac, 1, 0, 0);
    assert(cell_link.transmit(frame, n) && os_size == 342 && en1_tx == 1 && os_reply[284] == 2);
    check_packet(os_reply + 14, os_size - 14); assert(ph_read32(os_reply + 58) == wan);
    /* Long client identifiers extend a reply beyond the traditional 300-byte
     * BOOTP minimum. Use the maximal legal TLV and check it survived in place. */
    n = dhcp(cell_mac, 3, wan, session.router);
    uint8_t *id = frame + 297;
    id[0] = 61; id[1] = 255;
    for (unsigned j = 0; j < 255; ++j) id[2 + j] = (uint8_t)(1 + j);
    id[257] = 255;
    n = 555;
    ph_write16(frame + 16, n - 14); ph_write16(frame + 38, n - 34);
    ph_set_checksums(frame + 14, 20, n - 34);
    assert(cell_link.transmit(frame, n) && os_size == 581 && os_reply[284] == 5);
    assert(!memcmp(os_reply + 323, id, 258)); check_packet(os_reply + 14, os_size - 14);
    n = packet(frame, router_mac, cell_mac, 17, wan, remote, 53201, 444, 1480);
    assert(cell_link.transmit(frame, n) && !tx && os_size == 70 && os_reply[34] == 3 && os_reply[35] == 4);
    assert(ph_read16(os_reply + 40) == 1420 && ph_read32(os_reply + 30) == wan);
    check_packet(os_reply + 14, os_size - 14);
    arp(cell_mac, session.router); assert(cell_link.transmit(frame, 42) && os_size == 42);
    assert(!memcmp(os_reply, cell_mac, 6) && !memcmp(os_reply + 6, router_mac, 6));
    polaris_hotspot_link(ap, peer);
    uint32_t client = hotspot.lan.client, router = hotspot.lan.router;
    assert(client == 0xac140a02 && router == client - 1);
    n = packet(frame, ap, peer, 17, client, remote, 51001, 53, 13);
    polaris_hotspot_rx(frame, n); assert(!tx && !ap_tx);
    n = dhcp(peer, 1, 0, 0);
    for (size_t cut = 0; cut < n; ++cut) polaris_hotspot_rx(frame, cut);
    assert(!ap_tx); polaris_hotspot_rx(frame, n);
    assert(ap_tx == 1 && ap_size == 342 && ap_reply[284] == 2 && ph_read32(ap_reply + 58) == client);
    check_packet(ap_reply + 14, 328);
    assert(ph_read32(ap_reply + 46) == 0x12345678 && !memcmp(ap_reply, peer, 6));
    assert(ph_read32(ap_reply + 311) == 0x09090909 && ph_read32(ap_reply + 315) == 0x01010101);
    assert(ph_read16(ap_reply + 321) == 1420);
    n = dhcp(peer, 3, client, router + 8); polaris_hotspot_rx(frame, n); assert(ap_tx == 1);
    n = dhcp(peer, 3, client + 1, router); polaris_hotspot_rx(frame, n); assert(ap_reply[284] == 6 && !hotspot.lease_until);
    n = dhcp(peer, 3, client, router); frame[286] = 255; ph_set_checksums(frame + 14, 20, 308);
    polaris_hotspot_rx(frame, n); assert(!hotspot.lease_until);
    lease();
    arp(peer, router); polaris_hotspot_rx(frame, 42); assert(ap_size == 42 && ph_read32(ap_reply + 28) == router);
    unsigned before = ap_tx; arp(peer, client); polaris_hotspot_rx(frame, 42); assert(ap_tx == before);
    /* A phone socket owns its port even if it is in our pool. */
    n = packet(frame, router_mac, cell_mac, 17, wan, remote, PH_FIRST_PORT, 53, 13);
    assert(cell_link.transmit(frame, n + 10) && modem_size == n - 14 && tx == 1);
    n = packet(frame, ap, peer, 17, client, remote, 51001, 53, 13);
    polaris_hotspot_rx(frame, n); assert(tx == 2 && modem_size == 33);
    uint16_t udpkey = ph_read16(modem + 20);
    assert(udpkey == PH_FIRST_PORT + 1 && ph_read32(modem + 12) == wan && modem[8] == 63);
    check_packet(modem, modem_size);
    /* Independent network-byte-order checksum vector, odd-length UDP. */
    assert(ph_read16(modem + 10) == 0xe64e && ph_read16(modem + 26) == 0xcddf);
    polaris_hotspot_rx(frame, n); assert(tx == 3 && ph_read16(modem + 20) == udpkey);
    frame[6] ^= 2; polaris_hotspot_rx(frame, n); assert(tx == 3); frame[6] ^= 2;
    frame[40] ^= 1; polaris_hotspot_rx(frame, n); assert(tx == 3); frame[40] ^= 1;
    frame[20] = 0x20; ph_set_ip_checksum(frame + 14, 20); polaris_hotspot_rx(frame, n); assert(tx == 3);
    reply(17, 53, udpkey, remote + 1, 13); assert(ap_tx == before && os_size == 47);
    reply(17, 63, udpkey, remote, 13); assert(ap_tx == before);
    response_mux = 2; unsigned host_before = en1_tx; reply(17, 53, udpkey, remote, 13);
    assert(en1_tx == host_before && ap_tx == before); response_mux = 1;
    reply(17, 53, udpkey, remote, 13); assert(ap_tx == before + 1 && ap_size == 47);
    assert(ph_read32(ap_reply + 30) == client && ph_read16(ap_reply + 36) == 51001 && ap_reply[22] == 63);
    check_packet(ap_reply + 14, 33);
    path.tx_completed = path.tx_posted;
    n = packet(frame, ap, peer, 6, client, remote, 51234, 443, 24);
    polaris_hotspot_rx(frame, n); assert(tx == 4 && ph_read16(modem + 42) == 1380);
    uint16_t tcpkey = ph_read16(modem + 20); check_packet(modem, 44);
    reply(6, 443, tcpkey, remote, 24); assert(ph_read16(ap_reply + 36) == 51234 && ph_read16(ap_reply + 56) == 1380);
    check_packet(ap_reply + 14, 44);
    struct ph_flow *tcp = &hotspot.flows[tcpkey - PH_FIRST_PORT];
    uint8_t flags[20] = {0};
    flags[13] = 0x11; ph_refresh(tcp, flags, seconds);
    flags[13] = 0x10; ph_refresh(tcp, flags, seconds + 1);
    assert(tcp->closing && tcp->until == seconds + 31);
    n = packet(frame, ap, peer, 1, client, remote, 222, 0, 9);
    polaris_hotspot_rx(frame, n); assert(tx == 5); check_packet(modem, 29);
    reply(1, 0, ph_read16(modem + 24), remote, 9);
    assert(!ap_reply[34] && ph_read16(ap_reply + 38) == 222); check_packet(ap_reply + 14, 29);
    n = packet(frame, ap, peer, 1, client, router, 333, 0, 9);
    polaris_hotspot_rx(frame, n); assert(!ap_reply[34] && ph_read16(ap_reply + 38) == 333);
    n = packet(frame, ap, peer, 17, client, remote, 55111, 443, 1450);
    polaris_hotspot_rx(frame, n); assert(ap_reply[34] == 3 && ap_reply[35] == 4 && ph_read16(ap_reply + 40) == 1420);
    check_packet(ap_reply + 14, ap_size - 14);
    n = packet(frame, ap, peer, 17, client, remote, 55111, 443, 13);
    frame[22] = 1; ph_set_ip_checksum(frame + 14, 20); polaris_hotspot_rx(frame, n);
    assert(ap_reply[34] == 11 && tx == 5);
    seconds += 121; before = ap_tx; reply(17, 53, udpkey, remote, 13); assert(before == ap_tx);
    n = dhcp(peer, 7, client, router); polaris_hotspot_rx(frame, n); assert(!hotspot.lease_until);
    lease();
    n = packet(frame, ap, peer, 17, client, remote, 55111, 443, 13);
    path.tx_posted = path.tx_completed + 4; polaris_hotspot_rx(frame, n); assert(queued == 1);
    polaris_hotspot_link(NULL, NULL); path.tx_completed = path.tx_posted; cell_link.poll();
    assert(!queued && tx == 5 && !hotspot.wan && !hotspot.lease_until && !lost);
    polaris_hotspot_link(ap, peer); lease(); seconds += PH_LEASE;
    n = packet(frame, ap, peer, 17, client, remote, 55111, 443, 13);
    polaris_hotspot_rx(frame, n); assert(!hotspot.lease_until && tx == 5);
    lease(); online = false;
    n = packet(frame, ap, peer, 17, client, remote, 55111, 443, 13);
    polaris_hotspot_rx(frame, n); assert(tx == 5);
    hakios_cell_session(false, 0, 0, 0, 0, 0, 0); assert(!up && lost == 1 && !hotspot.wan && !queued);
    polaris_cell_stop(); assert(lost == 1 && !polaris_path);
    polaris_cell_poll(&path); assert(polled == 2 && depth == 0);
    assert(polaris_cell_start(&path) && attach_count == 2);
    online = true; hakios_cell_session(true, 0xac140a0b, 0, 0, 0xac140a16, 0, 1500);
    polaris_hotspot_link(ap, peer); assert(hotspot.lan.router == 0xac140a21);
    lease();
    n = packet(frame, ap, peer, 17, hotspot.lan.client, remote, 61230, 53, 13);
    /* IPv4 UDP checksum zero is legal on input. The translated buffer gets
     * a newly generated checksum even when the original omitted it. */
    ph_write16(frame + 40, 0);
    polaris_hotspot_rx(frame, n);
    assert(ph_read16(modem + 26)); check_packet(modem, 33);
    struct ph_flow *late = &hotspot.flows[ph_read16(modem + 20) - PH_FIRST_PORT];
    assert(late->until); seconds += PH_LEASE; lease(); assert(!late->until);
    before = lost;
    hakios_cell_session(true, 0x644007ff, 0, 0, 0, 0, 1500);
    assert(lost == before + 1 && up && !hotspot.wan && !hotspot.lease_until);
    assert((session.client | session.mask) != 0xffffffffu && (session.client & ~session.mask));
    hakios_cell_session(true, 0x64400800, 0, 0, 0, 0, 1500);
    assert((session.client | session.mask) != 0xffffffffu && (session.client & ~session.mask));
    puts("PASS en1, AP DHCP + ARP, ICMP, UDP, TCP/MSS, endpoint matching, MTU, TTL, expiry, lock and shutdown replay");
}
