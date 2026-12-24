/* Polaris: native telephony retries report an unchanged empty call list every
 * second. updateSpringBoard resets the idle timer on each report. Keep all its
 * normal work, suppressing only that redundant synchronous idle reset.
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include "screen_idle_policy.h"
extern const void *_dyld_get_shared_cache_range(size_t *length);
static void (*stock_update)(id,SEL);
static void (*stock_reset)(id,SEL,id);
static struct screen_idle_calls calls;
static unsigned update_depth;
static BOOL quiet_poll;
static int log_fd=-1;

static bool no_calls(id manager)
{
    if (((NSUInteger (*)(id,SEL))objc_msgSend)(manager,sel_registerName("callCount"))) return false;
    for (const char **p=(const char *[]){"incomingCallExists","outgoingCallExists","activeCallExists","heldCallExists",NULL};*p;p++)
        if (((BOOL (*)(id,SEL))objc_msgSend)(manager,sel_registerName(*p))) return false;
    return true;
}
static void update(id self,SEL cmd)
{
    if (!pthread_main_np()) { stock_update(self,cmd); return; }
    BOOL saved=quiet_poll;
    bool nested=update_depth!=0;
    quiet_poll=nested?NO:screen_idle_unchanged_empty(&calls,true,no_calls(self));
    update_depth++;
    @try { stock_update(self,cmd); }
    @finally {
        update_depth--;
        quiet_poll=saved;
        if (nested) calls.known=false;
    }
}
static void reset(id self,SEL cmd,id reason)
{
    if (pthread_main_np() && update_depth && quiet_poll) {
        static bool said;
        if (!said) { said=true;dprintf(log_fd,"screen-idle: unchanged empty telephony poll no longer resets idle timer\n"); }
        return;
    }
    stock_reset(self,cmd,reason);
}
static bool method_matches(Class cls,const char *selector,const char *types,uintptr_t expected,uintptr_t slide)
{
    Method m=class_getInstanceMethod(cls,sel_registerName(selector));
    return m && !strcmp(method_getTypeEncoding(m),types) &&
        (uintptr_t)method_getImplementation(m)==expected+slide;
}
__attribute__((constructor)) static void screen_idle_init(void)
{
    if(strcmp(getprogname(),"SpringBoard"))return;
    log_fd=open("/dev/console",O_WRONLY|O_NOCTTY);
    size_t size=0;uintptr_t base=(uintptr_t)_dyld_get_shared_cache_range(&size);
    if(!base||!size)return;
    uintptr_t slide=base-0x180000000UL;
    Class manager=objc_getClass("SBTelephonyManager"),coordinator=objc_getClass("SBIdleTimerGlobalCoordinator");
    bool valid=method_matches(manager,"updateSpringBoard","v16@0:8",0x1c4b27bb8UL,slide) &&
        method_matches(coordinator,"resetIdleTimerForReason:","v24@0:8@16",0x1c4a77f10UL,slide) &&
        method_matches(manager,"callCount","Q16@0:8",0x1c4b28d9cUL,slide) &&
        method_matches(manager,"incomingCallExists","B16@0:8",0x1c4a6ebc4UL,slide) &&
        method_matches(manager,"outgoingCallExists","B16@0:8",0x1c4a6ebfcUL,slide) &&
        method_matches(manager,"activeCallExists","B16@0:8",0x1c4b28e64UL,slide) &&
        method_matches(manager,"heldCallExists","B16@0:8",0x1c4b28e94UL,slide);
    if(!valid){dprintf(log_fd,"screen-idle: native telephony/idle ABI unavailable; inactive\n");return;}
    stock_reset=(void *)method_setImplementation(class_getInstanceMethod(coordinator,sel_registerName("resetIdleTimerForReason:")),(IMP)reset);
    stock_update=(void *)method_setImplementation(class_getInstanceMethod(manager,sel_registerName("updateSpringBoard")),(IMP)update);
    dprintf(log_fd,"screen-idle: native call updates preserved; redundant empty-poll idle resets filtered\n");
}
