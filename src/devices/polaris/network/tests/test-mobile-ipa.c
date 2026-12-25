/* Exercise the production ring, fault and QMAP decoders on synthetic DMA. */
#define POLARIS_IPA_PATH_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "hakios.polaris_ipa_path.c"

static struct polaris_ipa_path p;
static _Alignas(4096) uint8_t dma[DMA_SIZE];
static uint32_t gsi[0x20000/4],ipa[0x4000/4],cb[0x1000/4];
static unsigned delivered;
static uint32_t filter_address,filter_bytes,filter_reads;
static bool filter_known,filter_moved;
uint32_t path_read(uintptr_t at) { return *(uint32_t *)at; }
void path_write(uintptr_t at,uint32_t value) { *(uint32_t *)at=value; }
void path_barrier(void) {}
void FlushPoC_DcacheRegion(uintptr_t at,unsigned n) {
    assert(at>=p.dma && at+n<=p.dma+DMA_SIZE);
}
bool mi8_rproc_ipa_filter_info(uint32_t *pa,uint32_t *size) {
    ++filter_reads;
    *pa=filter_address+(filter_moved && filter_reads>1 ? 8 : 0);
    *size=filter_bytes;
    return filter_known;
}
void polaris_ipa_event(const char *s,uint32_t a,uint32_t b,uint32_t c,uint32_t d) {
    (void)s;(void)a;(void)b;(void)c;(void)d;
}
static void pointer(unsigned reg,unsigned offset) {
    uint64_t value=p.physical+offset;
    gsi[reg/4]=(uint32_t)value;gsi[reg/4+1]=(uint32_t)(value>>32);
}
static void reset(void) {
    memset(dma,0,sizeof(dma));memset(gsi,0,sizeof(gsi));
    memset(ipa,0,sizeof(ipa));memset(cb,0,sizeof(cb));delivered=0;
    filter_known=true;filter_moved=false;filter_reads=0;
    filter_address=0x860c1350;filter_bytes=8192;
    p=(struct polaris_ipa_path){
        .dma=(uintptr_t)dma,.gsi=(uintptr_t)gsi,.ipa=(uintptr_t)ipa,.cb=(uintptr_t)cb,
        .physical=0x10f190000ull,.rx_ready=1,.tx_ready=1,.tx_started=1,.tables_ready=1,
        .rx_started={1,1},.rx_posted={1,1},.smmu_ready=1,.smmu_owned=1
    };
    cb[0x58/4]=0x400;
    for(unsigned i=0;i<2;i++)pointer(rx_context(i,true)+16,rx_event(i));
    pointer(0x1d190,0xae00);ipa[(0x800+10*0x70+0x10)/4]=0x2800c4;
}
/* Walk the actual CB42 tables without mapping any host physical address. */
static uint64_t leaf(uint64_t address) {
    uint64_t *table=(uint64_t *)dma;
    for(unsigned shift=30;shift>12;shift-=9) {
        uint64_t entry=table[(address>>shift)&511];
        if(!entry)return 0;
        assert((entry&4095)==3);
        uint64_t offset=(entry&~4095ull)-p.physical;
        assert(offset<=FILTER_L2 || offset==FILTER_L3);
        table=(uint64_t *)(dma+offset);
    }
    return table[(address>>12)&511];
}
static void mapping_test(void) {
    const uint64_t normal=3ull|(1ull<<6)|(2ull<<8)|(1ull<<10)|(1ull<<11);
    const uint64_t ro=normal|(1ull<<7)|(3ull<<53);
    const uint64_t starts[]={0x109d10000ull,0x8bc10000ull,0x1000000000ull-DMA_SIZE};
    const uint32_t addresses[]={0x860c1350,0x860c1000,0x860c1ff8,0x861fd000};
    for(unsigned i=0;i<sizeof(starts)/sizeof(starts[0]);i++)
    for(unsigned j=0;j<sizeof(addresses)/sizeof(addresses[0]);j++) {
        reset();p.physical=starts[i];filter_address=addresses[j];
        assert(page_tables(&p) && !p.failure && filter_reads==2);
        assert(leaf(filter_address+0x30)==(((filter_address+0x30)&~4095u)|ro));
        assert(leaf(filter_address+8191)==(((filter_address+8191)&~4095u)|ro));
        for(uint32_t a=0x86000000u;a<0x86200000u;a+=4096) {
            bool needed=a+4096>filter_address && a<filter_address+8192;
            assert(leaf(a)==(needed?(a|ro):0));
        }
        for(unsigned off=0;off<DMA_SIZE;off+=4096) {
            bool data=off>=RING && off!=FILTER_L3;
            assert(leaf(p.physical+off)==(data?((p.physical+off)|normal):0));
        }
        assert(leaf(p.physical+VERIFY_MEM)==((p.physical+RING)|normal));
        assert(leaf(0x146bd000)==(0x146bd000ull|normal|8));
        assert(leaf(0x146be000)==(0x146be000ull|normal|8));
        assert(!leaf(0x146bc000) && !leaf(0x146bf000));
        memset(dma+VERIFY_MEM,0x5a,256);
        assert(leaf(filter_address)==((filter_address&~4095u)|ro));
        if((p.physical>>30)==2) {
            for(unsigned k=0;k<4096;k++)assert(!dma[FILTER_L2+k]);
        } else {
            /* Independent L2s must not introduce aliases under the other root. */
            assert(!leaf((p.physical&~0x3fffffffull)|(filter_address&0x3fffffffu)));
            assert(!leaf(0x80000000ull|((p.physical+RING)&0x3fffffffull)));
        }
    }
    for(unsigned i=0;i<10;i++) {
        reset();
        if(i==0)filter_known=false;
        if(i==1)filter_address=filter_bytes=0;
        if(i==2)filter_bytes=8191;
        if(i==3)filter_address=0x85fffff8;
        if(i==4)filter_address=0x861fd008;
        if(i==5)filter_address=0xfffffff8;
        if(i==6)filter_moved=true;
        if(i==7)filter_address++;
        if(i==8)p.physical=0x860c0000;
        if(i==9)p.physical=UINT64_MAX-0xffff;
        assert(!page_tables(&p) && p.failure==(i>=8?3u:23u));
        assert(!leaf(0x860c1380));
    }
    puts("PASS CB42 SMEM497 bounded read-only pages, shared and separate L2, no DMA table aliases");
}
static void receive(uint8_t mux,const uint8_t *ip,size_t n) {
    assert(mux==1 && n==20 && ip[0]==0x45 && ip[3]==20);++delivered;
}
static unsigned inject(const uint8_t *bytes,size_t n,unsigned code) {
    unsigned slot=p.rx_completed[1]%16;
    struct path_event e={.transfer=p.physical+rx_ring(1)+slot*16,.length=(uint16_t)n,.code=code,.type=0x22,.channel=6};
    memcpy(dma+rx_buffer(1),bytes,n);memcpy(dma+rx_event(1)+16*slot,&e,sizeof(e));
    pointer(rx_context(1,true)+16,rx_event(1)+16*((slot+1)%16));
    return polaris_ipa_path_receive(&p,receive);
}
static void rx_test(void) {
    reset();
    assert(polaris_ipa_path_single_rx(&p));
    ipa[(0x800+10*0x70+0x24)/4]=1;assert(!polaris_ipa_path_single_rx(&p));
    ipa[(0x800+10*0x70+0x24)/4]=0;
    uint8_t bytes[128]={0,1,0,20,0x45,0,0,20};
    memcpy(bytes+24,bytes,24);
    assert(inject(bytes,48,2)==2 && p.rx_packets==2);
    bytes[25]=2;assert(inject(bytes,48,4)==1 && p.map_v4==1);
    bytes[25]=1;bytes[31]=21;assert(!inject(bytes,48,2) && p.rx_bad==1 && delivered==3);
    bytes[31]=20;assert(!inject(bytes,47,2) && p.rx_bad==2);
    bytes[24]=3;bytes[27]=23;assert(inject(bytes,51,2)==2);
    bytes[24]=63;assert(!inject(bytes,51,2));
    assert(!inject(bytes,24,3) && !inject(bytes,24,2));
    assert(inject(bytes,24,2)==1);
    for(unsigned i=0;i<32;i++)assert(inject(bytes,24,2)==1);
    assert(!p.failure && p.rx_packets==delivered);
    cb[0x58/4]|=2;assert(!inject(bytes,24,2) && p.diag_fault_bits);
    cb[0x58/4]=0x400;assert(!inject(bytes,24,2));
    puts("PASS RX10 mux isolation, whole aggregate validation, padding, fragments, ring wrap and SMMU faults");
}
static void complete(unsigned n,bool foreign) {
    for(unsigned i=0;i<n;i++) {
        unsigned slot=(p.tx_completed+i)%16;
        struct path_event e={.transfer=p.physical+0xac00+16*slot+(unsigned)foreign,.code=2,.type=0x22,.channel=3};
        memcpy(dma+0xae00+16*slot,&e,sizeof(e));
    }
    pointer(0x1d190,0xae00+16*((p.tx_completed+n)%16));
}
static void tx_test(void) {
    reset();
    uint8_t ip[1501]={0x45,0,0,21};
    assert(!polaris_ipa_path_transmit(&p,2,ip,21));
    assert(!polaris_ipa_path_transmit(&p,1,ip,1501));
    assert(!polaris_ipa_path_transmit(&p,1,ip,20));
    for(unsigned cycle=0;cycle<10;cycle++) {
        for(unsigned i=0;i<4;i++) {
            ip[20]=(uint8_t)i;
            assert(polaris_ipa_path_transmit(&p,1,ip,21));
            struct path_tre tre;
            memcpy(&tre,dma+0xac00+16*((p.tx_posted-1)%16),16);
            assert(tre.address==p.physical+0xe000+i*2048 && tre.opcode==25 && tre.flags==0x20600);
            assert(!memcmp(dma+0xe000+i*2048,(uint8_t[]){0,1,0,21},4));
            assert(!memcmp(dma+0xe004+i*2048,ip,21));
        }
        assert(!polaris_ipa_path_transmit(&p,1,ip,21));
        for(unsigned i=0;i<4;i++)assert(dma[0xe004+i*2048+20]==i);
        complete(4,false);assert(!polaris_ipa_path_receive(&p,receive));
        assert(p.tx_completed==p.tx_posted && !p.failure);
    }
    assert(polaris_ipa_path_transmit(&p,1,ip,21));
    complete(1,true);assert(!polaris_ipa_path_transmit(&p,1,ip,21) && p.failure==22);
    reset();assert(polaris_ipa_path_transmit(&p,1,ip,21));complete(1,false);
    gsi[0x1d194/4]++;assert(!polaris_ipa_path_transmit(&p,1,ip,21) && p.failure==22);
    reset();cb[0x58/4]=2;assert(!polaris_ipa_path_transmit(&p,1,ip,21));
    puts("PASS TX2 bounds, unpadded MAPv1, concurrent slots, completion ownership, high word and ring wrap");
}
int main(void) {mapping_test();rx_test();tx_test();return 0;}
