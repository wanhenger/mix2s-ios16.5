/* Local, user-initiated control only. This process never opens an IP socket,
 * starts a packet session at launch, or writes a setting to disk. */
#include "mobile-control.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>

extern int proc_pidpath(int,void *,uint32_t);
extern int pn_request_dhcp(void);
static const char enabled[] = "kern.hakios_data_enabled";
static const char share[] = "kern.hakios_share_request";
static char password[64];

static int read_number(const char *key, int fallback) {
    int value;
    size_t n=sizeof(value);
    return !sysctlbyname(key,&value,&n,NULL,0) && n==sizeof(value) ? value : fallback;
}
static int write_value(const char *key, void *data, size_t size) {
    return sysctlbyname(key,NULL,NULL,data,size) ? errno : 0;
}
static bool configured(void) {
    uint32_t expected=(uint32_t)read_number("kern.hakios_data_ipv4",0);
    if (!expected) return false;
    struct ifaddrs *list=NULL;
    if (getifaddrs(&list)) return false;
    bool found=false;
    for (struct ifaddrs *p=list; p; p=p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family!=AF_INET ||
            !(p->ifa_flags & IFF_UP) || strcmp(p->ifa_name,"en1")) continue;
        uint32_t addr=ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
        if (addr==expected && (addr>>16)!=0xa9fe && (addr>>24)!=127) { found=true; break; }
    }
    freeifaddrs(list);
    return found;
}
static struct pn_reply snapshot(void) {
    struct pn_reply r={
        .enabled=read_number(enabled,-1),
        .up=read_number("kern.hakios_data_up",-1),
        .share=read_number("kern.hakios_share_state",-ENODEV),
        .airplane=read_number("kern.hakios.cellular_airplane",-1),
        .waiting=read_number("kern.hakios_data_wait",0),
    };
    r.configured = r.enabled==1 && r.up==1 && configured();
    if (r.enabled<0 || r.up<0 || r.airplane<0) r.error=ENODEV;
    return r;
}
static int stop_share(void) {
    unsigned char stop=0;
    return write_value(share,&stop,sizeof(stop));
}
static int operate(const struct pn_request *q, const struct pn_reply *r) {
    switch (q->action) {
        case PN_STATUS: case PN_DETAILS: return 0;
        case PN_DISABLE: case PN_ENABLE: {
            int value=q->action==PN_ENABLE;
            if (value && r->airplane!=0) return ENETDOWN;
            if (!value && r->share!=PN_OFF) (void)stop_share();
            int e=write_value(enabled,&value,sizeof(value));
            if (!e && read_number(enabled,-1)!=value) e=EIO;
            return e;
        }
        case PN_SHARE:
            if (r->airplane || r->enabled!=1 || r->up!=1) return ENETDOWN;
            if (r->share>PN_OFF) return EBUSY;
            return write_value(share,password,strlen(password));
        case PN_STOP: return stop_share();
        case PN_PASSWORD:
            if (r->share>PN_OFF) return EBUSY;
            memset(password,0,sizeof(password));
            memcpy(password,q->password,q->length);
            return 0;
    }
    return EINVAL;
}
static bool allowed(int fd) {
    uid_t uid; gid_t gid;
    if (getpeereid(fd,&uid,&gid)) return false;
    if (uid==0) return true;
    if (uid!=501) return false;
    pid_t pid=0;
    socklen_t n=sizeof(pid);
    char path[4096]={0};
    if (getsockopt(fd,0,LOCAL_PEERPID,&pid,&n) || n!=sizeof(pid) || pid<=0 ||
        proc_pidpath(pid,path,sizeof(path))<=0) return false;
    return !strcmp(path,"/Applications/Preferences.app/Preferences") ||
           !strcmp(path,"/System/Applications/Preferences.app/Preferences");
}
static void serve(int fd) {
    struct pn_request q={0};
    if (!allowed(fd) || !pn_timeouts(fd) || !pn_transfer(fd,&q,sizeof(q),false)) return;
    struct pn_reply r=snapshot();
    int err=pn_valid(&q) ? operate(&q,&r) : EINVAL;
    if (q.action!=PN_STATUS && q.action!=PN_DETAILS) {
        r=snapshot();
        printf("mobile-net: manual action=%u errno=%d enabled=%d up=%d en1=%d share=%d\n",
               q.action,err,r.enabled,r.up,r.configured,r.share);
    }
    if (err) r.error=err;
    if (!r.error && q.action==PN_DETAILS) memcpy(r.password,password,sizeof(password));
    (void)pn_transfer(fd,&r,sizeof(r),true);
}
/* configd normally responds to the en1 link event. Some configurations have
 * no Ethernet service until explicitly asked. Allow it time to configure the
 * link, then request DHCP at most twice per unconfigured session. */
static bool monitor_link(void) {
    static int last_up=-1,last_configured=-1;
    static time_t next;
    static unsigned attempts;
    struct pn_reply r=snapshot();
    if (r.up!=last_up || r.configured!=last_configured) {
        printf("mobile-net: enabled=%d up=%d en1=%d share=%d\n",r.enabled,r.up,r.configured,r.share);
        last_up=r.up;last_configured=r.configured;
    }
    if (r.enabled!=1 || r.up!=1 || r.airplane || r.configured) {
        next=0;attempts=0;
    } else {
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC,&t);
        if (!next) next=t.tv_sec+6;
        if (t.tv_sec>=next && attempts<2) {
            int status=pn_request_dhcp();
            ++attempts;
            printf("mobile-net: en1 DHCP request=%u result=%d\n",attempts,status);
            next=t.tv_sec+20;
            if (!status) attempts=2;
        }
    }
    return r.enabled==1;
}
int main(void) {
    if (getuid()!=0) return 2;
    setvbuf(stdout,NULL,_IOLBF,0);
    umask(0077);
    const char alphabet[]="abcdefghijkmnpqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    for (unsigned i=0;i<14;i++) password[i]=alphabet[arc4random_uniform(sizeof(alphabet)-1)];
    struct stat st;
    if (!lstat(MOBILE_SOCKET,&st)) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid!=0 || unlink(MOBILE_SOCKET)) return 3;
    } else if (errno!=ENOENT) return 3;
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    struct sockaddr_un a=pn_address();
    if (fd<0 || bind(fd,(struct sockaddr *)&a,sizeof(a)) || chown(MOBILE_SOCKET,0,501) ||
        chmod(MOBILE_SOCKET,0660) || listen(fd,8)) return 4;
    struct pn_reply boot=snapshot();
    /* A restarted service cannot recover the old in-memory key. */
    if (boot.share>PN_OFF) (void)stop_share();
    printf("mobile-net: ready enabled=%d up=%d share=%d airplane=%d\n",
           boot.enabled,boot.up,boot.share,boot.airplane);
    for (;;) {
        if (monitor_link()) {
            fd_set ready;
            FD_ZERO(&ready); FD_SET(fd,&ready);
            struct timeval delay={2,0};
            int n=select(fd+1,&ready,NULL,NULL,&delay);
            if (!n || (n<0 && errno==EINTR)) continue;
            if (n<0) return 5;
        }
        int client=accept(fd,NULL,NULL);
        if (client<0) { if (errno==EINTR) continue; return 5; }
        serve(client);
        close(client);
    }
}
