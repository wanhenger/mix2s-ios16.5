/* Runtime geometry for this boot's actual iOS partition; free space is never cached. */
#ifndef HAKIOS_STORAGE_LAYOUT_H
#define HAKIOS_STORAGE_LAYOUT_H
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <limits.h>
#ifndef DKIOCGETBLOCKSIZE
#define DKIOCGETBLOCKSIZE _IOR('d',24,uint32_t)
#define DKIOCGETBLOCKCOUNT _IOR('d',25,uint64_t)
#endif

#define HAKIOS_STORAGE_LAYOUT "/private/var/run/hakios-storage-layout"
struct hakios_storage_layout {
    uint64_t magic, partition, data, data_device, physical, reported;
    fsid_t data_fsid, root_fsid;
};
struct hakios_storage_space { uint64_t total, data, available, free, system, physical, partition; };
static inline int hakios_data_stat(struct statfs *sf)
{
    return statfs("/private/var",sf)==0 && !strcmp(sf->f_fstypename,"hfs") &&
        !(sf->f_flags&MNT_RDONLY) && !strcmp(sf->f_mntonname,"/private/var") &&
        sf->f_bsize && sf->f_blocks && sf->f_blocks<=INT64_MAX/sf->f_bsize &&
        sf->f_bfree<=sf->f_blocks && sf->f_bavail<=sf->f_bfree;
}
static inline int hakios_storage_space(struct hakios_storage_space *out)
{
    struct statfs data,root;struct stat st;struct hakios_storage_layout layout;
    if(!hakios_data_stat(&data) || statfs("/",&root)) return 0;
    int fd=open(HAKIOS_STORAGE_LAYOUT,O_RDONLY|O_NOFOLLOW);
    if(fd<0) return 0;
    int ok=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_uid==0 && !(st.st_mode&022) &&
        st.st_size==sizeof(layout) && read(fd,&layout,sizeof(layout))==sizeof(layout);
    close(fd);
    uint64_t total=data.f_blocks*(uint64_t)data.f_bsize;
    if(!ok || layout.magic!=0x3254534f494b4148ULL || layout.data!=total ||
        memcmp(&layout.data_fsid,&data.f_fsid,sizeof(fsid_t)) ||
        memcmp(&layout.root_fsid,&root.f_fsid,sizeof(fsid_t)) ||
        layout.partition<layout.data_device || layout.data_device<total || layout.partition>layout.physical ||
        layout.physical>layout.reported || layout.reported>INT64_MAX || layout.reported-layout.physical>=1000000000ULL) return 0;
    *out=(struct hakios_storage_space){layout.reported,total,data.f_bavail*(uint64_t)data.f_bsize,
        data.f_bfree*(uint64_t)data.f_bsize,layout.reported-total,layout.physical,layout.partition};
    return 1;
}
static inline int hakios_device_bytes(const char *path,uint64_t *bytes)
{
    uint32_t size=0;uint64_t count=0;int fd=open(path,O_RDONLY|O_NOFOLLOW);
    if(fd<0) return 0;
    int ok=ioctl(fd,DKIOCGETBLOCKSIZE,&size)==0 && ioctl(fd,DKIOCGETBLOCKCOUNT,&count)==0 &&
        size && count && count<=INT64_MAX/size;
    close(fd);if(ok)*bytes=count*size;return ok;
}
static inline int hakios_publish_storage_layout(void)
{
    struct statfs data,root;struct hakios_storage_layout layout={.magic=0x3254534f494b4148ULL};
    if(getuid()!=0 || !hakios_data_stat(&data) || statfs("/",&root)) return 0;
    /* The kernel publishes distinct whole-iOS and Data views on every target. */
    if(strcmp(root.f_mntfromname,"/dev/ufs_darwin") ||
        strcmp(data.f_mntfromname,"/dev/ufs_darwin_data") ||
        !hakios_device_bytes("/dev/rufs_darwin",&layout.partition)) return 0;
    /* Darwin rejects opening an already mounted block device. Query its
     * driver's read-only character view in a root-only temporary directory. */
    struct stat raw,block;
    if(stat("/dev/rufs_darwin",&raw) || stat(data.f_mntfromname,&block) ||
        !S_ISCHR(raw.st_mode) || !S_ISBLK(block.st_mode)) return 0;
    char directory[]="/private/var/run/hakios-storage.XXXXXX",device[PATH_MAX];
    if(!mkdtemp(directory)) return 0;
    snprintf(device,sizeof(device),"%s/data",directory);
    int device_ok=mknod(device,S_IFCHR|0600,makedev(major(raw.st_rdev),minor(block.st_rdev)))==0 &&
        hakios_device_bytes(device,&layout.data_device);
    unlink(device);rmdir(directory);if(!device_ok)return 0;
    size_t length=sizeof(layout.physical);
    if(sysctlbyname("kern.hakios.storage_physical_bytes",&layout.physical,&length,NULL,0) ||
        length!=sizeof(layout.physical) || layout.physical<layout.partition || layout.physical>INT64_MAX-1000000000ULL) return 0;
    /* UFS usable LUN bytes omit manufacturer-reserved sectors. Report the
     * decimal hardware tier, while leaving allocatable bytes strictly exact. */
    layout.reported=((layout.physical+999999999ULL)/1000000000ULL)*1000000000ULL;
    layout.data=data.f_blocks*(uint64_t)data.f_bsize;layout.data_fsid=data.f_fsid;layout.root_fsid=root.f_fsid;
    if(layout.partition<layout.data_device || layout.data_device<layout.data) return 0;
    char temp[]=HAKIOS_STORAGE_LAYOUT".XXXXXX";int fd=mkstemp(temp);
    if(fd<0)return 0;
    int ok=fchmod(fd,0644)==0 && write(fd,&layout,sizeof(layout))==sizeof(layout) && fsync(fd)==0;
    close(fd);if(ok)ok=rename(temp,HAKIOS_STORAGE_LAYOUT)==0;if(!ok)unlink(temp);return ok;
}
#endif
