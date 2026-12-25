/* SDM845 IPA3.5.1/GSI1.x command path. Register layouts from Linux v6.6
 * reg/gsi_reg-v3.5.1.c, reg/ipa_reg-v3.5.1.c and the captured original DT.
 * CB42 can write only the data pages of our DMA allocation and IPA IMEM.
 * The modem's SMEM 497 filter table is shared with IPA read-only.
 */
#include "polaris_ipa_path.h"
#include "polaris_ims_qmap.h"
extern uintptr_t ml_io_map_unmappable(uintptr_t,size_t,unsigned);
extern void ml_io_unmap(uintptr_t,size_t);
extern void *IOMallocContiguous(size_t,size_t,uint64_t *);
extern void IOFreeContiguous(void *,size_t);
extern uint64_t kvtophys(uintptr_t);
extern void FlushPoC_DcacheRegion(uintptr_t,unsigned);
extern void lck_mtx_lock(void *);
extern void lck_mtx_unlock(void *);
extern char wsmmu_lock[];
extern void delay_for_interval(uint32_t,uint32_t);
extern bool mi8_rproc_ipa_filter_info(uint32_t *,uint32_t *);
#ifdef POLARIS_IPA_PATH_HOST_TEST
extern uint32_t path_read(uintptr_t);
extern void path_write(uintptr_t,uint32_t);
extern void path_barrier(void);
#else
static uint32_t path_read(uintptr_t p) { return *(volatile uint32_t *)p; }
static void path_write(uintptr_t p,uint32_t v) { *(volatile uint32_t *)p=v; }
static void path_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
#endif
#define DMA_SIZE 0x10000u
#define CB_ID 42u
#define SMR_FIRST 10u
#define CMD_CH 4u
#define CMD_EP 5u
#define CMD_EV 0u
#define SLOTS 32u
#define RING 0x6000u
#define EVENT_RING 0x6400u
#define PAYLOAD 0x6800u
#define TEST_WRITE 0x6900u
#define TEST_READ 0x6940u
#define SAVED_MEM 0x6980u
#define VERIFY_MEM 0x6a00u
#define FILTER_L2 0x5000u
#define FILTER_L3 0x7000u
#define FILTER_WINDOW 0x86000000u
#define FILTER_LIMIT 0x861ff000u /* The final SMEM page is the partition TOC. */
_Static_assert(FILTER_L2+4096==RING && SAVED_MEM+64<=VERIFY_MEM &&
               VERIFY_MEM+256<=FILTER_L3 && FILTER_L3+4096==0x8000,"IPA DMA layout");
#define TEST_OFFSET 0x1be0u /* inside modem scratch, before the UC ring's canary */
#define CH(n) (0x1c000u+0x80u*CMD_CH+4u*(n))
#define EV(n) (0x1d000u+0x80u*CMD_EV+4u*(n))
static void path_copy(void *to,const void *from,size_t n) { uint8_t *d=to;const uint8_t *s=from;while(n--) *d++=*s++; }
static void path_zero(void *to,size_t n) { uint8_t *d=to;while(n--) *d++=0; }
static void sync_range(uintptr_t p,unsigned n) { FlushPoC_DcacheRegion(p,n);path_barrier(); }
static uintptr_t map_regs(uintptr_t p,size_t n) { return ml_io_map_unmappable(p,n,7); }
static uint32_t gr(struct polaris_ipa_path *p,unsigned off) { return path_read(p->gsi+off); }
static void gw(struct polaris_ipa_path *p,unsigned off,uint32_t value) {
    path_write(off<0x1c000?p->gsi_inter+off-0xc000:p->gsi+off,value);path_barrier();
}
static void iw(struct polaris_ipa_path *p,unsigned off,uint32_t value) { path_write(p->ipa+off,value);path_barrier(); }
static uint32_t sr(struct polaris_ipa_path *p,unsigned off) { return path_read(p->smmu+off); }
static void sw(struct polaris_ipa_path *p,unsigned off,uint32_t value) { path_write(p->smmu+off,value);path_barrier(); }
static uint32_t cr(struct polaris_ipa_path *p,unsigned off) { return path_read(p->cb+off); }
/* Report only offsets in the two 16-slot rings. A stale high word, an
 * unaligned pointer or an out-of-ring pointer has no usable slot. */
static uint32_t rx_slot(const struct polaris_ipa_path *p,unsigned reg,unsigned offset) {
    uint64_t base=p->physical+offset;
    uint32_t lo=path_read(p->gsi+reg),hi=path_read(p->gsi+reg+4);
    uint64_t delta=(((uint64_t)hi<<32)|lo)-base;
    return delta<256 && !(delta&15)?(uint32_t)(delta>>4):0xffffffffu;
}
static void rx_report(const struct polaris_ipa_path *p) {
    polaris_ipa_event("path-rx10-map",p->rx_completed[1],p->map_skipped,p->map_invalid,p->map_frames);
    polaris_ipa_event("path-rx10-mux",p->map_commands,p->map_other,p->map_v4,p->map_v6);
    if(p->ipa && p->gsi && !p->failure && !p->diag_fault_bits) {
        polaris_ipa_event("path-rx10-state",(path_read(p->gsi+0x1c300)>>20)&15,
                          path_read(p->ipa+0xc60),path_read(p->ipa+0xca0),p->rx_posted[1]);
        polaris_ipa_event("path-rx10-ring",rx_slot(p,0x1c310,0xa600),rx_slot(p,0x1c318,0xa600),
                          rx_slot(p,0x1d110,0xaa00),rx_slot(p,0x1d118,0xaa00));
    }
}
/* Metadata only. Sample after setup and during the serialized RX poller.
 * Leave the SMMU fault latch, DMA mappings and all readiness gates intact. */
