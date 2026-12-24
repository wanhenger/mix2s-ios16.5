/* HakiOS has separate read-only System and writable HFSX Data volumes.
 * Use live Data counters for allocation policies; publish whole-iOS geometry
 * separately so Apple's shared-APFS assumptions cannot invent capacity. */
#include <CoreFoundation/CoreFoundation.h>
#include <sys/mount.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/attr.h>
#include <dlfcn.h>
#include "storage_layout.h"

static void install_capacity_methods(void);
static int about_capacity_client(void)
{
    const char *name=getprogname();return name && !strcmp(name,"Preferences");
}
void hakios_storage_capacity_init(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, install_capacity_methods);
}

static CFNumberRef
hfs_capacity(CFURLRef url, CFStringRef key, CFTypeRef original)
{
    if (!original || CFGetTypeID(original) != CFNumberGetTypeID()) return NULL;
    unsigned bit;
    if (CFEqual(key, kCFURLVolumeAvailableCapacityForImportantUsageKey)) bit = 1;
    else if (CFEqual(key, kCFURLVolumeAvailableCapacityForOpportunisticUsageKey)) bit = 2;
    else if (CFEqual(key,kCFURLVolumeTotalCapacityKey) && about_capacity_client()) bit = 4;
    else return NULL;
    char path[PATH_MAX];
    struct statfs sf;
    if (!CFURLGetFileSystemRepresentation(url, true, (UInt8 *)path, sizeof(path)) || statfs(path, &sf)) return NULL;
    if (!strcmp(path,"/") && !strcmp(sf.f_fstypename,"apfs")) {
        struct hakios_storage_space space;
        if (!hakios_storage_space(&space) || !hakios_data_stat(&sf)) return NULL;
    }
    if (strcmp(sf.f_fstypename, "hfs") != 0 ||
        strcmp(sf.f_mntonname,"/private/var") || (sf.f_flags & MNT_RDONLY) || sf.f_bsize == 0 ||
        sf.f_bavail > sf.f_bfree || sf.f_bfree > sf.f_blocks ||
        sf.f_bavail > INT64_MAX / sf.f_bsize) return NULL;
    int64_t available = (int64_t)(sf.f_bavail * sf.f_bsize);
    if(bit==4) {
        struct hakios_storage_space space;
        if(!hakios_storage_space(&space))return NULL;
        available=(int64_t)space.total;
    }
    CFNumberRef result = CFNumberCreate(NULL, kCFNumberSInt64Type, &available);
    if (result) {
        static unsigned logged;
        if (!(__sync_fetch_and_or(&logged, bit) & bit)) {
            int fd = open("/dev/console", O_WRONLY);
            if (fd >= 0) {
                dprintf(fd, "hakios: capacity: HFS %s: %s capacity from statfs = %lld bytes\n",
                    path, bit == 4 ? "device total" : bit == 1 ? "important" : "opportunistic", (long long)available);
                close(fd);
            }
        }
    }
    return result;
}

static Boolean
capacity_property(CFURLRef url, CFStringRef key, void *value, CFErrorRef *error)
{
    Boolean ok = CFURLCopyResourcePropertyForKey(url, key, value, error);
    int saved_errno = errno;
    if (ok && value) {
        CFTypeRef *out = value;
        CFNumberRef corrected = hfs_capacity(url, key, *out);
        if (corrected) { CFRelease(*out); *out = corrected; }
    }
    errno = saved_errno;
    return ok;
}

static CFMutableDictionaryRef
copy_capacity_overrides(CFURLRef url, CFDictionaryRef original)
{
    CFMutableDictionaryRef corrected = NULL;
    CFStringRef wanted[] = { kCFURLVolumeAvailableCapacityForImportantUsageKey,
        kCFURLVolumeAvailableCapacityForOpportunisticUsageKey,kCFURLVolumeTotalCapacityKey };
    if (original) {
        for (unsigned i = 0; i < sizeof(wanted)/sizeof(wanted[0]); i++) {
            CFTypeRef value = CFDictionaryGetValue(original, wanted[i]);
            CFNumberRef space = hfs_capacity(url, wanted[i], value);
            if (space) {
                if (!corrected) corrected = CFDictionaryCreateMutableCopy(NULL, 0, original);
                if (corrected) CFDictionarySetValue(corrected, wanted[i], space);
                CFRelease(space);
            }
        }
    }
    return corrected;
}

