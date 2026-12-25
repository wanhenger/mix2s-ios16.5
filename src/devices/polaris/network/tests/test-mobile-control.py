"""Host replay of the compiled settings client, mobile-netd and share sysctls.

Run on Linux or WSL. All Darwin I/O is replaced at the API boundary. No device,
server socket, carrier network or host network configuration is accessed.
"""
from pathlib import Path
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[1]

# Linux lacks the Darwin sockaddr_un layout, XNU locking and sysctl declarations.
# Provide only those declarations and the normal copyin/copyout semantics.
HEADERS = {
    'sys/un.h': '''#pragma once
struct sockaddr_un { uint8_t sun_len, sun_family; char sun_path[104]; };
''',
    'kern/locks.h': '''#pragma once
#define LCK_GRP_DECLARE(name, label) int name
#define LCK_MTX_DECLARE(name, group) int *name = group
static int locked;
static void lck_mtx_lock(int **m) { assert(m && !locked); locked = 1; }
static void lck_mtx_unlock(int **m) { assert(m && locked); locked = 0; }
''',
    'libkern/libkern.h': '#pragma once\n#include <string.h>\n',
    'sys/errno.h': '#pragma once\n#include <errno.h>\n',
    'sys/sysctl.h': '''#pragma once
struct sysctl_req { const void *newptr; size_t newlen; void *oldptr; size_t oldlen; int copy_error; };
#define SYSCTL_HANDLER_ARGS (struct sysctl_req *req)
#define SYSCTL_PROC(...)
static int read_input(struct sysctl_req *r, void *out, size_t n) {
    assert(!locked && r->newptr && n <= r->newlen);
    if (r->copy_error) return r->copy_error;
    memcpy(out, r->newptr, n); return 0;
}
static int write_output(struct sysctl_req *r, const void *in, size_t n) {
    assert(!locked && r->oldptr && r->oldlen >= n);
    if (r->copy_error) return r->copy_error;
    memcpy(r->oldptr, in, n); r->oldlen = n; return 0;
}
#define SYSCTL_IN read_input
#define SYSCTL_OUT write_output
int sysctlbyname(const char *, void *, size_t *, void *, size_t);
''',
}

HARNESS = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <time.h>
#include "hakios.polaris_share.c"

/* A small in-memory, short-read/short-write stream. No host socket calls. */
enum { CLIENT = 10, SERVER = 11 };
static int io_socket(int, int, int);
static int io_connect(int, const struct sockaddr *, socklen_t);
static int io_setsockopt(int, int, int, const void *, socklen_t);
static int io_getsockopt(int, int, int, void *, socklen_t *);
static int io_close(int);
static ssize_t io_read(int, void *, size_t);
static ssize_t io_write(int, const void *, size_t);
static int getpeereid(int, uid_t *, gid_t *);
static int io_getifaddrs(struct ifaddrs **);
static void io_freeifaddrs(struct ifaddrs *);
static int io_clock(clockid_t, struct timespec *);
static int io_wait(void) { errno = EBADF; return -1; }
static int io_log(const char *fmt, ...) __attribute__((format(printf,1,2)));
#define SO_NOSIGPIPE 0x1022
#define LOCAL_PEERPID 0x0002
#define socket io_socket
#define connect io_connect
#define setsockopt io_setsockopt
#define getsockopt io_getsockopt
#define close io_close
#define read io_read
#define write io_write
#define getifaddrs io_getifaddrs
#define freeifaddrs io_freeifaddrs
#define clock_gettime io_clock
#define getuid() 0
#define setvbuf(...) ((void)0)
#define umask(mask) assert((mask)==0077)
#define arc4random_uniform(n) ((uint32_t)((n)-1))
#define lstat(path, st) ((void)(st), errno=ENOENT, -1)
#define unlink(path) (abort(), -1)
#define bind io_connect
#define chown(path, uid, gid) ((uid)!=0 || (gid)!=501)
#define chmod(path, mode) ((mode)!=0660)
#define listen(fd, backlog) ((fd)!=CLIENT || (backlog)<1)
#define select(n, set, w, e, delay) ((void)(set),(void)(delay),io_wait())
#define accept(...) io_wait()
#define printf io_log
#define main daemon_main
#include "mobile-netd.c"
#undef main
#undef printf