static void ipa_path_observe(struct polaris_ipa_path *p) {
    if(!p->cb || !p->smmu_owned || !p->smmu_ready || !p->tx_ready || !p->rx_ready ||
       p->cleaned || p->retained) return;
    uint32_t fsr=cr(p,0x58),faults=fsr&0xc00001feu;
    bool fresh=(faults&~p->diag_fault_bits)!=0;
    if(p->diag_samples!=0xffffffffu) p->diag_samples++;
    uint32_t sample=p->diag_samples;
    if(!faults && p->rx_started[1] && (sample==1 || sample==2 || sample==257 || sample==1025 || !(sample&4095)))
        rx_report(p);
    if(!fresh && sample!=1 && sample!=2 && sample!=65 && sample!=257 && sample!=1025) return;
    p->diag_fault_bits|=faults;
    polaris_ipa_event("path-cb42-sample",sample,fsr,p->rx_completed[0],p->rx_completed[1]);
    /* Bit 10 reads as one even when idle. Never print stale FAR/FSYNR. */
    if(fresh) {
        uint32_t low=cr(p,0x60),high=cr(p,0x64),syndrome=cr(p,0x68);
        polaris_ipa_event("path-cb42-fault",faults,low,high,syndrome);
    }
    uint32_t pa=0,bytes=0;
    bool known=mi8_rproc_ipa_filter_info(&pa,&bytes);
    if(!known || !pa) {
        polaris_ipa_event(known?"path-smem497-absent":"path-smem497-unknown",0,0,0,0);
        return;
    }
    /* This diagnostic reports directory metadata, never table contents. */
    uint32_t base=pa&~0xfffu,span=((pa-base)+bytes+0xfffu)&~0xfffu;
    polaris_ipa_event(bytes==8192?"path-smem497-present":"path-smem497-unexpected-size",pa,bytes,base,span);
}
static void cw(struct polaris_ipa_path *p,unsigned off,uint32_t value) { path_write(p->cb+off,value);path_barrier(); }
static bool tlb_sync(struct polaris_ipa_path *p) {
    cw(p,0x610,CB_ID);cw(p,0x7f0,1);
    for(unsigned t=0;t<1000;t++) { if(!(cr(p,0x7f4)&1)) return true;delay_for_interval(10,1000); }
    return false;
}
static const uint32_t cb_offsets[9]={0,0x10,0x20,0x24,0x28,0x2c,0x30,0x38,0x3c};
/* The first uplink on Polaris reads filter rules at item 497 + 0x30.
 * mi8_rproc_ipa_filter_info walks only the AP/modem partition and checks
 * both lists, including duplicates and unstable directory bounds. Refuse
 * a moving item, an unexpected size or an address outside reserved SMEM.
 * Build this mapping before enabling CB42, never in response to a fault. */
