/* Polaris PM8998 RTC. The counter is not UTC: Android keeps a separate offset.
 * Read only the RTC peripheral via the SDM845 v5 arbiter observer. Never change
 * RTC, alarms, PON, or Android's offset. Register layout: qpnp-rtc.c and the
 * attached Polaris DT: SID 0, 0x6000, type 7/subtype 1.
 */
#ifndef POLARIS_RTC_H
#define POLARIS_RTC_H
#include <stdint.h>
#include <stddef.h>
struct polaris_rtc_calibration { uint64_t magic, rtc, utc; };
#define POLARIS_RTC_MAGIC 0x31435452ULL
#ifdef POLARIS_RTC_TEST
extern uint32_t pr_read32(uintptr_t);
extern void pr_write32(uintptr_t,uint32_t);
extern uint64_t pr_ticks(void), pr_frequency(void);
#else
static uint32_t pr_read32(uintptr_t a) { return *(volatile uint32_t *)a; }
static void pr_write32(uintptr_t a,uint32_t v) { *(volatile uint32_t *)a=v; __asm__ volatile("dsb sy" ::: "memory"); }
static uint64_t pr_ticks(void) { uint64_t v; __asm__ volatile("isb; mrs %0, cntvct_el0":"=r"(v)); return v; }
static uint64_t pr_frequency(void) { uint64_t v; __asm__ volatile("mrs %0, cntfrq_el0":"=r"(v)); return v; }
#endif
static int pr_transfer(uintptr_t window,unsigned reg,unsigned count,uint32_t *value)
{
    uint64_t frequency=pr_frequency(),start=pr_ticks();
    if (!frequency || !count || count>4 || reg+count>256) return 0;
    pr_write32(window,(1u<<27)|(reg<<4)|(count-1));
    /* An iteration bound also prevents a broken/frozen generic timer hanging boot. */
    for (unsigned i=0;i<20000;i++) {
        uint32_t status=pr_read32(window+8);
        if (status&1) {
            if (status&14) return 0;
            *value=pr_read32(window+0x18);
            return 1;
        }
        if (pr_ticks()-start>frequency/500) break;
    }
    return 0;
}
static uint64_t polaris_rtc_epoch(const struct polaris_rtc_calibration *cal,uint32_t *raw)
{
    if (cal->magic!=POLARIS_RTC_MAGIC || !cal->rtc || cal->rtc>UINT32_MAX ||
        cal->utc<1704067200ULL || cal->utc>=4102444800ULL) return 0;
    uint32_t version=pr_read32(0x0c440000),channels=pr_read32(0x0c440004)&0x7ff;
    if (version<0x50000000 || version>=0x60000000 || !channels || channels>512) return 0;
    unsigned chosen=512;
    for (unsigned i=0;i<channels;i++) {
        uint32_t map=pr_read32(0x0c440900+4*i);
        if (((map>>8)&0xfff)==0x060) {
            chosen=i;
            if ((pr_read32(0x0c40a700+4*i)&7)==0) break;
        }
    }
    if (chosen==512) return 0;
    uintptr_t window=0x0e600000+0x80*chosen;
    uint32_t id,control,first,second;
    if (!pr_transfer(window,4,2,&id) || (id&0xffff)!=0x0107 ||
        !pr_transfer(window,0x46,1,&control) || !(control&0x80)) return 0;
    /* Two complete reads avoid a torn 32-bit value at a byte carry. Retry only
     * a bounded number of times; a plausible epoch must never mask a bus error. */
    for (unsigned i=0;i<3;i++) {
        if (!pr_transfer(window,0x48,4,&first) || !pr_transfer(window,0x48,4,&second)) return 0;
        if (second>=first && second-first<=1) {
            if (second<cal->rtc) return 0; /* counter reset/battery loss */
            uint64_t utc=cal->utc+second-cal->rtc;
            if (utc>=4102444800ULL) return 0;
            *raw=second;
            return utc;
        }
    }
    return 0;
}
#endif
