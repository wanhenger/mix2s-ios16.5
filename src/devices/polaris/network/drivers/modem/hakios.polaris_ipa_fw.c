/* Original polaris IPA3.5.1 firmware only. No GSI channel/IPA table setup,
 * SMMU writes, AP-ready message, modem reset or persistent storage access.
 * PAS metadata is kept separately from the load span in the original 64K
 * firmware carveout. Both are outside XNU's managed physical window.
 */
#include "polaris_ipa_fw.h"
extern uintptr_t ml_io_map_unmappable(uintptr_t,size_t,unsigned);
extern void ml_io_unmap(uintptr_t,size_t);
extern void delay_for_interval(uint32_t,uint32_t);
extern uint64_t gPhysBase,gPhysSize;
#ifdef POLARIS_IPA_FW_HOST_TEST
extern int32_t ipa_smc(uint32_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t *);
extern void ipa_fw_barrier(void);
#else
static void ipa_fw_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static int32_t ipa_smc(uint32_t command,uint64_t arguments,uint64_t first,uint64_t second,uint64_t third,uint64_t *answer) {
    /* Native SMCCC ABI, not a call to a compiler-specialized private function. */
    for(unsigned busy=0;busy<10;busy++) {
        uint64_t session=0;
        bool retry_busy=false;
        for(unsigned interrupted=0;interrupted<100;interrupted++) {
            register uint64_t x0 __asm__("x0")=interrupted?1u:0x42000200u|command;
            register uint64_t x1 __asm__("x1")=arguments;
            register uint64_t x2 __asm__("x2")=first;
            register uint64_t x3 __asm__("x3")=second;
            register uint64_t x4 __asm__("x4")=third;
            register uint64_t x5 __asm__("x5")=0;
            register uint64_t x6 __asm__("x6")=session;
            register uint64_t x7 __asm__("x7")=0;
            __asm__ volatile("smc #0" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7) : :
                "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory");
            session=x6;
            if((int32_t)x0==1) continue;
            *answer=x1;
            if((int32_t)x0!=-12) return (int32_t)x0;
            retry_busy=true;
            break;
        }
        /* Never restart an interrupted operation as a fresh PAS request. */
        if(!retry_busy) return -1;
        delay_for_interval(10000,1000);
    }
    return -12;
}
#endif
#define FW_PHYS 0x8c400000u
#define FW_BYTES 0x10000u
#define FW_SPAN 0x5000u
#define FW_META 0xc000u
static bool fw_layout(const struct polaris_ipa_image *image) {
    if(!image || !image->metadata || image->metadata_bytes!=6812) return false;
    const uint8_t *m=image->metadata;
    if(ipa_u32(m)!=0x464c457f || ipa_u32(m+4)!=0x00010101 || ipa_u16(m+16)!=2 || ipa_u16(m+18)!=164 ||
       ipa_u32(m+28)!=52 || ipa_u16(m+40)!=52 || ipa_u16(m+42)!=32 || ipa_u16(m+44)!=5) return false;
    const uint32_t positions[3]={0,0x4000,0x4080},iram[3]={0x1e08000,0x1e5e000,0x1e5e080};
    const uint32_t files[3]={14528,128,320},memory[3]={0x4000,0x80,0x140};
    for(unsigned i=0;i<3;i++) {
        const uint8_t *p=m+52+(i+2)*32;
        if(!image->segment[i] || image->segment_bytes[i]!=files[i] || ipa_u32(p)!=1 || ipa_u32(p+8)!=iram[i] ||
           ipa_u32(p+12)!=positions[i] || ipa_u32(p+16)!=files[i] || ipa_u32(p+20)!=memory[i] || ipa_u32(p+24)!=0x08000007) return false;
    }
    return true;
}
static bool fw_call(struct polaris_ipa_state *state,const char *label,unsigned cmd,uint64_t arguments,uint64_t a,uint64_t b,uint64_t c) {
    uint64_t answer=~0ull;
    polaris_ipa_event(label,cmd,(uint32_t)a,(uint32_t)b,(uint32_t)c);
    int32_t result=ipa_smc(cmd,arguments,a,b,c,&answer);
    state->smc_status=(uint32_t)result;state->smc_answer=(uint32_t)answer;
    polaris_ipa_event("pas-result",cmd,(uint32_t)result,(uint32_t)answer,(uint32_t)(answer>>32));
    return result==0 && answer==0;
}
bool polaris_ipa_firmware_start(struct polaris_ipa_state *state,const struct polaris_ipa_image *image) {
    if(!state || state->firmware_attempted || !state->clock_on || state->clock_off || state->clock_timeout ||
       state->shared_mem!=0x400 || !fw_layout(image)) return false;
    state->firmware_attempted=1;
    /* Strict physical gate: the entire original carveout must precede XNU RAM.
     * Do not interpret pmap_valid_page() as an allocation/ownership test. */
    polaris_ipa_event("fw-memory-gate",(uint32_t)gPhysBase,(uint32_t)(gPhysBase>>32),(uint32_t)gPhysSize,(uint32_t)(gPhysSize>>32));
    if(gPhysBase<(uint64_t)FW_PHYS+FW_BYTES || !gPhysSize || gPhysBase+gPhysSize<gPhysBase) return false;
    uintptr_t mapping=ml_io_map_unmappable(FW_PHYS,FW_BYTES,6);
    if(!mapping) return false;
    volatile uint8_t *bytes=(volatile uint8_t *)mapping;
    for(size_t i=0;i<image->metadata_bytes;i++) bytes[FW_META+i]=image->metadata[i];
    ipa_fw_barrier();
    for(size_t i=0;i<image->metadata_bytes;i++) if(bytes[FW_META+i]!=image->metadata[i]) {
        ml_io_unmap(mapping,FW_BYTES);return false;
    }
    bool ok=fw_call(state,"pas-metadata",1,2u|(2u<<6),15,FW_PHYS+FW_META,0);
    if(!ok) { ml_io_unmap(mapping,FW_BYTES);return false; }
    state->metadata_accepted=state->fw_requires_clock=1;
    ok=fw_call(state,"pas-memory",2,3,15,FW_PHYS,FW_SPAN);
    if(!ok) { ml_io_unmap(mapping,FW_BYTES);return false; }
    state->memory_accepted=1;
    for(unsigned i=0;i<FW_SPAN;i++) bytes[i]=0;
    const uint32_t positions[3]={0,0x4000,0x4080};
    for(unsigned i=0;i<3;i++) for(size_t j=0;j<image->segment_bytes[i];j++) bytes[positions[i]+j]=image->segment[i][j];
    ipa_fw_barrier();
    for(unsigned i=0;i<3;i++) for(size_t j=0;j<image->segment_bytes[i];j++) if(bytes[positions[i]+j]!=image->segment[i][j]) {
        ml_io_unmap(mapping,FW_BYTES);return false;
    }
    /* No access to staging after AUTH: TrustZone may protect the source. */
    ml_io_unmap(mapping,FW_BYTES);state->auth_attempted=1;
    ok=fw_call(state,"pas-auth-start",5,1,15,0,0);
    state->firmware_started=ok;
    return ok;
}
void polaris_ipa_firmware_stop(struct polaris_ipa_state *state) {
    if(!state || !state->fw_requires_clock) return;
    if(fw_call(state,"pas-shutdown",6,1,15,0,0)) {
        state->firmware_stopped=1;state->fw_requires_clock=0;
    }
    /* On shutdown failure retain the core-clock vote until the loader resets. */
}