static bool filter_pages(struct polaris_ipa_path *p,uint64_t normal) {
    uint32_t pa=0,bytes=0,again=0,size=0;
    if(!mi8_rproc_ipa_filter_info(&pa,&bytes) || bytes!=8192 || (pa&7) ||
       pa<FILTER_WINDOW || pa>FILTER_LIMIT-8192 ||
       !mi8_rproc_ipa_filter_info(&again,&size) || again!=pa || size!=bytes)return false;
    uint64_t *root=(uint64_t *)p->dma;
    unsigned ri=pa>>30,li=(pa>>21)&511;
    bool shared=ri==(p->physical>>30);
    unsigned l2_offset=shared?0x1000:FILTER_L2;
    uint64_t *l2=(uint64_t *)(p->dma+l2_offset),*l3=(uint64_t *)(p->dma+FILTER_L3);
    uint64_t descriptor=(p->physical+l2_offset)|3;
    if(root[ri]!=(shared?descriptor:0) || l2[li])return false;
    uint32_t base=pa&~0xfffu,end=(pa+bytes+4095u)&~0xfffu;
    /* MAIR[0] is normal non-cacheable. AP[2:1]=11 allows reads only,
     * including in the two boundary pages. PXN and UXN forbid execution. */
    const uint64_t ro=normal|(1ull<<7)|(3ull<<53);
    for(uint32_t a=base;a<end;a+=4096) {
        unsigned slot=(a>>12)&511;
        if(l3[slot])return false;
        l3[slot]=a|ro;
    }
    l2[li]=(p->physical+FILTER_L3)|3;
    root[ri]=descriptor;
    polaris_ipa_event("path-smem497-ro",pa,bytes,base,end-base);
    return true;
}
static bool page_tables(struct polaris_ipa_path *p) {
    /* 39-bit input, 4K leaves. No DMA access to translation tables.
     * In particular the old verify scratch page now holds the filter L3. */
    if((p->physical&0xffff) || p->physical<0x80000000ull || p->physical>0x1000000000ull-DMA_SIZE ||
       (p->physical>>21)==(FILTER_WINDOW>>21)) {p->failure=3;return false;}
    uint64_t *root=(uint64_t *)p->dma,*ddr_l2=(uint64_t *)(p->dma+0x1000),*ddr_l3=(uint64_t *)(p->dma+0x2000);
    uint64_t *imem_l2=(uint64_t *)(p->dma+0x3000),*imem_l3=(uint64_t *)(p->dma+0x4000);
    root[p->physical>>30]=(p->physical+0x1000)|3;
    ddr_l2[(p->physical>>21)&511]=(p->physical+0x2000)|3;
    const uint64_t normal=3ull|(1ull<<6)|(2ull<<8)|(1ull<<10)|(1ull<<11);
    const uint64_t device=normal|(2ull<<2);
    for(unsigned offset=RING;offset<DMA_SIZE;offset+=4096) {
        if(offset==FILTER_L3)continue;
        uint64_t a=p->physical+offset;ddr_l3[(a>>12)&511]=a|normal;
    }
    root[0]=(p->physical+0x3000)|3;
    imem_l2[(0x146bd000u>>21)&511]=(p->physical+0x4000)|3;
    imem_l3[(0x146bd000u>>12)&511]=0x146bd000ull|device;
    imem_l3[(0x146be000u>>12)&511]=0x146be000ull|device;
    if(!filter_pages(p,normal)) {
        p->failure=23;
        polaris_ipa_event("path-smem497-rejected",p->failure,0,0,0);
        return false;
    }
    sync_range(p->dma,DMA_SIZE);return true;
}
static bool smmu_setup(struct polaris_ipa_path *p) {
    p->smmu=map_regs(0x15000000u,0x4000);
    uintptr_t cb_window=map_regs(0x15068000u,0x4000);
    if(cb_window) p->cb=cb_window+0x2000; /* CB42 in the CB40..43 16K page */
    if(!p->smmu || !p->cb) {p->failure=4;return false;}
    lck_mtx_lock(wsmmu_lock);
    bool ok=false;
    uint32_t scr0=sr(p,0),idr0=sr(p,0x20),idr1=sr(p,0x24);
    /* The exact shape already read on this phone; CB43/SMR8 audio and CB44
     * Wi-Fi are reserved even before their respective owner starts. */
    p->detail[0]=scr0;p->detail[1]=idr0;p->detail[2]=idr1;
    if(scr0!=0x00260406 || idr0!=0x4c017e4c || idr1!=0x5000002d) {p->failure=5;goto out;}
    for(unsigned i=0;i<(idr0&255);i++) {
        uint32_t smr=sr(p,0x800+4*i),s2cr=sr(p,0xc00+4*i);
        if(!(smr>>31)) continue;
        if((s2cr&0xff)==CB_ID || i==SMR_FIRST || i==SMR_FIRST+1) {
            p->failure=(s2cr&0xff)==CB_ID?7:6;p->detail[0]=i;p->detail[1]=smr;p->detail[2]=s2cr;goto out;
        }
        uint32_t id=smr&0x7fff,mask=(smr>>16)&0x7fff;
        if(!((id^0x720u)&~mask) || !((id^0x722u)&~mask)) {p->failure=8;p->detail[0]=i;p->detail[1]=smr;p->detail[2]=s2cr;goto out;}
    }
    if(cr(p,0)&1) {p->failure=9;p->detail[0]=cr(p,0);goto out;}
    for(unsigned i=0;i<9;i++) p->old_cb[i]=cr(p,cb_offsets[i]);
    p->old_cbar=sr(p,0x1000+4*CB_ID);p->old_cba2r=sr(p,0x1800+4*CB_ID);
    for(unsigned i=0;i<2;i++) {p->old_smr[i]=sr(p,0x800+4*(SMR_FIRST+i));p->old_s2cr[i]=sr(p,0xc00+4*(SMR_FIRST+i));}
    p->smmu_owned=1;
    cw(p,0,0);sw(p,0x1800+4*CB_ID,1);sw(p,0x1000+4*CB_ID,0x1f300);
    cw(p,0x10,0x38011);cw(p,0x30,0x803519); /* 36-bit output, 39-bit input, WBWA walks */
    uint64_t ttbr=p->physical|((uint64_t)CB_ID<<48);
    cw(p,0x20,(uint32_t)ttbr);cw(p,0x24,(uint32_t)(ttbr>>32));cw(p,0x28,0);cw(p,0x2c,0);
    cw(p,0x38,0xf404ff44);cw(p,0x3c,0);cw(p,0x58,0xc00001fe);
    if(!tlb_sync(p)) {p->failure=10;goto out;}
    /* This SDM845 CB reads bit12 as zero; the live r97 readback was 0x127.
     * Enable only the observed supported bits. */
    cw(p,0,0x127);
    if(cr(p,0)!=0x127 || cr(p,0x20)!=(uint32_t)ttbr || cr(p,0x24)!=(uint32_t)(ttbr>>32) ||
       cr(p,0x30)!=0x803519 || sr(p,0x1800+4*CB_ID)!=1 || sr(p,0x1000+4*CB_ID)!=0x1f300) {
        p->failure=11;p->detail[0]=cr(p,0);p->detail[1]=cr(p,0x20);p->detail[2]=cr(p,0x24);p->detail[3]=cr(p,0x30);goto out;
    }
    for(unsigned i=0;i<2;i++) {
        unsigned slot=SMR_FIRST+i,sid=i?0x722:0x720;
        sw(p,0xc00+4*slot,CB_ID);sw(p,0x800+4*slot,0x80000000u|sid);
        if(sr(p,0x800+4*slot)!=(0x80000000u|sid) || (sr(p,0xc00+4*slot)&0x300ff)!=CB_ID) {
            p->failure=12;p->detail[0]=slot;p->detail[1]=sr(p,0x800+4*slot);p->detail[2]=sr(p,0xc00+4*slot);goto out;
        }
    }
    p->smmu_ready=1;ok=true;
out:
    polaris_ipa_event("path-smmu",ok,CB_ID,SMR_FIRST,p->smmu_owned);
    lck_mtx_unlock(wsmmu_lock);return ok;
}
static unsigned channel_state(struct polaris_ipa_path *p,bool event) { return (gr(p,event?EV(0):CH(0))>>20)&15; }
static bool gsi_cmd(struct polaris_ipa_path *p,bool event,unsigned op,unsigned target) {
    gw(p,event?0x1f010:0x1f008,(op<<24)|(event?CMD_EV:CMD_CH));
    for(unsigned us=0;us<50000;us+=50) {
        if(channel_state(p,event)==target) {
            gw(p,event?0x1f0a4:0x1f0a0,1u<<(event?CMD_EV:CMD_CH));return true;
        }
        delay_for_interval(50,1000);
    }
    p->last_error=gr(p,0x1f200);
    p->failure=15;
    polaris_ipa_event("path-gsi-command-timeout",event,op,channel_state(p,event),p->last_error);return false;
}
static void ipa_config(struct polaris_ipa_path *p) {
    iw(p,0x1d0,0x3b);iw(p,0x74,0x48);iw(p,0x78,0xc8); /* SDM845 BCR, DDR/PCIe QSB limits */
    /* Full resource group limits from ipa_data-v3.5.1. */
    const uint32_t src01[5]={0x3f013f01,0x0a0a0a0a,0x0e0e0c0c,0x3f003f00,0x14140e0e};
    const uint32_t src23[5]={0x3f010000,0x08080000,0x08080000,0x3f003f00,0x0e0e0000};
    for(unsigned i=0;i<5;i++) { iw(p,0x400+0x20*i,src01[i]);iw(p,0x404+0x20*i,src23[i]); }
    iw(p,0x500,0x04040404);iw(p,0x504,0x00000303);iw(p,0x520,0x3f013f02);iw(p,0x524,0x00000201);
    unsigned ep=0x800+0x70*CMD_EP;
    iw(p,ep,2); /* delay until endpoint and GSI ring are both ready */
    iw(p,ep+8,0);iw(p,ep+0xc,0);iw(p,ep+0x10,0);iw(p,ep+0x14,0);
    iw(p,ep+0x20,3u|(9u<<4));iw(p,ep+0x24,0);iw(p,ep+0x34,0);iw(p,ep+0x38,1);iw(p,ep+0x3c,0);iw(p,ep+0x40,0);
}
static bool channel_setup(struct polaris_ipa_path *p) {
    uint32_t status=gr(p,0x1f000),params=gr(p,0x1f040);
    p->gsi_enabled=status&1;polaris_ipa_event("path-gsi-status",status,params,channel_state(p,false),channel_state(p,true));
    if(!p->gsi_enabled || ((params>>3)&31)<=CMD_CH || ((params>>8)&31)<=CMD_EV || channel_state(p,false) || channel_state(p,true)) {
        p->failure=14;p->detail[0]=status;p->detail[1]=params;p->detail[2]=channel_state(p,false);p->detail[3]=channel_state(p,true);return false;
    }
    /* Poll every source; no unhandled interrupt or MSI is enabled. */
    const unsigned masks[]={0xc020,0xc024,0x1f088,0x1f098,0x1f09c,0x1f0b8,0x1f108,0x1f120};
    for(unsigned i=0;i<sizeof(masks)/sizeof(masks[0]);i++) gw(p,masks[i],0);
    gw(p,0x1f180,1);gw(p,0x1f200,0);
    if(!gsi_cmd(p,true,0,1)) return false;p->event_allocated=1;
    gw(p,EV(0),0x10010002);gw(p,EV(1),SLOTS*16);gw(p,EV(2),(uint32_t)(p->physical+EVENT_RING));gw(p,EV(3),(uint32_t)(p->physical>>32));
    gw(p,EV(8),0x10020);for(unsigned i=9;i<=13;i++) gw(p,EV(i),0);
    gw(p,0x1e100,(uint32_t)(p->physical+EVENT_RING+(SLOTS-1)*16));
    if(!gsi_cmd(p,false,0,1)) return false;p->channel_allocated=1;
    gw(p,CH(0),0x1000000a);gw(p,CH(1),SLOTS*16);gw(p,CH(2),(uint32_t)(p->physical+RING));gw(p,CH(3),(uint32_t)(p->physical>>32));
    gw(p,CH(23),15);gw(p,CH(24),0);gw(p,CH(25),0);gw(p,CH(26),20u*16u<<16);gw(p,CH(27),(gr(p,CH(27))&0xffff)|(32u<<16));
    ipa_config(p);
    if(!gsi_cmd(p,false,1,2)) return false;p->channel_started=1;
    iw(p,0x800+0x70*CMD_EP,0);return true;
}
struct path_tre { uint64_t address;uint16_t opcode,reserved;uint32_t flags; };
struct path_event { uint64_t transfer;uint16_t length;uint8_t reserved,code;uint16_t reserved2;uint8_t type,channel; };
static bool immediate(struct polaris_ipa_path *p,unsigned opcode,const void *payload,size_t size) {
    if(size>64 || !size || p->next>=SLOTS-1 || (opcode!=0x13 && opcode!=9 && opcode!=3 && opcode!=4 && opcode!=7 && opcode!=8)) return false;
    path_copy((void *)(p->dma+PAYLOAD),payload,size);sync_range(p->dma+PAYLOAD,64);
    unsigned slot=p->next;struct path_tre tre={p->physical+PAYLOAD,(uint16_t)opcode,0,(3u<<16)|(1u<<9)|(1u<<10)};
    path_copy((void *)(p->dma+RING+slot*16),&tre,sizeof(tre));sync_range(p->dma+RING+slot*16,16);
    p->next++;p->commands++;gw(p,0x1e000+8*CMD_CH,(uint32_t)(p->physical+RING+p->next*16));
    for(unsigned us=0;us<200000;us+=100) {
        uint32_t rp=gr(p,EV(4)),base=(uint32_t)(p->physical+EVENT_RING);
        if(rp<base || rp>=base+SLOTS*16 || ((rp-base)&15)) break;
        unsigned index=(rp-base)/16;
        if(index!=p->event_next) {
            if(index!=(p->event_next+1)%SLOTS) break;
            struct path_event event;sync_range(p->dma+EVENT_RING+p->event_next*16,16);
            path_copy(&event,(void *)(p->dma+EVENT_RING+p->event_next*16),sizeof(event));
            p->event_next=index;p->events++;
            gw(p,0x1e100,(uint32_t)(p->physical+EVENT_RING+((index+SLOTS-1)%SLOTS)*16));
            p->last_error=gr(p,0x1f200);
            uint32_t faults=cr(p,0x58);
            p->last_transfer=event.transfer;p->event_code=event.code;p->event_channel=event.channel;p->event_type=event.type;
            p->fault_status=faults;p->fault_address=(uint64_t)cr(p,0x60)|((uint64_t)cr(p,0x64)<<32);p->fault_syndrome=cr(p,0x68);
            polaris_ipa_event("path-command-event",event.code,event.channel,p->last_error,faults);
            /* arm-smmu.h: MULTI/SS/UUT/ASF/TLBLKF/TLBMCF/EF/PF/AFF/TF.
             * Reserved bit10 reads as one here; FAR/FSYNR are not meaningful
             * unless a defined fault bit is set. Never mask a defined fault. */
            bool valid=event.transfer==p->physical+RING+slot*16 && event.channel==CMD_CH && !p->last_error && !(faults&0xc00001feu);
            if(!valid) p->failure=16;return valid;
        }
        delay_for_interval(100,1000);
    }
    p->last_error=gr(p,0x1f200);
    p->failure=16;
    p->fault_status=cr(p,0x58);p->fault_address=(uint64_t)cr(p,0x60)|((uint64_t)cr(p,0x64)<<32);p->fault_syndrome=cr(p,0x68);
    polaris_ipa_event("path-command-no-event",p->next,gr(p,EV(4)),p->last_error,cr(p,0x58));return false;
}
static bool memory_command(struct polaris_ipa_path *p,unsigned at,bool read,unsigned bytes,unsigned system) {
    if(!bytes || bytes>8192 || at>0x2000-bytes || system<RING || system>DMA_SIZE-bytes ||
       (system<FILTER_L3+4096 && system+bytes>FILTER_L3)) return false;
    struct {uint16_t clear,size,local,flags;uint64_t address;} payload={0,(uint16_t)bytes,(uint16_t)at,(uint16_t)(read?1:0),p->physical+system};
    return immediate(p,0x13,&payload,sizeof(payload));
}
static bool tables_setup(struct polaris_ipa_path *p) {
    /* Original SDM845 memory layout; filter endpoints 2,3,6 (not 4.11's 2,5,8). */
    const unsigned zero=0x8000,table=0xa000,verify=VERIFY_MEM;
    uint64_t *rules=(uint64_t *)(p->dma+table);rules[0]=0;rules[1]=((1ull<<2)|(1ull<<3)|(1ull<<6))<<1;
    for(unsigned i=0;i<15;i++) rules[2+i]=p->physical+table;
    sync_range(p->dma+zero,8192);sync_range(p->dma+table,256);
    struct {uint64_t address;uint32_t flags,reserved;} header={p->physical+zero,0x140u|(0x688u<<12),0};
    if(!immediate(p,9,&header,sizeof(header)) || !memory_command(p,0x7d0,false,0x200,zero) ||
       !memory_command(p,0x9d0,false,0x200,zero) || !memory_command(p,0xbd8,false,0x1024,zero)) return false;
    iw(p,0x1e8,0x7d0);
    const unsigned op[4]={7,8,3,4},hash[4]={0x488,0x588,0x288,0x388},plain[4]={0x508,0x608,0x308,0x408};
    for(unsigned i=0;i<4;i++) {
        unsigned bytes=i<2?120:32,source=table+(i<2?16:8);
        struct {uint64_t hash_address,flags,plain_address;} payload={p->physical+source,
            (uint64_t)bytes|((uint64_t)hash[i]<<12)|((uint64_t)bytes<<28)|((uint64_t)plain[i]<<40),p->physical+source};
        if(!immediate(p,op[i],&payload,sizeof(payload))) return false;
        for(unsigned copy=0;copy<2;copy++) {
            unsigned at=copy?plain[i]:hash[i];
            if(!memory_command(p,at,true,bytes,verify)) return false;
            sync_range(p->dma+verify,256);
            for(unsigned n=0;n<bytes;n++) if(*(uint8_t *)(p->dma+verify+n)!=*(uint8_t *)(p->dma+source+n)) {p->failure=18;return false;}
            p->table_regions_verified++;
        }
    }
    iw(p,0x90,0x1111);p->tables_ready=1;
    polaris_ipa_event("path-tables-verified",p->table_regions_verified,p->commands,p->events,0);return true;
}
static unsigned rx_c(unsigned i) { return i?6:5; }
static unsigned rx_ring(unsigned i) { return i?0xa600:0xa400; }
static unsigned rx_event(unsigned i) { return i?0xaa00:0xa800; }
static unsigned rx_buffer(unsigned i) { return i?0xc000:0xb000; }
static unsigned rx_bytes(unsigned i) { return i?8192:2048; }
static void rx_count(uint32_t *total,size_t add) {
    *total=add>0xffffffffu-*total?0xffffffffu:*total+(uint32_t)add;
}
/* One posted buffer per channel. Inspect RX10 before returning its TRE to
 * hardware. Never feed control RX9, error completions, overflow fragments
 * or stale bytes beyond event.length to the MAP parser. MAP v1 is the
 * current endpoint layout. These observations cannot open the WDS gate. */