static CFDictionaryRef
capacity_properties(CFURLRef url, CFArrayRef keys, CFErrorRef *error)
{
    CFDictionaryRef original = CFURLCopyResourcePropertiesForKeys(url, keys, error);
    int saved_errno = errno;
    CFMutableDictionaryRef corrected = copy_capacity_overrides(url, original);
    if (corrected) CFRelease(original);
    errno = saved_errno;
    return corrected ? corrected : original;
}

/* NSURL calls CFURL directly within CoreFoundation, so its method boundary
 * must be covered too. getResourceValue returns an autoreleased object; unlike
 * the CF Copy entry points above, it does not transfer ownership to the caller. */
static BOOL (*original_get)(id, SEL, id *, id, id *);
static id (*original_values)(id, SEL, id, id *);

static id autorelease_cf(CFTypeRef object)
{
    return ((id (*)(id, SEL))objc_msgSend)((id)object, sel_registerName("autorelease"));
}

static BOOL capacity_get(id self, SEL cmd, id *value, id key, id *error)
{
    BOOL ok = original_get(self, cmd, value, key, error);
    int saved_errno = errno;
    if (ok && value) {
        CFNumberRef corrected = hfs_capacity((CFURLRef)self, (CFStringRef)key, (CFTypeRef)*value);
        if (corrected) *value = autorelease_cf(corrected);
    }
    errno = saved_errno;
    return ok;
}

static id capacity_values(id self, SEL cmd, id keys, id *error)
{
    id original = original_values(self, cmd, keys, error);
    int saved_errno = errno;
    CFMutableDictionaryRef corrected = copy_capacity_overrides((CFURLRef)self, (CFDictionaryRef)original);
    errno = saved_errno;
    return corrected ? autorelease_cf(corrected) : original;
}

static id (*original_space_init)(id,SEL,int64_t,int64_t,int64_t);
static id capacity_space_init(id self,SEL cmd,int64_t total,int64_t free,int64_t purgeable)
{
    struct hakios_storage_space space;
    if(hakios_storage_space(&space)){total=(int64_t)space.total;free=(int64_t)space.available;purgeable=0;}
    return original_space_init(self,cmd,total,free,purgeable);
}

static void install_capacity_methods(void)
{
    Class cls = objc_getClass("NSURL");
    Method get = cls ? class_getInstanceMethod(cls, sel_registerName("getResourceValue:forKey:error:")) : NULL;
    Method values = cls ? class_getInstanceMethod(cls, sel_registerName("resourceValuesForKeys:error:")) : NULL;
    if (get && method_getNumberOfArguments(get) == 5) {
        original_get = (void *)method_getImplementation(get);
        method_setImplementation(get, (IMP)capacity_get);
    }
    if (values && method_getNumberOfArguments(values) == 4) {
        original_values = (void *)method_getImplementation(values);
        method_setImplementation(values, (IMP)capacity_values);
    }
    const char *name=getprogname();
    if(about_capacity_client() || (name && !strcmp(name,"storagedatad"))) {
        if(dlopen("/System/Library/PrivateFrameworks/StorageData.framework/StorageData",RTLD_LAZY|RTLD_LOCAL)) {
            Class space=objc_getClass("STStorageSpace");
            Method init=space?class_getInstanceMethod(space,sel_registerName("initWithTotal:free:purgeable:")):NULL;
            if(init && method_getNumberOfArguments(init)==5 && !strcmp(method_getTypeEncoding(init),"@40@0:8q16q24q32")) {
                original_space_init=(void *)method_getImplementation(init);
                method_setImplementation(init,(IMP)capacity_space_init);
            }
        }
    }
}

