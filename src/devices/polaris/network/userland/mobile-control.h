#ifndef POLARIS_MOBILE_CONTROL_H
#define POLARIS_MOBILE_CONTROL_H
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define MOBILE_SOCKET "/private/var/run/polaris-net.sock"
#define MOBILE_SSID "MIX 2S"
enum pn_action { PN_STATUS, PN_ENABLE, PN_DISABLE, PN_SHARE, PN_STOP, PN_DETAILS, PN_PASSWORD };
enum pn_share { PN_OFF, PN_STARTING, PN_ADVERTISING, PN_CLIENT, PN_STOPPING };
struct pn_request { uint8_t action, length; char password[64]; };
struct pn_reply {
    int32_t error, enabled, up, configured, share, airplane, waiting;
    char password[64];
};

static inline bool pn_key_ok(const char *key, size_t length) {
    if (!key || length < 8 || length > 63) return false;
    for (size_t i=0; i<length; ++i) if (key[i] < 32 || key[i] > 126) return false;
    return true;
}
static inline bool pn_valid(const struct pn_request *q) {
    return q->action == PN_PASSWORD ? pn_key_ok(q->password, q->length) :
        (q->action <= PN_DETAILS && q->length == 0);
}
static inline bool pn_transfer(int fd, void *buffer, size_t length, bool sending) {
    char *pos = buffer;
    while (length) {
        ssize_t n = sending ? write(fd,pos,length) : read(fd,pos,length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
        length -= (size_t)n;
    }
    return true;
}
static inline bool pn_timeouts(int fd) {
    struct timeval limit = {1,0};
    int yes = 1;
    return !setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&limit,sizeof(limit)) &&
           !setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&limit,sizeof(limit)) &&
           !setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
}
static inline struct sockaddr_un pn_address(void) {
    struct sockaddr_un a = {.sun_family=AF_UNIX, .sun_path=MOBILE_SOCKET};
    a.sun_len = sizeof(a);
    return a;
}
static inline struct pn_reply pn_call(struct pn_request q) {
    struct pn_reply r = {0};
    int fd = socket(AF_UNIX,SOCK_STREAM,0);
    uid_t uid;
    gid_t gid;
    struct sockaddr_un a = pn_address();
    bool ok = fd >= 0 && pn_timeouts(fd) && !connect(fd,(struct sockaddr *)&a,sizeof(a)) &&
              !getpeereid(fd,&uid,&gid) && uid == 0 &&
              pn_transfer(fd,&q,sizeof(q),true) && pn_transfer(fd,&r,sizeof(r),false);
    if (fd >= 0) close(fd);
    if (!ok) return (struct pn_reply){.error=ENOTCONN,.enabled=-1,.up=-1,.share=-1};
    r.password[sizeof(r.password)-1] = 0;
    return r;
}
#endif