static int data_on, data_up, airplane, ap_phase, ap_err, start_err, stop_err, write_err;
static bool suppress_write, detached, short_read, input_eintr, output_eintr, reply_eof;
static unsigned data_writes, starts, stops, dhcps, closed, flags_seen, dispatches;
static uid_t service_uid, app_uid = 501;
static const char *app_path = "/Applications/Preferences.app/Preferences";
static const char *bad_read;
static uint32_t addr, expected_addr=0x64400701;
static char *ifname = "en1";
static unsigned ifflags = IFF_UP;
static time_t now = 100;
static int dhcp_error;
static char ap_key[64];
static unsigned char request_bytes[sizeof(struct pn_request)], reply_bytes[sizeof(struct pn_reply)];
static size_t written[2], consumed[2];
static bool dispatched;
static int io_log(const char *fmt, ...) {
    char buf[512]; va_list args; va_start(args,fmt);
    int n=vsnprintf(buf,sizeof(buf),fmt,args); va_end(args);
    assert(n>=0 && (size_t)n<sizeof(buf));
    assert(!password[0] || !strstr(buf,password));
    return n;
}
static int io_socket(int family, int type, int proto) {
    assert(family==AF_UNIX && type==SOCK_STREAM && !proto);
    memset(written,0,sizeof(written)); memset(consumed,0,sizeof(consumed));
    dispatched=false; flags_seen=0; return CLIENT;
}
static int io_connect(int fd, const struct sockaddr *sa, socklen_t n) {
    const struct sockaddr_un *a=(const struct sockaddr_un *)sa;
    assert(fd==CLIENT && n==sizeof(*a) && a->sun_len==n && a->sun_family==AF_UNIX);
    assert(!strcmp(a->sun_path,MOBILE_SOCKET)); return 0;
}
static int io_setsockopt(int fd, int level, int option, const void *value, socklen_t n) {
    assert((fd==CLIENT || fd==SERVER) && level==SOL_SOCKET);
    if (option==SO_NOSIGPIPE) { assert(n==sizeof(int) && *(const int *)value==1); flags_seen|=4; }
    else {
        const struct timeval *t=value;
        assert(n==sizeof(*t) && t->tv_sec==1 && !t->tv_usec);
        assert(option==SO_RCVTIMEO || option==SO_SNDTIMEO);
        flags_seen |= option==SO_RCVTIMEO ? 1u : 2u;
    }
    return 0;
}
static int io_getsockopt(int fd, int level, int key, void *out, socklen_t *n) {
    assert(fd==SERVER && !level && key==LOCAL_PEERPID && *n==sizeof(pid_t));
    *(pid_t *)out=123; return 0;
}
int proc_pidpath(int pid, void *out, uint32_t n) {
    assert(pid==123 && strlen(app_path)<n); strcpy(out,app_path); return (int)strlen(app_path);
}
static int getpeereid(int fd, uid_t *uid, gid_t *gid) {
    assert(fd==CLIENT || fd==SERVER); *uid=fd==CLIENT ? service_uid : app_uid; *gid=0; return 0;
}
static int io_close(int fd) { assert(fd==CLIENT); ++closed; return 0; }
static ssize_t io_write(int fd, const void *p, size_t n) {
    assert(flags_seen==7 && (fd==CLIENT || fd==SERVER));
    if (output_eintr) { output_eintr=false; errno=EINTR; return -1; }
    unsigned direction=fd==SERVER;
    uint8_t *out=direction ? reply_bytes : request_bytes;
    assert(n+written[direction] <= (direction ? sizeof(reply_bytes) : sizeof(request_bytes)));
    if (n>7) n=7;
    memcpy(out+written[direction],p,n); written[direction]+=n; return (ssize_t)n;
}
static ssize_t io_read(int fd, void *p, size_t n) {
    assert(fd==CLIENT || fd==SERVER);
    if (input_eintr) { input_eintr=false; errno=EINTR; return -1; }
    if (fd==CLIENT && !dispatched) {
        assert(written[0]==sizeof(request_bytes)); dispatched=true; ++dispatches; serve(SERVER);
    }
    unsigned direction=fd==CLIENT;
    const uint8_t *from=direction ? reply_bytes : request_bytes;
    size_t end=written[direction];
    if (direction && reply_eof && end) --end;
    assert(consumed[direction]<=end);
    if (n>end-consumed[direction]) n=end-consumed[direction];
    if (n>5) n=5;
    memcpy(p,from+consumed[direction],n); consumed[direction]+=n; return (ssize_t)n;
}
static int io_getifaddrs(struct ifaddrs **p) {
    static struct sockaddr_in ipv4;
    static struct ifaddrs iface;
    ipv4.sin_family=AF_INET; ipv4.sin_addr.s_addr=htonl(addr);
    iface.ifa_name=ifname; iface.ifa_flags=ifflags; iface.ifa_addr=(struct sockaddr *)&ipv4;
    *p=&iface; return 0;
}
static void io_freeifaddrs(struct ifaddrs *p) { assert(p); }
static int io_clock(clockid_t c, struct timespec *t) {
    assert(c==CLOCK_MONOTONIC); t->tv_sec=now; t->tv_nsec=0; return 0;
}
int pn_request_dhcp(void) {
    assert(data_on && data_up && !airplane && !configured()); ++dhcps; return dhcp_error;
}
bool polaris_cell_online(void) { return data_on && data_up && !airplane && !detached; }
int polaris_hotspot_ap_start(const unsigned char *ssid, unsigned slen, const unsigned char *key, unsigned n) {
    assert(locked && polaris_cell_online() && slen==sizeof(MOBILE_SSID)-1 && !memcmp(ssid,MOBILE_SSID,slen));
    assert(pn_key_ok((const char *)key,n)); ++starts;
    if (start_err) return start_err;
    memset(ap_key,0,sizeof(ap_key)); memcpy(ap_key,key,n); ap_err=0; return 0;
}
int polaris_hotspot_ap_stop(void) { assert(locked); ++stops; return stop_err; }
int polaris_hotspot_ap_status(void) { assert(locked); return ap_phase; }
int polaris_hotspot_ap_error(void) { assert(locked); return ap_err; }
static int kernel_request(const void *p, size_t n) {
    struct sysctl_req q={.newptr=p,.newlen=n}; return share_request(&q);
}
static int kernel_state(void) {
    int state=123; struct sysctl_req q={.oldptr=&state,.oldlen=sizeof(state)};
    assert(!share_state(&q) && q.oldlen==sizeof(state) && !locked); return state;
}
int sysctlbyname(const char *name, void *old, size_t *n, void *in, size_t len) {
    assert(!locked);
    if (in) {
        assert(!old && !n);
        if (write_err) { errno=write_err; return -1; }
        if (!strcmp(name,"kern.hakios_share_request")) {
            int e=kernel_request(in,len); if (e) { errno=e; return -1; } return 0;
        }
        assert(!strcmp(name,"kern.hakios_data_enabled") && len==sizeof(int));
        int value=*(const int *)in; assert(value==0 || value==1); ++data_writes;
        if (!suppress_write) data_on=value;
        return 0;
    }
    assert(old && n && *n==sizeof(int) && !len);
    if (bad_read && !strcmp(bad_read,name)) { errno=ENOENT; return -1; }
    int value;
    if (!strcmp(name,"kern.hakios_data_enabled")) value=data_on;
    else if (!strcmp(name,"kern.hakios_data_up")) value=data_up;
    else if (!strcmp(name,"kern.hakios_data_wait")) value=data_on && !data_up ? 2 : 0;
    else if (!strcmp(name,"kern.hakios_data_ipv4")) value=(int)expected_addr;
    else if (!strcmp(name,"kern.hakios.cellular_airplane")) value=airplane;
    else if (!strcmp(name,"kern.hakios_share_state")) value=kernel_state();
    else { errno=ENOENT; return -1; }
    memcpy(old,&value,sizeof(value)); if (short_read) *n=1; return 0;
}
static struct pn_reply ask(uint8_t action) { return pn_call((struct pn_request){.action=action}); }
static struct pn_request key_request(unsigned length) {
    struct pn_request q={.action=PN_PASSWORD,.length=(uint8_t)length};
    memset(q.password,'Q',sizeof(q.password)); return q;
}
static void test_boot_and_ipc(void) {
    /* main reaches its first accept, where the mock reports shutdown. */
    assert(daemon_main()==5 && !data_writes && !starts && !stops && !dhcps);
    assert(strlen(password)==14 && pn_key_ok(password,14));
    input_eintr=output_eintr=true;
    struct pn_reply r=ask(PN_STATUS);
    assert(!r.error && !r.enabled && !r.up && !r.share && !r.password[0] && !input_eintr && !output_eintr);
    r=ask(PN_DETAILS); assert(!r.error && !strcmp(r.password,password));
    assert(!monitor_link() && !data_writes && !starts && !dhcps);
    app_path="/System/Applications/Preferences.app/Preferences"; assert(!ask(PN_STATUS).error);
    app_path="/Applications/Other.app/Other"; assert(ask(PN_ENABLE).error==ENOTCONN);
    app_uid=502; assert(ask(PN_DETAILS).error==ENOTCONN);
    app_uid=0; assert(!ask(PN_STATUS).error);
    app_uid=501; app_path="/Applications/Preferences.app/Preferences";
    unsigned d=dispatches; service_uid=501; assert(ask(PN_ENABLE).error==ENOTCONN && dispatches==d);
    service_uid=0; reply_eof=true; r=ask(PN_DETAILS); reply_eof=false;
    assert(r.error==ENOTCONN && r.enabled==-1 && r.up==-1 && r.share==-1 && !r.password[0]);
    assert(!data_writes && !starts && !dhcps && closed==dispatches+1);
}
static void test_validation(void) {
    assert(!pn_key_ok(NULL,8));
    for (unsigned i=0;i<256;++i) {
        struct pn_request q=key_request(i);
        assert(pn_valid(&q)==(i>=8 && i<=63));
        q=(struct pn_request){.action=(uint8_t)i}; assert(pn_valid(&q)==(i<=PN_DETAILS));
        q.length=1; assert(!pn_valid(&q));
    }
    struct pn_request q=key_request(8);
    for (unsigned i=0;i<256;++i) { q.password[7]=(char)i; assert(pn_valid(&q)==(i>=32 && i<=126)); }
    char original[64]; memcpy(original,password,sizeof(original));
    assert(pn_call(key_request(7)).error==EINVAL && pn_call(key_request(64)).error==EINVAL);
    assert(pn_call(key_request(255)).error==EINVAL && ask(255).error==EINVAL);
    assert(!strcmp(password,original));
    assert(!pn_call(key_request(63)).error && strlen(password)==63 && !password[63]);
    q=key_request(8); q.password[0]=' '; q.password[7]='~';
    assert(!pn_call(q).error && !memcmp(password,q.password,8) && !password[8]);
    for (unsigned i=8;i<64;++i) assert(!password[i]);
    q.password[3]=0; assert(pn_call(q).error==EINVAL && password[3]=='Q');
    assert(!ask(PN_STATUS).password[0] && !data_writes && !starts);
}
static void test_session(void) {
    airplane=1; assert(ask(PN_ENABLE).error==ENETDOWN && ask(PN_SHARE).error==ENETDOWN);
    airplane=0; assert(ask(PN_SHARE).error==ENETDOWN && !starts && !data_writes);
    write_err=EPERM; assert(ask(PN_ENABLE).error==EPERM && !data_on); write_err=0;
    suppress_write=true; assert(ask(PN_ENABLE).error==EIO && !data_on); suppress_write=false;
    bad_read="kern.hakios.cellular_airplane";
    assert(ask(PN_STATUS).error==ENODEV && ask(PN_ENABLE).error==ENETDOWN); bad_read=NULL;
    short_read=true; assert(ask(PN_STATUS).error==ENODEV); short_read=false;
    assert(!ask(PN_ENABLE).error && data_on && !data_up);
    assert(ask(PN_SHARE).error==ENETDOWN && !starts);
    unsigned w=data_writes; assert(monitor_link()); now+=100; assert(monitor_link() && !dhcps);
    data_up=1; addr=0; dhcp_error=EAGAIN;
    assert(monitor_link()); now+=5; monitor_link(); assert(!dhcps);
    ++now; monitor_link(); assert(dhcps==1); now+=19; monitor_link(); assert(dhcps==1);
    ++now; monitor_link(); assert(dhcps==2); now+=1000; monitor_link(); assert(dhcps==2);
    addr=expected_addr=0xa9fe0001; assert(!configured()); addr=expected_addr=0x7f000001; assert(!configured());
    addr=0x64400701; expected_addr=0; assert(!configured());
    expected_addr=addr+1; assert(!configured() && !ask(PN_STATUS).configured);
    expected_addr=addr; bad_read="kern.hakios_data_ipv4"; assert(!configured()); bad_read=NULL;
    ifname="en0"; assert(!configured()); ifname="en1";
    ifflags=0; assert(!configured()); ifflags=IFF_UP; assert(configured() && ask(PN_STATUS).configured);
    addr=expected_addr=0xc0000221; assert(configured()); /* high bit survives the int sysctl */
    addr=expected_addr=0x64400701;
    monitor_link(); addr=0; dhcp_error=0; monitor_link(); now+=6; monitor_link(); assert(dhcps==3);
    now+=100; monitor_link(); assert(dhcps==3);
    airplane=1; monitor_link(); now+=100; monitor_link(); assert(dhcps==3 && ask(PN_SHARE).error==ENETDOWN);
    airplane=0; data_up=0; monitor_link(); now+=100; monitor_link(); assert(dhcps==3);
    assert(data_writes==w && !starts); data_up=1; addr=0x64400701;
}
static void test_share(void) {
    unsigned char buf[64]; memset(buf,'x',sizeof(buf));
    for (size_t i=0;i<=64;++i) if (i<8 || i>63) assert(kernel_request(buf,i)==EINVAL);
    assert(kernel_request(NULL,8)==EINVAL);
    int out; struct sysctl_req q={.newptr=buf,.newlen=8,.oldptr=&out,.oldlen=sizeof(out)};
    assert(share_request(&q)==EINVAL); q.oldptr=NULL; q.copy_error=EFAULT;
    assert(share_request(&q)==EFAULT && !starts && !stops);
    detached=true; assert(ask(PN_SHARE).error==ENETDOWN && !starts); detached=false;
    start_err=EBUSY; assert(ask(PN_SHARE).error==EBUSY && kernel_state()==PN_OFF); start_err=0;
    assert(!ask(PN_SHARE).error && kernel_state()==PN_STARTING && !strcmp(ap_key,password));
    unsigned n=starts; assert(ask(PN_SHARE).error==EBUSY && pn_call(key_request(63)).error==EBUSY && starts==n);
    ap_phase=1; assert(ask(PN_STATUS).share==PN_ADVERTISING);
    ap_phase=2; assert(ask(PN_STATUS).share==PN_CLIENT);
    stop_err=EIO; assert(ask(PN_STOP).error==EIO && kernel_state()==PN_CLIENT); stop_err=0;
    assert(!ask(PN_STOP).error && kernel_state()==PN_STOPPING);
    ap_phase=0; assert(kernel_state()==PN_OFF);
    assert(!pn_call(key_request(63)).error && !ask(PN_SHARE).error && strlen(ap_key)==63);
    ap_err=-EIO; assert(ask(PN_STATUS).share==-EIO); ap_err=EINVAL; assert(kernel_state()==-EINVAL);
    ap_err=INT32_MIN; assert(kernel_state()==INT32_MIN);
    assert(!ask(PN_STOP).error && kernel_state()==PN_OFF);
    assert(!ask(PN_SHARE).error); ap_phase=2; unsigned before=stops;
    detached=true; polaris_hotspot_lost_uplink(); polaris_hotspot_lost_uplink();
    assert(stops==before+1 && kernel_state()==PN_STOPPING); ap_phase=0; detached=false;
    assert(!ask(PN_SHARE).error); ap_phase=1; before=stops;
    assert(!ask(PN_DISABLE).error && !data_on && stops==before+1 && kernel_state()==PN_STOPPING);
    data_up=0; ap_phase=0; assert(!monitor_link() && kernel_state()==PN_OFF);
    /* A restarted daemon has no record of the current AP key. It must stop
     * that AP without re-enabling or re-starting the cellular session. */
    data_on=data_up=1; assert(!ask(PN_SHARE).error); ap_phase=1;
    before=stops; unsigned w=data_writes, s=starts;
    memset(password,0,sizeof(password));
    assert(daemon_main()==5 && data_writes==w && starts==s && stops==before+1);
    assert(kernel_state()==PN_STOPPING && strlen(password)==14);
    assert(!locked);
}
int main(void) {
    test_boot_and_ipc(); test_validation(); test_session(); test_share();
    puts("PASS mobile control: boot, bounded IPC, key validation, opt-in, airplane, DHCP, AP state/error and teardown");
    return 0;
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='polaris-mobile-control-') as directory:
        tmp = Path(directory)
        for name, content in HEADERS.items():
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content)
        stub = tmp / 'control.c'
        stub.write_text(HARNESS)
        exe = tmp / 'control'
        subprocess.run([
            'clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I', str(tmp), '-I', str(SOURCE / 'userland'),
            '-I', str(SOURCE / 'drivers/modem'), '-I', str(SOURCE / 'drivers/wifi'),
            str(stub), '-o', str(exe),
        ], check=True)
        subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)


if __name__ == '__main__':
    main()