/* The shared MAP decoder checks frame boundaries and the IMS mux. Validate
 * every Internet IP header too, before handing out even the first packet.
 * A callback owns the bytes only until it returns. */
static bool data_ipv4(const uint8_t *ip,size_t n) {
    return ip && n>=20 && n<=1500 && (ip[0]>>4)==4 && (ip[0]&15)>=5 &&
           (size_t)(ip[0]&15)*4<=n && ims_qmap_be16(ip+2)==n;
}
static bool data_map_walk(const uint8_t *p,size_t n,void (*receive)(uint8_t,const uint8_t *,size_t),unsigned *packets) {
    while(n) {
        if(n<4 || (p[0]&0x40))return false;
        size_t bytes=ims_qmap_be16(p+2),pad=p[0]&63;
        if(bytes>n-4 || bytes<=pad)return false;
        if(!(p[0]&0x80) && p[1]==1) {
            if(!data_ipv4(p+4,bytes-pad))return false;
            if(receive){receive(1,p+4,bytes-pad);++*packets;}
        }
        n-=4+bytes;p+=4+bytes;
    }
    return true;
}
static unsigned rx_observe_map(struct polaris_ipa_path *p,const struct path_event *event,
                               void (*receive)(uint8_t,const uint8_t *,size_t)) {
    unsigned packets=0;
    unsigned count=p->rx_completed[1];
    bool fragment=p->map_fragment!=0;
    if(event->code==3)p->map_fragment=1;
    else if(event->code==2 || event->code==4)p->map_fragment=0;
    if(!p->cb || !p->dma || !p->rx_started[1] || !p->smmu_owned || !p->smmu_ready ||
       !p->tx_ready || !p->tables_ready || p->failure || p->diag_fault_bits || fragment ||
       !event->length || (event->code!=2 && event->code!=4) ||
       (cr(p,0x58)&0xc00001feu) || gr(p,0x1f200)) {
        rx_count(&p->map_skipped,1);
    } else {
        uintptr_t buf=p->dma+rx_buffer(1);
        sync_range(buf,rx_bytes(1));
        struct ims_qmap_stats stats;
        if(!ims_qmap_parse((const uint8_t *)buf,event->length,1,&stats) ||
           !data_map_walk((const uint8_t *)buf,event->length,NULL,&packets)) {
            rx_count(&p->map_invalid,1);rx_count(&p->rx_bad,1);
        }
        else {
            if(receive && stats.other_mux) {
                (void)data_map_walk((const uint8_t *)buf,event->length,receive,&packets);
                rx_count(&p->rx_packets,packets);
            }
            rx_count(&p->map_frames,stats.frames);rx_count(&p->map_commands,stats.commands);
            rx_count(&p->map_other,stats.other_mux);rx_count(&p->map_v4,stats.ipv4);
            rx_count(&p->map_v6,stats.ipv6);rx_count(&p->map_bytes,stats.ip_bytes);
        }
    }
    if(count && !(count&(count-1))) {
        polaris_ipa_event("path-rx10-event",event->type,event->code,event->length,p->map_bytes);
        rx_report(p);
    }
    return packets;
}
static unsigned rx_context(unsigned i,bool event) { return event?0x1d000+0x80*(i+1):0x1c000+0x80*rx_c(i); }
static bool rx_command(struct polaris_ipa_path *p,unsigned i,bool event,unsigned op,unsigned wanted) {
    gw(p,event?0x1f010:0x1f008,(op<<24)|(event?i+1:rx_c(i)));
    for(unsigned t=0;t<1000;t++) {
        if(((gr(p,rx_context(i,event))>>20)&15)==wanted) return true;
        delay_for_interval(50,1000);
    }
    p->failure=19;return false;
}
static void rx_post(struct polaris_ipa_path *p,unsigned i) {
    unsigned slot=p->rx_posted[i]%16;
    /* Polaris ipa_dp posts receive TREs with IEOB + IEOT. BEI keeps
     * interrupts suppressed on our polled rings. No change to TX or CMD. */
    struct path_tre tre={p->physical+rx_buffer(i),(uint16_t)rx_bytes(i),0,(2u<<16)|(1u<<8)|(1u<<9)|(1u<<10)};
    sync_range(p->dma+rx_buffer(i),rx_bytes(i));
    path_copy((void *)(p->dma+rx_ring(i)+slot*16),&tre,sizeof(tre));sync_range(p->dma+rx_ring(i)+slot*16,16);
    p->rx_posted[i]++;gw(p,0x1e000+8*rx_c(i),(uint32_t)(p->physical+rx_ring(i)+(p->rx_posted[i]%16)*16));
}
static bool receive_setup(struct polaris_ipa_path *p) {
    for(unsigned i=0;i<2;i++) {
        unsigned ch=rx_context(i,false),ev=rx_context(i,true),ep=0x800+0x70*(i?10:9);
        if(((gr(p,ch)>>20)&15) || ((gr(p,ev)>>20)&15)) {p->failure=19;return false;}
        if(!rx_command(p,i,true,0,1)) return false;p->rx_events[i]=1;
        gw(p,ev,0x10010002);gw(p,ev+4,256);gw(p,ev+8,(uint32_t)(p->physical+rx_event(i)));gw(p,ev+12,(uint32_t)(p->physical>>32));
        gw(p,ev+32,0x10020);for(unsigned n=9;n<=13;n++) gw(p,ev+4*n,0);
        gw(p,0x1e100+8*(i+1),(uint32_t)(p->physical+rx_event(i)+15*16));
        if(!rx_command(p,i,false,0,1)) return false;p->rx_allocated[i]=1;
        gw(p,ch,0x10000002|((i+1)<<14));gw(p,ch+4,256);gw(p,ch+8,(uint32_t)(p->physical+rx_ring(i)));gw(p,ch+12,(uint32_t)(p->physical>>32));
        gw(p,ch+0x5c,0);gw(p,ch+0x60,0);gw(p,ch+0x64,0);gw(p,ch+0x68,128u<<16);gw(p,ch+0x6c,(gr(p,ch+0x6c)&0xffff)|(32u<<16));
        iw(p,ep,1);iw(p,ep+8,0);iw(p,ep+0x10,i?(4u|1u<<6|1u<<7|1u<<19|2u<<20):0);
        iw(p,ep+0x14,i?11:0);iw(p,ep+0x18,i?0xff000000:0);iw(p,ep+0x24,0);iw(p,ep+0x2c,0);iw(p,ep+0x38,1);iw(p,ep+0x40,0);
        if(!rx_command(p,i,false,1,2)) return false;p->rx_started[i]=1;
        iw(p,ep,0);rx_post(p,i);
    }
    p->rx_ready=1;return true;
}
static bool tx_command(struct polaris_ipa_path *p,bool event,unsigned op,unsigned wanted) {
    gw(p,event?0x1f010:0x1f008,(op<<24)|3);
    for(unsigned t=0;t<1000;t++) {
        if(((gr(p,(event?0x1d000:0x1c000)+3*0x80)>>20)&15)==wanted) return true;
        delay_for_interval(50,1000);
    }
    p->failure=21;return false;
}
static bool transmit_setup(struct polaris_ipa_path *p) {
    unsigned ch=0x1c000+3*0x80,ev=0x1d000+3*0x80,ep=0x800+2*0x70;
    if(((gr(p,ch)>>20)&15) || ((gr(p,ev)>>20)&15)) {p->failure=21;return false;}
    if(!tx_command(p,true,0,1)) return false;p->tx_event_allocated=1;
    gw(p,ev,0x10010002);gw(p,ev+4,256);gw(p,ev+8,(uint32_t)(p->physical+0xae00));gw(p,ev+12,(uint32_t)(p->physical>>32));
    gw(p,ev+32,0x10020);for(unsigned n=9;n<=13;n++) gw(p,ev+4*n,0);
    gw(p,0x1e100+3*8,(uint32_t)(p->physical+0xae00+15*16));
    if(!tx_command(p,false,0,1)) return false;p->tx_allocated=1;
    gw(p,ch,0x1000000a|(3u<<14));gw(p,ch+4,256);gw(p,ch+8,(uint32_t)(p->physical+0xac00));gw(p,ch+12,(uint32_t)(p->physical>>32));
    gw(p,ch+0x5c,0);gw(p,ch+0x60,0);gw(p,ch+0x64,0);gw(p,ch+0x68,128u<<16);gw(p,ch+0x6c,(gr(p,ch+0x6c)&0xffff)|(32u<<16));
    /* Both QMAP directions use big-endian packet lengths. */
    iw(p,ep,2);iw(p,ep+8,0);iw(p,ep+0xc,0);iw(p,ep+0x10,0x44);iw(p,ep+0x14,1);iw(p,ep+0x20,0);
    iw(p,ep+0x24,0x1a);iw(p,ep+0x34,0);iw(p,ep+0x38,1);iw(p,ep+0x3c,0x804);iw(p,ep+0x40,0);
    if(!tx_command(p,false,1,2)) return false;p->tx_started=1;iw(p,ep,0);
    p->tx_ready=1;ipa_path_observe(p);return true;
}
/* The 8 KiB tail of the reserved DMA window holds four separate TX buffers.
 * The 16-slot GSI rings wrap independently of those four payload buffers.
 * Only the cell driver's serialized RX/TX entry points reap completions. */
