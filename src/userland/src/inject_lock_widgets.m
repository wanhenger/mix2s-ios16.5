/* Display lock-screen accessories without the unsupported portal vibrancy path. */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include "lock_widget_scope.h"
static BOOL (*original)(id,SEL);
static id object(id target,const char *name) {
    SEL sel=sel_registerName(name);
    Method m=class_getInstanceMethod(object_getClass(target),sel);
    char type[32];
    if(!m || method_getNumberOfArguments(m)!=2)return nil;
    method_getReturnType(m,type,sizeof(type));
    return type[0]=='@'?((id(*)(id,SEL))objc_msgSend)(target,sel):nil;
}
static BOOL enabled(id self,SEL sel) {
    UIScreen *screen=UIScreen.mainScreen;
    if(CGSizeEqualToSize(screen.bounds.size,CGSizeMake(360,720)) && screen.scale==3) {
        id metrics=object(self,"metrics");SEL size=sel_registerName("size");
        Method m=class_getInstanceMethod(object_getClass(metrics),size);
        char type[64];
        if(m && method_getNumberOfArguments(m)==2) {
            method_getReturnType(m,type,sizeof(type));
            if(!strcmp(type,"{CGSize=dd}")) {
                CGSize dimensions=((CGSize(*)(id,SEL))objc_msgSend)(metrics,size);
                if(lw_accessory_size(dimensions.width,dimensions.height)) {
                    static unsigned count;
                    if(count++<12) {
                        int fd=open("/dev/console",O_WRONLY|O_NOCTTY|O_CLOEXEC);
                        if(fd>=0){dprintf(fd,"lock-widget: %s native content, portal vibrancy off, size=%gx%g\n",getprogname(),dimensions.width,dimensions.height);close(fd);}
                    }
                    return NO;
                }
            }
        }
    }
    return original(self,sel);
}
static void install(void) {
    if(original)return;
    Class cls=objc_getClass("CHUISWidgetHostViewController");
    Method m=class_getInstanceMethod(cls,sel_registerName("_isVibrancyEffectEnabled"));
    char type[16];
    if(!m || method_getNumberOfArguments(m)!=2)return;
    method_getReturnType(m,type,sizeof(type));
    if(strcmp(type,"B") && strcmp(type,"c"))return;
    original=(void *)method_getImplementation(m);
    method_setImplementation(m,(IMP)enabled);
}
__attribute__((constructor)) static void start(void) {
    const char *name=getprogname();
    if(!name || (strcmp(name,"SpringBoard") && strcmp(name,"PosterBoard")))return;
    /* The lock clock uses BaseBoardUI's separate vibrancy effect. Its native
     * plain-content switch is process-local, as in SpringBoard's CPU fallback. */
    CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"),kCFBooleanTrue,kCFPreferencesCurrentApplication);
    dispatch_async(dispatch_get_main_queue(),^{install();});
    for(unsigned seconds=1;seconds<=7;seconds+=2)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,seconds*NSEC_PER_SEC),dispatch_get_main_queue(),^{install();});
}
