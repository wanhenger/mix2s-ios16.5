/* Exercise the AP's actual beacon, association and data frame helpers. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ap_wire.h"

static void test_templates(void)
{
    uint8_t b[160], p[160], name[32], addr[6] = {2,4,6,8,10,12};
    memset(name, 'A', sizeof(name));
    for (unsigned i = 1; i <= 32; i++) {
        unsigned tim = 0;
        unsigned bn = ap_advertisement(b,sizeof(b),addr,name,i,6,&tim);
        unsigned pn = ap_advertisement(p,sizeof(p),addr,name,i,6,NULL);
        assert(bn == pn + 6 && bn <= sizeof(b) && b[0] == 0x80 && p[0] == 0x50);
        assert((b[34] & 0x10) && (p[34] & 0x10));
        assert(tim == i + 51 && b[tim] == 5 && b[tim + 1] == 4 && b[tim + 3] == 1);
        assert(!memcmp(b+10,addr,6) && !memcmp(b+16,addr,6));
        assert(!memcmp(b+tim+6,p+tim,pn-tim));
        assert(ap_association_rsn(p+36,pn-36,name,i));
        assert(!ap_association_rsn(p+36,pn-36,name,i-1));
        for (unsigned n=0; n < pn - 36; n++) (void)ap_association_rsn(p+36,n,name,i);
        assert(!ap_association_rsn(p+36,tim-36,name,i)); /* no RSN */
    }
    assert(!ap_advertisement(p,sizeof(p),addr,name,0,6,NULL));
    assert(!ap_advertisement(p,sizeof(p),addr,name,33,6,NULL));
    assert(!ap_advertisement(p,sizeof(p),addr,name,6,0,NULL));
    assert(!ap_advertisement(p,sizeof(p),addr,name,6,12,NULL));
    assert(!ap_advertisement(p,99,addr,name,6,6,NULL));
    uint8_t ie[22]; memcpy(ie,ap_rsn,22);
    assert(ap_accept_rsn(ie,22));
    ie[13] = 2; assert(!ap_accept_rsn(ie,22)); /* TKIP */
    ie[13] = 4; ie[19] = 8; assert(!ap_accept_rsn(ie,22)); /* SAE */
    ie[19] = 2; ie[20] = 0x40; assert(!ap_accept_rsn(ie,22)); /* PMF required */
    ie[20] = 0x80; assert(ap_accept_rsn(ie,22)); /* PMF capable */
}

static void test_association(void)
{
    /* One SSID, one basic rate and exactly one complete RSN element. */
    const uint8_t name[] = {'a', 'p'};
    uint8_t ies[64] = {0, 2, 'a', 'p', 1, 1, 0x82};
    const unsigned n = 7 + sizeof(ap_rsn);
    memcpy(ies + 7, ap_rsn, sizeof(ap_rsn));
    assert(ap_association_rsn(ies, n, name, sizeof(name)) == ies + 7);
    for (unsigned i = 0; i < n; ++i)
        assert(!ap_association_rsn(ies, i, name, sizeof(name)));
    memcpy(ies + n, ap_rsn, sizeof(ap_rsn));
    assert(!ap_association_rsn(ies, n + sizeof(ap_rsn), name, sizeof(name)));
    memcpy(ies + n, ies, 4);
    assert(!ap_association_rsn(ies, n + 4, name, sizeof(name)));
    ies[4] = 42;
    assert(!ap_association_rsn(ies, n, name, sizeof(name)));
}

static void test_data(void)
{
    const uint8_t ap[6] = {2,1,2,3,4,5}, peer[6] = {2,6,7,8,9,10};
    uint8_t eth[1514], data[1532];
    memset(eth,0x51,sizeof(eth));
    memcpy(eth,peer,6); memcpy(eth+6,ap,6); eth[12] = 8; eth[13] = 0;
    for (unsigned n = 0; n < 14; ++n)
        assert(!ap_from_ds(data,sizeof(data),ap,eth,n,1));
    assert(!ap_from_ds(data,sizeof(data),ap,eth,sizeof(eth),0));
    assert(!ap_from_ds(data,sizeof(data)-1,ap,eth,sizeof(eth),1));
    assert(ap_from_ds(data,sizeof(data),ap,eth,sizeof(eth),1)==sizeof(data));
    assert(data[0]==8 && data[1]==0x42 && !memcmp(data+4,peer,6));
    assert(!memcmp(data+10,ap,6) && !memcmp(data+16,ap,6));
    assert(!memcmp(data+24,"\xaa\xaa\x03\0\0\0",6) && !memcmp(data+30,eth+12,1502));
    eth[12]=0x88; eth[13]=0x8e;
    assert(!ap_from_ds(data,sizeof(data),ap,eth,sizeof(eth),1));
    assert(ap_from_ds(data,sizeof(data),ap,eth,sizeof(eth),0)==sizeof(data));
    assert(data[1]==2);
}

int main(void) {
    test_templates();
    test_association();
    test_data();
    puts("PASS WPA2 beacon and probe templates, RSN admission and FromDS encapsulation");
    return 0;
}
