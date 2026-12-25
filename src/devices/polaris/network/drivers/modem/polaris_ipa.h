/* SDM845 only: bounded command-database lookup and IPA clock survey. */
#ifndef POLARIS_IPA_H
#define POLARIS_IPA_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
struct polaris_bcm { uint32_t address, unit; uint16_t width; uint8_t vcd; };
static inline uint32_t ipa_u32(const uint8_t *p) {
    return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static inline uint16_t ipa_u16(const uint8_t *p) { return (uint16_t)(p[0]|(uint16_t)p[1]<<8); }
static inline bool ipa_range(size_t size,size_t at,size_t length) { return at<=size && length<=size-at; }
static inline bool polaris_bcm_find(const uint8_t *db,size_t size,const char *name,struct polaris_bcm *out) {
    if(!db || !name || !out || size<144 || db[4]!=0xdb || db[5]!=0x30 || db[6]!=3 || db[7]!=12) return false;
    char id[8]={0};unsigned length=0,found=0;
    while(name[length] && length<sizeof(id)) { id[length]=name[length];length++; }
    if(!length || length==sizeof(id)) return false;
    struct polaris_bcm value={0};
    for(unsigned s=0;s<8;s++) {
        const uint8_t *slave=db+8+16*s;
        if(ipa_u16(slave)!=5) continue; /* BCM slave, not ARC/VRM. */
        size_t headers=144u+ipa_u16(slave+2),aux=144u+ipa_u16(slave+4);
        unsigned count=ipa_u16(slave+6);
        if(count>512 || !ipa_range(size,headers,(size_t)count*24)) return false;
        for(unsigned i=0;i<count;i++) {
            const uint8_t *entry=db+headers+24*i;
            bool same=true;for(unsigned j=0;j<8;j++) if(entry[j]!=(uint8_t)id[j]) same=false;
            if(!same) continue;
            size_t at=aux+ipa_u16(entry+22);unsigned bytes=ipa_u16(entry+20);
            if(++found!=1 || bytes!=8 || !ipa_range(size,at,bytes)) return false;
            value.address=ipa_u32(entry+16);value.unit=ipa_u32(db+at);
            value.width=ipa_u16(db+at+4);value.vcd=db[at+6];
            if((value.address&3) || ((value.address>>16)&7)!=5 || !value.unit || !value.width || value.vcd>15) return false;
        }
    }
    if(found!=1) return false;
    *out=value;return true;
}
struct polaris_ipa_state {
    uint32_t attempted,clock_on,clock_off,clock_timeout,shared_mem,smmu_scr0,smmu_matches;
    uint32_t firmware_attempted,metadata_accepted,memory_accepted,auth_attempted,firmware_started,firmware_stopped,fw_requires_clock;
    uint32_t smc_status,smc_answer;
};
void polaris_ipa_probe(struct polaris_ipa_state *);
void polaris_ipa_stop(struct polaris_ipa_state *);
void polaris_ipa_event(const char *,uint32_t,uint32_t,uint32_t,uint32_t);
#endif