/* StorageData asks for SIZE|SPACEAVAIL on /, assuming Apple's shared APFS
 * System/Data container. Here System is read-only APFS and Data is HFSX.
 * Adapt only that exact aggregate query; statfs and file I/O remain native. */
static int capacity_getattrlist(const char *path,void *attributes,void *buffer,size_t size,unsigned long options)
{
    int result=getattrlist(path,attributes,buffer,size,options),saved_errno=errno;
    const struct attrlist *attrs=attributes;struct hakios_storage_space space;
    if(result==0 && path && !strcmp(path,"/") && attrs && buffer && size>=20 && !options &&
        attrs->bitmapcount==ATTR_BIT_MAP_COUNT && !attrs->commonattr && !attrs->dirattr && !attrs->fileattr && !attrs->forkattr &&
        attrs->volattr==(ATTR_VOL_INFO|ATTR_VOL_SIZE|ATTR_VOL_SPACEAVAIL) && hakios_storage_space(&space)) {
        int64_t total=(int64_t)space.total,available=(int64_t)space.available;
        memcpy((char *)buffer+4,&total,8);memcpy((char *)buffer+12,&available,8);
    }
    errno=saved_errno;return result;
}

extern CFTypeRef MGCopyAnswer(CFStringRef);
static void set_capacity(CFMutableDictionaryRef dict,CFStringRef key,uint64_t value)
{
    int64_t number=(int64_t)value;CFNumberRef n=CFNumberCreate(NULL,kCFNumberSInt64Type,&number);
    if(n){CFDictionarySetValue(dict,key,n);CFRelease(n);}
}
static CFTypeRef capacity_mg_answer(CFStringRef key)
{
    CFTypeRef original=MGCopyAnswer(key);int saved_errno=errno;struct hakios_storage_space space;
    if(original && CFGetTypeID(original)==CFDictionaryGetTypeID() &&
        CFDictionaryContainsKey(original,CFSTR("TotalDiskCapacity")) &&
        CFDictionaryContainsKey(original,CFSTR("TotalDataCapacity")) && hakios_storage_space(&space)) {
        CFMutableDictionaryRef fixed=CFDictionaryCreateMutableCopy(NULL,0,original);
        if(fixed) {
            uint64_t reserved=space.free-space.available;int64_t policy=0;
            CFTypeRef value=CFDictionaryGetValue(original,CFSTR("AmountDataReserved"));
            if(value && CFGetTypeID(value)==CFNumberGetTypeID() && CFNumberGetValue(value,kCFNumberSInt64Type,&policy) && policy>0 && (uint64_t)policy>reserved) reserved=(uint64_t)policy;
            if(reserved>space.available)reserved=space.available;
            set_capacity(fixed,CFSTR("TotalDiskCapacity"),space.total);
            set_capacity(fixed,CFSTR("TotalSystemCapacity"),space.system);
            set_capacity(fixed,CFSTR("TotalSystemAvailable"),0);
            set_capacity(fixed,CFSTR("TotalDataCapacity"),space.data);
            set_capacity(fixed,CFSTR("TotalDataAvailable"),space.available);
            set_capacity(fixed,CFSTR("AmountDataReserved"),reserved);
            set_capacity(fixed,CFSTR("AmountDataAvailable"),space.available-reserved);
            set_capacity(fixed,CFSTR("AmountRestoreAvailable"),0);
            CFRelease(original);original=fixed;
        }
    }
    errno=saved_errno;return original;
}

__attribute__((constructor)) static void storage_init(void){hakios_storage_capacity_init();}

__attribute__((used)) static const struct { const void *replacement, *original; }
capacity_interpose[] __attribute__((section("__DATA,__interpose"))) = {
    { (const void *)capacity_property, (const void *)CFURLCopyResourcePropertyForKey },
    { (const void *)capacity_properties, (const void *)CFURLCopyResourcePropertiesForKeys },
    { (const void *)capacity_getattrlist, (const void *)getattrlist },
    { (const void *)capacity_mg_answer, (const void *)MGCopyAnswer }
};