enum { DATA_TX_BASE=0xe000,DATA_TX_SLOT=2048,DATA_TX_COUNT=4 };
_Static_assert(DATA_TX_BASE+DATA_TX_COUNT*DATA_TX_SLOT<=DMA_SIZE,"TX window");
static bool tx_reap(struct polaris_ipa_path *p) {
    if(p->tx_completed==p->tx_posted)return true;
    unsigned slot=rx_slot(p,0x1d000+3*0x80+16,0xae00);
    if(slot>=16 || (slot+16-p->tx_event_next)%16>p->tx_posted-p->tx_completed)goto invalid;
    while(p->tx_event_next!=slot) {
        struct path_event event;
        uintptr_t entry=p->dma+0xae00+p->tx_event_next*16;
        sync_range(entry,16);path_copy(&event,(void *)entry,sizeof(event));
        if(event.channel!=3 || event.type!=0x22 || event.transfer!=p->physical+0xac00+(p->tx_completed%16)*16 ||
           (event.code!=1 && event.code!=2 && event.code!=4))goto invalid;
        ++p->tx_completed;p->tx_event_next=(p->tx_event_next+1)%16;
        gw(p,0x1e100+3*8,(uint32_t)(p->physical+0xae00+((p->tx_event_next+15)%16)*16));
    }
    return true;
invalid:
    p->failure=22;
    polaris_ipa_event("path-data-tx-invalid",slot,p->tx_event_next,p->tx_posted,p->tx_completed);
    return false;
}
bool polaris_ipa_path_single_rx(const struct polaris_ipa_path *p) {
    /* Verify the running RX10 endpoint itself, with aggregation and
     * checksum offload both disabled and a four-byte QMAP header. */
    if(!p || !p->ipa || !p->rx_started[1] || !p->rx_ready || !p->tx_ready ||
       p->cleaned || p->retained || p->failure || p->diag_fault_bits)return false;
    uintptr_t ep=p->ipa+0x800+0x70*10;
    return !(path_read(ep+0x24)&3) && !(path_read(ep+8)&6) && (path_read(ep+0x10)&63)==4;
}
bool polaris_ipa_path_transmit(struct polaris_ipa_path *p,uint8_t mux,const void *packet,size_t length) {
    if(!p || !p->tx_ready || !p->tx_started || !p->rx_ready || !p->dma || !p->cb || !p->gsi ||
       !p->tables_ready || !p->smmu_ready || !p->smmu_owned || p->cleaned || p->retained ||
       p->failure || p->diag_fault_bits || mux!=1 || !data_ipv4(packet,length) ||
       (cr(p,0x58)&0xc00001feu) || gr(p,0x1f200) || !tx_reap(p) ||
       p->tx_posted-p->tx_completed>=DATA_TX_COUNT)return false;
    unsigned offset=DATA_TX_BASE+(p->tx_posted%DATA_TX_COUNT)*DATA_TX_SLOT;
    uint8_t *buf=(uint8_t *)(p->dma+offset);
    buf[0]=0;buf[1]=1;buf[2]=(uint8_t)(length>>8);buf[3]=(uint8_t)length;
    path_copy(buf+4,packet,length);sync_range((uintptr_t)buf,(unsigned)length+4);
    uintptr_t entry=p->dma+0xac00+(p->tx_posted%16)*16;
    struct path_tre tre={p->physical+offset,(uint16_t)(length+4),0,(2u<<16)|(1u<<9)|(1u<<10)};
    path_copy((void *)entry,&tre,sizeof(tre));sync_range(entry,16);
    ++p->tx_posted;
    gw(p,0x1e000+3*8,(uint32_t)(p->physical+0xac00+(p->tx_posted%16)*16));
    return true;
}
unsigned polaris_ipa_path_receive(struct polaris_ipa_path *p,void (*receive)(uint8_t,const uint8_t *,size_t)) {
    if(!p || !p->rx_ready || p->cleaned || p->retained || p->failure)return 0;
    unsigned packets=0;
    ipa_path_observe(p);
    if(!tx_reap(p))return 0;
    for(unsigned i=0;i<2;i++) {
        uint32_t base=(uint32_t)(p->physical+rx_event(i)),rp=gr(p,rx_context(i,true)+16);
        if(rp<base || rp>=base+256 || ((rp-base)&15)) {p->failure=20;continue;}
        unsigned index=(rp-base)/16;
        if(index==p->rx_event_next[i]) continue;
        if(index!=(p->rx_event_next[i]+1)%16) {p->failure=20;continue;}
        struct path_event event;sync_range(p->dma+rx_event(i)+p->rx_event_next[i]*16,16);
        path_copy(&event,(void *)(p->dma+rx_event(i)+p->rx_event_next[i]*16),sizeof(event));
        if(event.type!=0x22 || event.channel!=rx_c(i) || event.transfer!=p->physical+rx_ring(i)+(p->rx_completed[i]%16)*16 || event.length>rx_bytes(i)) {p->failure=20;continue;}
        p->rx_completed[i]++;p->rx_event_next[i]=index;
        if(i==1)packets=rx_observe_map(p,&event,receive);
        gw(p,0x1e100+8*(i+1),(uint32_t)(p->physical+rx_event(i)+((index+15)%16)*16));
        rx_post(p,i);
    }
    return packets;
}
void polaris_ipa_path_poll(struct polaris_ipa_path *p) {
    (void)polaris_ipa_path_receive(p,NULL);
}
bool polaris_ipa_path_start(struct polaris_ipa_path *p,const struct polaris_ipa_state *hw) {
    if(!p || !hw || p->attempted || !hw->firmware_started || hw->firmware_stopped || !hw->clock_on || hw->clock_off || hw->shared_mem!=0x400) return false;
    /* Passing a physicalAddress output to this XNU API imposes a 32-bit mask.
     * Use its unrestricted contiguous allocation, then translate explicitly. */
    p->attempted=1;p->dma=(uintptr_t)IOMallocContiguous(DMA_SIZE,DMA_SIZE,NULL);
    if(p->dma) p->physical=kvtophys(p->dma);
    polaris_ipa_event("path-dma",p->dma!=0,(uint32_t)p->physical,(uint32_t)(p->physical>>32),DMA_SIZE);
    if(!p->dma) {p->failure=1;return false;}
    if(!p->physical || kvtophys(p->dma+DMA_SIZE-1)!=p->physical+DMA_SIZE-1) {p->failure=2;return false;}
    path_zero((void *)p->dma,DMA_SIZE);
    if(!page_tables(p) || !smmu_setup(p)) return false;
    p->ipa=map_regs(0x1e40000,0x4000);
    p->gsi_inter=map_regs(0x1e10000,0x4000);
    uintptr_t gsi_window=map_regs(0x1e04000+0x1c000,0x8000);
    if(gsi_window) p->gsi=gsi_window-0x1c000;
    /* Keep register offsets relative to original GSI base, map only the page-aligned tail. */
    if(!p->ipa || !p->gsi || !p->gsi_inter) {p->failure=13;return false;}
    if(!channel_setup(p)) return false;
    /* Save scratch bytes, write a pattern, read back, then restore original.
     * A matching event alone is not treated as proof of a DMA transfer. */
    if(!memory_command(p,TEST_OFFSET,true,16,SAVED_MEM)) return false;
    const uint8_t pattern[16]={0x49,0x50,0x41,0x33,0x35,0x31,0x2d,0x50,0x4f,0x4c,0x41,0x52,0x49,0x53,0xa5,0x5a};
    path_copy((void *)(p->dma+TEST_WRITE),pattern,16);sync_range(p->dma+TEST_WRITE,64);
    bool written=memory_command(p,TEST_OFFSET,false,16,TEST_WRITE);
    bool read=written && memory_command(p,TEST_OFFSET,true,16,TEST_READ);
    sync_range(p->dma+TEST_READ,64);bool same=read;
    for(unsigned i=0;i<16;i++) if(*(uint8_t *)(p->dma+TEST_READ+i)!=pattern[i]) same=false;
    sync_range(p->dma+SAVED_MEM,64);
    bool restored=memory_command(p,TEST_OFFSET,false,16,SAVED_MEM);
    p->roundtrip_ok=same && restored;if(!p->roundtrip_ok && !p->failure) p->failure=17;
    polaris_ipa_event("path-roundtrip",written,read,same,restored);
    return p->roundtrip_ok && tables_setup(p) && receive_setup(p) && transmit_setup(p);
}
void polaris_ipa_path_quiesce(struct polaris_ipa_path *p) {
    if(!p || !p->gsi || !p->smmu_ready) return;
    p->rx_ready=0;
    if(p->tx_started && tx_command(p,false,2,3)) p->tx_started=0;
    if(p->tx_allocated && !p->tx_started && tx_command(p,false,9,1) && tx_command(p,false,10,0)) p->tx_allocated=0;
    if(p->tx_event_allocated && !p->tx_allocated && tx_command(p,true,10,0)) p->tx_event_allocated=0;
    for(unsigned i=0;i<2;i++) {
        if(p->rx_started[i] && rx_command(p,i,false,2,3)) p->rx_started[i]=0;
        if(p->rx_allocated[i] && !p->rx_started[i] && rx_command(p,i,false,9,1) && rx_command(p,i,false,10,0)) p->rx_allocated[i]=0;
        if(p->rx_events[i] && !p->rx_allocated[i] && rx_command(p,i,true,10,0)) p->rx_events[i]=0;
    }
    if(p->channel_started) { if(!gsi_cmd(p,false,2,3)) return;p->channel_started=0; }
    if(p->channel_allocated) {
        if(!gsi_cmd(p,false,9,1) || !gsi_cmd(p,false,10,0)) return;p->channel_allocated=0;
    }
    if(p->event_allocated) { if(!gsi_cmd(p,true,10,0)) return;p->event_allocated=0; }
}
void polaris_ipa_path_release(struct polaris_ipa_path *p,bool firmware_off) {
    if(!p || p->cleaned || !p->attempted) return;
    /* Do not revoke translations or free DMA while firmware may use them. */
    if(!firmware_off) {p->retained=1;return;}
    if(p->smmu_owned) {
        lck_mtx_lock(wsmmu_lock);
        for(unsigned i=0;i<2;i++) sw(p,0x800+4*(SMR_FIRST+i),0);
        cw(p,0,0);
        if(!tlb_sync(p)) { p->retained=1;lck_mtx_unlock(wsmmu_lock);return; }
        for(unsigned i=1;i<9;i++) cw(p,cb_offsets[i],p->old_cb[i]);
        sw(p,0x1000+4*CB_ID,p->old_cbar);sw(p,0x1800+4*CB_ID,p->old_cba2r);cw(p,0,p->old_cb[0]);
        for(unsigned i=0;i<2;i++) {sw(p,0xc00+4*(SMR_FIRST+i),p->old_s2cr[i]);sw(p,0x800+4*(SMR_FIRST+i),p->old_smr[i]);}
        bool restored=true;
        p->restore_register=p->restore_expected=p->restore_actual=0;
        for(unsigned i=0;i<9;i++) if(cr(p,cb_offsets[i])!=p->old_cb[i]) {
            restored=false;p->restore_register=0x40000+CB_ID*4096+cb_offsets[i];p->restore_expected=p->old_cb[i];p->restore_actual=cr(p,cb_offsets[i]);
        }
        if(sr(p,0x1000+4*CB_ID)!=p->old_cbar) {restored=false;p->restore_register=0x1000+4*CB_ID;p->restore_expected=p->old_cbar;p->restore_actual=sr(p,p->restore_register);}
        if(sr(p,0x1800+4*CB_ID)!=p->old_cba2r) {restored=false;p->restore_register=0x1800+4*CB_ID;p->restore_expected=p->old_cba2r;p->restore_actual=sr(p,p->restore_register);}
        for(unsigned i=0;i<2;i++) {
            unsigned offsets[2]={0xc00+4*(SMR_FIRST+i),0x800+4*(SMR_FIRST+i)};
            uint32_t expected[2]={p->old_s2cr[i],p->old_smr[i]};
            for(unsigned j=0;j<2;j++) if(sr(p,offsets[j])!=expected[j]) {
                restored=false;p->restore_register=offsets[j];p->restore_expected=expected[j];p->restore_actual=sr(p,offsets[j]);
            }
        }
        if(!restored) {
            p->retained=1;lck_mtx_unlock(wsmmu_lock);
            polaris_ipa_event("path-restore-rejected",p->failure,CB_ID,SMR_FIRST,0);return;
        }
        lck_mtx_unlock(wsmmu_lock);p->smmu_owned=0;
    }
    if(p->gsi) ml_io_unmap(p->gsi+0x1c000,0x8000);
    if(p->gsi_inter) ml_io_unmap(p->gsi_inter,0x4000);
    if(p->ipa) ml_io_unmap(p->ipa,0x4000);
    if(p->cb) ml_io_unmap(p->cb-0x2000,0x4000);
    if(p->smmu) ml_io_unmap(p->smmu,0x4000);
    if(p->dma) IOFreeContiguous((void *)p->dma,DMA_SIZE);
    p->dma=p->smmu=p->cb=p->ipa=p->gsi=p->gsi_inter=0;p->cleaned=1;p->retained=0;
    polaris_ipa_event("path-released",p->roundtrip_ok,p->commands,p->events,p->last_error);
}
