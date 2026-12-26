/* Integer-only Polaris demand policy; OPP values describe requests, not clocks. */
#ifndef POLARIS_INTERACTIVE_POLICY_H
#define POLARIS_INTERACTIVE_POLICY_H
static inline unsigned interactive_capacity(unsigned busy, unsigned requested, unsigned maximum)
{
    if (!maximum || requested > maximum || busy >= 85) return 100;
    return (unsigned)(((unsigned long long)busy * requested + maximum - 1) / maximum);
}
static inline unsigned interactive_load(unsigned previous, unsigned measured)
{
    if (measured > 100) measured = 100;
    if (measured >= 70 && measured > previous) return measured;
    return measured > previous ? (previous + measured + 1) / 2 :
        (previous * 3 + measured) / 4;
}
static inline unsigned interactive_floor(unsigned normal, unsigned idle, unsigned load,
    int recent, int asleep)
{
    (void)load;
    if (asleep) return 0;
    /* Measured demand selects the frequency above idle. Do not restore the
     * interactive floor simply because lowering the clock raised busy time. */
    return recent ? normal : idle;
}
static inline int interactive_background(int priority, int base, int limit, int bound, int no_smt)
{
    return priority < limit && base < limit && !bound && !no_smt;
}
#endif

/* Scene classification is serialized by the existing governor worker. */
#ifndef POLARIS_SCENE_FREQUENCY_H
#define POLARIS_SCENE_FREQUENCY_H
#include <stdint.h>
enum scene_mode { SCENE_IDLE, SCENE_NORMAL, SCENE_HEAVY, SCENE_WARM, SCENE_SLEEP, SCENE_FAULT };
struct scene_policy {
    uint64_t high_since, low_since, idle_since;
    unsigned heavy, warm, idle;
};
static inline unsigned scene_update(struct scene_policy *p,uint64_t ms,
    unsigned big,unsigned little,int temperature,int asleep,int recent,int fault)
{
    unsigned busy=big>little?big:little;
    if(fault || asleep) {
        p->high_since=p->low_since=p->idle_since=0;
        p->heavy=p->idle=0;
        return fault?SCENE_FAULT:SCENE_SLEEP;
    }
    if(temperature>=65000)p->warm=1;
    else if(temperature>=-40000 && temperature<=60000)p->warm=0;
    if(busy>=85) {
        if(!p->high_since)p->high_since=ms;
        if(ms-p->high_since>=300)p->heavy=1;
        p->low_since=0;
    } else {
        p->high_since=0;
        if(busy<=55) {
            if(!p->low_since)p->low_since=ms;
            if(ms-p->low_since>=600)p->heavy=0;
        } else p->low_since=0;
    }
    if(!recent && busy<=20) {
        if(!p->idle_since)p->idle_since=ms;
        if(ms-p->idle_since>=800)p->idle=1;
    } else if(recent || busy>35) {
        p->idle_since=0;p->idle=0;
    }
    if(p->warm)return SCENE_WARM;
    if(p->heavy)return SCENE_HEAVY;
    return p->idle?SCENE_IDLE:SCENE_NORMAL;
}
static inline unsigned scene_limit_khz(unsigned mode,unsigned cluster,unsigned maximum)
{
    unsigned limit=maximum;
    if(mode==SCENE_IDLE)limit=cluster?1200000:600000;
    else if(mode==SCENE_NORMAL)limit=cluster?2400000:1400000;
    else if(mode==SCENE_WARM)limit=cluster?2000000:1200000;
    /* Sleeping removes interactive floors; audio/network/other live work
     * still selects its frequency from demand under the thermal limit. */
    else if(mode==SCENE_FAULT)limit=0;
    return limit<maximum?limit:maximum;
}
static inline unsigned scene_limit_row(const uint32_t *khz,unsigned top,unsigned limit)
{
    unsigned row=0;
    for(unsigned i=1;i<=top && khz[i]<=limit;i++)row=i;
    return row;
}
#endif
