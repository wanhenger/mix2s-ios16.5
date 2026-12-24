/* Restore the native edit transition for a drag from a visible Home Screen icon.
 * The 20F66 adapter can report root content invisible while its icon is receiving
 * a real drag. Correct only shouldBeginEditingWhenDragBegins during that original
 * callback. Native editing, empty-page creation, compaction and saving stay native.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);
static __thread void *rootDragScope;
static void (*originalBegin)(id,SEL,id,id);
static BOOL (*originalShouldBegin)(id,SEL);
static id rootLocation;
static Class iconClass, managerClass;
static int logFd=-1;

static id get(id object,const char *name) {
    SEL sel=sel_registerName(name);
    return [object respondsToSelector:sel] ? ((id(*)(id,SEL))objc_msgSend)(object,sel) : nil;
}
static BOOL flag(id object,const char *name) {
    SEL sel=sel_registerName(name);
    return [object respondsToSelector:sel] && ((BOOL(*)(id,SEL))objc_msgSend)(object,sel);
}
static unsigned long count(id object,const char *name) {
    SEL sel=sel_registerName(name);
    return [object respondsToSelector:sel] ? ((unsigned long(*)(id,SEL))objc_msgSend)(object,sel) : 0;
}
static BOOL visibleRootSource(id drag,id source) {
    if(![NSThread isMainThread] || ![source isKindOfClass:iconClass] || !rootLocation) return NO;
    id manager=get(drag,"delegate");
    if(![manager isKindOfClass:managerClass] || flag(manager,"hasOpenFolder")) return NO;
    if(![get(source,"location") isEqual:rootLocation]) return NO;
    UIView *view=source;
    if(!view.window || view.window.hidden || view.window.alpha<=0.01) return NO;
    unsigned depth=0;
    for(UIView *parent=view;parent;parent=parent.superview) {
        if(++depth>64 || parent.hidden || parent.alpha<=0.01) return NO;
    }
    id root=get(manager,"rootFolderController");
    return [get(root,"folder") isKindOfClass:objc_getClass("SBRootFolder")];
}
static BOOL shouldBegin(id self,SEL command) {
    BOOL native=originalShouldBegin(self,command);
    if(native || ![NSThread isMainThread] || rootDragScope!=(__bridge void *)self) return native;
    dprintf(logFd,"icon-edit: visible root icon drag restores native edit request\n");
    return YES;
}
static void begin(id self,SEL command,id source,id session) {
    void *previous=rootDragScope;
    BOOL scoped=visibleRootSource(self,source);
    if(!scoped)dprintf(logFd,"icon-edit: native drag preserved location=%s sourceHidden=%d window=%d\n",
        [[get(source,"location") description] UTF8String],flag(source,"isHidden"),get(source,"window")!=nil);
    if(scoped) rootDragScope=(__bridge void *)self;
    @try {
        originalBegin(self,command,source,session);
    } @finally {
        rootDragScope=previous;
    }
    if(scoped) {
        id manager=get(self,"delegate"),root=get(manager,"rootFolderController"),folder=get(root,"folder");
        dprintf(logFd,"icon-edit: native transition editing=%d rootEditing=%d lists=%lu trailing=%lu required=%lu max=%lu\n",
            flag(manager,"isEditing"),flag(root,"isEditing"),count(folder,"listCount"),
            count(folder,"trailingVisibleEmptyListCount"),count(folder,"requiredTrailingEmptyListCount"),count(folder,"maxListCount"));
    }
}
static Method verified(Class cls,const char *name,const char *types,uintptr_t expected,uintptr_t slide) {
    Method method=class_getInstanceMethod(cls,sel_registerName(name));
    return method && !strcmp(method_getTypeEncoding(method),types) &&
        (uintptr_t)method_getImplementation(method)==expected+slide ? method : NULL;
}
__attribute__((constructor)) static void start(void) {
    if(strcmp(getprogname(),"SpringBoard")) return;
    logFd=open("/dev/console",O_WRONLY|O_NOCTTY);
    size_t length=0;uintptr_t base=(uintptr_t)_dyld_get_shared_cache_range(&length);
    if(!base || !length){dprintf(logFd,"icon-edit: inactive missing shared cache\n");return;}
    uintptr_t slide=base-0x180000000UL;
    Class drag=objc_getClass("SBIconDragManager");
    iconClass=objc_getClass("SBIconView");managerClass=objc_getClass("SBHIconManager");
    id __unsafe_unretained *location=(id __unsafe_unretained *)dlsym(RTLD_DEFAULT,"SBIconLocationRoot");
    rootLocation=location?*location:nil;
    Method a=verified(drag,"iconViewWillBeginDrag:session:","v32@0:8@16@24",0x1c45e0954UL,slide);
    Method b=verified(drag,"shouldBeginEditingWhenDragBegins","B16@0:8",0x1c45df2b0UL,slide);
    Method locationMethod=verified(iconClass,"location","@16@0:8",0x1c44dbb40UL,slide);
    if(!a || !b || !locationMethod || !iconClass || !managerClass || ![rootLocation isKindOfClass:[NSString class]]) {
        dprintf(logFd,"icon-edit: inactive unsupported native API cache=%p begin=%d should=%d root=%d\n",
            (void *)base,a!=NULL,b!=NULL,rootLocation!=nil);return;
    }
    originalBegin=(void(*)(id,SEL,id,id))method_getImplementation(a);
    originalShouldBegin=(BOOL(*)(id,SEL))method_getImplementation(b);
    method_setImplementation(b,(IMP)shouldBegin);
    method_setImplementation(a,(IMP)begin);
    dprintf(logFd,"icon-edit: scoped native root-drag editing bridge installed cache=%p\n",(void *)base);
}
