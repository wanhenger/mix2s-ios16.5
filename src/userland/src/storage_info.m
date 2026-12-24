/* Inspect the actual filesystem and Foundation/MobileGestalt capacity answers. */
#import <Foundation/Foundation.h>
#include <sys/mount.h>
#include <sys/attr.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "storage_layout.h"

extern void hakios_storage_capacity_init(void);
extern CFTypeRef MGCopyAnswer(CFStringRef);

static void inspect(NSString *path)
{
    const char *p = path.fileSystemRepresentation;
    struct statfs sf;
    if (statfs(p, &sf) == 0) {
        printf("storage_info: %s fs=%s device=%s mount=%s block=%u total=%llu free=%llu available=%llu flags=%#x\n",
            p, sf.f_fstypename, sf.f_mntfromname, sf.f_mntonname, sf.f_bsize,
            (unsigned long long)sf.f_blocks * sf.f_bsize,
            (unsigned long long)sf.f_bfree * sf.f_bsize,
            (unsigned long long)sf.f_bavail * sf.f_bsize, sf.f_flags);
    } else printf("storage_info: statfs %s: %s\n", p, strerror(errno));
    struct attrlist attrs = { .bitmapcount = ATTR_BIT_MAP_COUNT,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE | ATTR_VOL_SPACEAVAIL };
    struct __attribute__((packed)) { uint32_t length; off_t total, free, available; } result;
    if (getattrlist(p, &attrs, &result, sizeof(result), 0) == 0)
        printf("storage_info: getattrlist %s total=%lld free=%lld available=%lld\n", p, result.total, result.free, result.available);
    else printf("storage_info: getattrlist %s: %s\n", p, strerror(errno));
    NSError *error = nil;
    NSDictionary *file = [[NSFileManager defaultManager] attributesOfFileSystemForPath:path error:&error];
    printf("storage_info: NSFileManager %s: %s error=%s\n", p, file.description.UTF8String, error.description.UTF8String);
    error = nil;
    NSDictionary *volume = [[NSURL fileURLWithPath:path] resourceValuesForKeys:@[
        NSURLVolumeTotalCapacityKey, NSURLVolumeAvailableCapacityKey,
        NSURLVolumeAvailableCapacityForImportantUsageKey,
        NSURLVolumeAvailableCapacityForOpportunisticUsageKey] error:&error];
    printf("storage_info: NSURL %s: %s error=%s\n", p, volume.description.UTF8String, error.description.UTF8String);
}

static void write_probe(void)
{
    /* A bounded, nonsparse write/read/fsync on the real app-data volume. */
    char name[]="/private/var/mobile/Library/Caches/hakios-storage-XXXXXX";
    struct statfs before, after, cleaned;
    if (statfs("/private/var", &before) || strcmp(before.f_fstypename,"hfs") ||
        (before.f_flags & MNT_RDONLY) || before.f_bavail * before.f_bsize < 128ULL*1024*1024) {
        printf("storage_probe: skipped: not writable HFS or insufficient space\n"); return;
    }
    int fd=mkstemp(name), ok=fd>=0; unsigned char buffer[65536], check[65536];
    for (unsigned i=0;i<sizeof(buffer);i++) buffer[i]=(unsigned char)(i*31+i/256);
    for (unsigned i=0;ok && i<512;i++) ok=write(fd,buffer,sizeof(buffer))==sizeof(buffer);
    if (ok) ok=fsync(fd)==0 && fstatfs(fd,&after)==0;
    if (ok) ok=lseek(fd,0,SEEK_SET)==0;
    for (unsigned i=0;ok && i<512;i++) ok=read(fd,check,sizeof(check))==sizeof(check) && !memcmp(check,buffer,sizeof(buffer));
    if(fd>=0) { close(fd); if(unlink(name)) ok=0; }
    if(statfs("/private/var",&cleaned)) ok=0;
    printf("storage_probe: write_read_fsync_unlink=%s bytes=33554432 available_before=%llu available_during=%llu available_after=%llu uid=%u\n",
        ok?"PASS":"FAIL",(unsigned long long)before.f_bavail*before.f_bsize,
        ok?(unsigned long long)after.f_bavail*after.f_bsize:0,
        ok?(unsigned long long)cleaned.f_bavail*cleaned.f_bsize:0,getuid());
}

int main(int argc, char **argv)
{
    if(argc==2 && !strcmp(argv[1],"--publish")) {
        int ok=hakios_publish_storage_layout();struct hakios_storage_space space;
        if(ok && hakios_storage_space(&space)) printf("storage_layout: total=%llu data=%llu available=%llu system_reserved=%llu\n",
            space.total,space.data,space.available,space.system);
        else printf("storage_layout: could not verify runtime geometry\n");
        return ok?0:1;
    }
    BOOL probe=argc==2 && !strcmp(argv[1],"--probe");
    if(probe) {
        int fd=open("/private/var/mobile/Library/Logs/hakios-storage-probe.log",O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0644);
        if(fd<0) return 1;
        dup2(fd,STDOUT_FILENO);dup2(fd,STDERR_FILENO);close(fd);setbuf(stdout,NULL);
    }
    hakios_storage_capacity_init();
    @autoreleasepool {
        for (NSString *path in @[@"/", @"/private/var", @"/var/mobile", @"/System/Volumes/Data"])
            inspect(path);
        void *h = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
        CFTypeRef (*copy)(CFStringRef) = h ? dlsym(h, "MGCopyAnswer") : NULL;
        if (copy) {
            CFTypeRef answer = copy(CFSTR("DiskUsage"));
            printf("storage_info: MG DiskUsage: %s\n", [(__bridge id)answer description].UTF8String);
            if (answer) CFRelease(answer);
            answer=MGCopyAnswer(CFSTR("DiskUsage"));
            printf("storage_info: adapted MG DiskUsage: %s\n",[(__bridge id)answer description].UTF8String);
            if(answer)CFRelease(answer);
        } else printf("storage_info: MobileGestalt: %s\n", dlerror());
        struct attrlist attrs={.bitmapcount=ATTR_BIT_MAP_COUNT,.volattr=ATTR_VOL_INFO|ATTR_VOL_SIZE|ATTR_VOL_SPACEAVAIL};
        struct __attribute__((packed)){uint32_t length;int64_t total,available;} space;
        int rc=getattrlist("/",&attrs,&space,sizeof(space),0);
        printf("storage_info: StorageData aggregate query rc=%d total=%lld available=%lld\n",rc,rc?0:space.total,rc?0:space.available);
    }
    if(probe) write_probe();
    return 0;
}
