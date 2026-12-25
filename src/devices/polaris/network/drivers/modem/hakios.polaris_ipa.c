/* This revision enables the real IPA core clock, then reads registers only.
 * No PAS call, IPA/GSI/SMMU write, ready message or firmware execution yet.
 * Clock: upstream SDM845 rpmhcc/IP0, 75 MHz, command-db units in kHz.
 * RSC ABI/offsets: the running SDM845 Wi-Fi owner, shared lock and TCS 1.
 */
#include "polaris_ipa.h"
extern uintptr_t ml_io_map_unmappable(uintptr_t,size_t,unsigned);
extern void ml_io_unmap(uintptr_t,size_t);
extern void delay_for_interval(uint32_t,uint32_t);
extern void lck_mtx_lock(void *);
extern void lck_mtx_unlock(void *);
extern char hakios_rsc_lock[],wsmmu_lock[];
#ifdef POLARIS_IPA_HOST_TEST
extern uint32_t ipa_read(uintptr_t);
extern void ipa_write(uintptr_t,uint32_t);
extern void ipa_barrier(void);
#else
static uint32_t ipa_read(uintptr_t address) { return *(volatile uint32_t *)address; }
static void ipa_write(uintptr_t address,uint32_t value) { *(volatile uint32_t *)address=value; }
static void ipa_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
#endif
#define DB_PHYS 0x85fe0000u
#define DB_SIZE 0x20000u
#define RSC_PHYS 0x179e0000u
#define RSC_SIZE 0x10000u
#define TCS_BASE 0xd00u
#define TCS (TCS_BASE+672u)
static uintptr_t ipa_map(uintptr_t physical,size_t bytes) { return ml_io_map_unmappable(physical,bytes,7); }
static bool ipa_vote(bool on,struct polaris_ipa_state *state) {
    struct polaris_bcm bcm;
    uintptr_t db=ipa_map(DB_PHYS,DB_SIZE);
    if(!db) return false;
    bool known=polaris_bcm_find((const uint8_t *)db,DB_SIZE,"IP0",&bcm);
    ml_io_unmap(db,DB_SIZE);
    /* Fail closed on an unexpected board/database; captured original IP0 is 40 kHz, width 8. */
    if(!known || bcm.address!=0x500a4u || bcm.unit!=40 || bcm.width!=8 || bcm.vcd!=7) {
        polaris_ipa_event("clock-db-rejected",0,0,0,0);return false;
    }
    uintptr_t rsc=ipa_map(RSC_PHYS,RSC_SIZE);
    if(!rsc) return false;
    lck_mtx_lock(hakios_rsc_lock);
    uintptr_t tcs=rsc+TCS;
    uint32_t control=ipa_read(tcs+0x14),enabled=ipa_read(tcs+0x1c);
    if(enabled || (control&(1u<<24)) || !ipa_read(tcs+0x18)) {
        polaris_ipa_event("clock-tcs-busy",control,enabled,0,0);
        lck_mtx_unlock(hakios_rsc_lock);ml_io_unmap(rsc,RSC_SIZE);return false;
    }
    uint32_t vote=(1u<<30)|(on?(1u<<29)|(75000u/bcm.unit):0);
    polaris_ipa_event("clock-request",on,bcm.address,vote,bcm.unit);
    ipa_write(rsc+TCS_BASE+0x08,2);
    ipa_write(tcs+0x30,(1u<<16)|(1u<<8)|8);
    ipa_write(tcs+0x34,bcm.address);ipa_write(tcs+0x38,vote);
    ipa_write(tcs+0x10,1);ipa_write(tcs+0x1c,1);ipa_barrier();
    ipa_write(tcs+0x14,control&~(1u<<24));
    ipa_write(tcs+0x14,(control&~(1u<<24))|(1u<<16));
    ipa_write(tcs+0x14,control|(1u<<16)|(1u<<24));ipa_barrier();
    uint32_t irq=0,status=0;unsigned us;
    for(us=0;us<200000;us+=10) {
        irq=ipa_read(rsc+TCS_BASE+0x04);status=ipa_read(tcs+0x3c);
        /* The running SDM845 owner polls COMPL: this TCS's IRQ is not enabled.
         * Include TCS idle so an outstanding command cannot be reclaimed. */
        if((status&(1u<<16)) && ipa_read(tcs+0x18)) break;
        delay_for_interval(10,1000);
    }
    bool done=us<200000;
    if(done) {
        ipa_write(rsc+TCS_BASE+0x08,2);ipa_write(tcs+0x14,control);ipa_write(tcs+0x1c,enabled);ipa_barrier();
    } else {
        /* Do not clear/reuse an outstanding hardware transaction. */
        state->clock_timeout=1;
    }
    polaris_ipa_event("clock-completion",on,done,status,irq);
    lck_mtx_unlock(hakios_rsc_lock);ml_io_unmap(rsc,RSC_SIZE);return done;
}
static void ipa_smmu_survey(struct polaris_ipa_state *state) {
    uintptr_t smmu=ipa_map(0x15000000u,0x4000);
    if(!smmu) return;
    lck_mtx_lock(wsmmu_lock);
    uint32_t scr0=ipa_read(smmu),idr0=ipa_read(smmu+0x20),idr1=ipa_read(smmu+0x24);
    state->smmu_scr0=scr0;
    polaris_ipa_event("smmu-shape",scr0,idr0,idr1,0);
    unsigned count=idr0&255;bool wide=(scr0&(1u<<3))!=0;
    for(unsigned i=0;i<count && i<256;i++) {
        uint32_t smr=ipa_read(smmu+0x800+4*i),s2cr=ipa_read(smmu+0xc00+4*i);
        if(!(wide?s2cr&(1u<<10):smr>>31)) continue;
        uint32_t id=smr&(wide?0xffffu:0x7fffu),mask=(smr>>16)&(wide?0xffffu:0x7fffu);
        for(unsigned sid=0x720;sid<=0x722;sid++) if(!((id^sid)&~mask)) {
            state->smmu_matches++;
            polaris_ipa_event("smmu-stream",sid,i,smr,s2cr);
        }
    }
    lck_mtx_unlock(wsmmu_lock);ml_io_unmap(smmu,0x4000);
}
void polaris_ipa_probe(struct polaris_ipa_state *state) {
    state->attempted=1;
    ipa_smmu_survey(state);
    if(!ipa_vote(true,state)) return;
    state->clock_on=1;delay_for_interval(1000,1000);
    /* IPA3.5.1 registers start at 1e40000; 1e00000 is the subsystem base.
     * 0x54 SHARED_MEM_SIZE is read-only, fields in 8-byte units. */
    uintptr_t regs=ipa_map(0x01e40000u,0x4000);
    if(!regs) return;
    polaris_ipa_event("register-read-begin",0x01e40054u,0,0,0);
    state->shared_mem=ipa_read(regs+0x54);
    polaris_ipa_event("register-read",state->shared_mem,8*(state->shared_mem>>16),8*(state->shared_mem&0xffff),0);
    ml_io_unmap(regs,0x4000);
}
void polaris_ipa_stop(struct polaris_ipa_state *state) {
    if(state->clock_on && !state->clock_off && !state->clock_timeout && !state->fw_requires_clock) state->clock_off=ipa_vote(false,state);
}
