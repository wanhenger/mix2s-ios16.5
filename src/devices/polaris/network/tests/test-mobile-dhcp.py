"""Replay mobile-dhcp.m's IPConfiguration RPC on Linux or WSL without a phone.

Only the Objective-C pool, Foundation serialization and NSData accessors are
adapted to C. The message layouts, request, reply checks and port ownership
come from the production file. No Mach service or network interface is used.
"""
import argparse
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile


DEFAULT = Path(__file__).resolve().parents[1] / "userland/mobile-dhcp.m"


def rpc_source(path):
    text = path.read_text(encoding="utf-8")
    text = text[text.index("extern mach_port_t bootstrap_port;"):]
    # Fail if the serialized dictionary, format or ARC lifetime contract changes.
    # Leave all code from the nil check through receipt of the reply intact.
    pattern = r'''__attribute__\s*\(\(\s*objc_precise_lifetime\s*\)\)\s*
        NSData\s*\*\s*method\s*=\s*\[NSPropertyListSerialization\s+
        dataWithPropertyList:\s*@\{\s*@"ConfigMethod"\s*:\s*@"DHCP"\s*\}\s*
        format:\s*NSPropertyListBinaryFormat_v1_0\s+options:\s*0\s+error:\s*NULL\s*\];'''
    text, count = re.subn(pattern, "const struct data *method = serialize();", text, flags=re.X)
    if count != 1 or text.count("@autoreleasepool") != 1:
        raise ValueError("Check the production DHCP plist, autorelease pool and precise NSData lifetime")
    return (text.replace("@autoreleasepool", "").replace("method.bytes", "method->bytes")
            .replace("method.length", "method->length"))


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* User-space LP64 ABI from XNU 8796.121.2 osfmk/mach/{message,ndr}.h. */
typedef uint32_t mach_port_t, mach_msg_type_number_t;
typedef int32_t kern_return_t;
typedef struct {
    uint32_t msgh_bits, msgh_size;
    mach_port_t msgh_remote_port, msgh_local_port, msgh_voucher_port;
    int32_t msgh_id;
} mach_msg_header_t;
typedef struct { uint32_t msgh_descriptor_count; } mach_msg_body_t;
#pragma pack(push,4)
typedef struct {
    void *address;
    uint8_t deallocate, copy, pad1, type;
    uint32_t size;
} mach_msg_ool_descriptor_t;
#pragma pack(pop)
typedef struct { uint8_t bytes[8]; } NDR_record_t;
static const NDR_record_t NDR_record = {{0,0,0,0,1,0,0,0}};
typedef struct { uint32_t words[17]; } mach_msg_max_trailer_t;
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
#define MACH_MSGH_BITS(remote,local) ((remote) | ((local)<<8))
#define MACH_PORT_VALID(p) ((p)!=0 && (p)!=UINT32_MAX)
enum {
    KERN_SUCCESS=0, MACH_PORT_NULL=0, MACH_SEND_INVALID_REPLY=0x10000009,
    MACH_MSG_TYPE_COPY_SEND=19, MACH_MSG_TYPE_MAKE_SEND_ONCE=21,
    MACH_MSG_VIRTUAL_COPY=1, MACH_MSG_OOL_DESCRIPTOR=1,
    MACH_SEND_MSG=1, MACH_RCV_MSG=2, MACH_SEND_TIMEOUT=16, MACH_RCV_TIMEOUT=256,
    SEND_TIMEOUT=0x10000004, RCV_TIMEOUT=0x10004003, RCV_TOO_LARGE=0x10004004,
    LOOKUP_ERROR=1102, MIG_BAD_ID=-303, TASK=0x113, SERVER=0x213
};
enum scenario {
    NO_INTERFACE, NO_PLIST, NO_SERVICE, NULL_PORT, DEAD_PORT,
    SUCCESS, SEND_EXPIRED, RECEIVE_EXPIRED, BAD_REPLY_PORT, RECEIVE_LARGE,
    COMPLEX_REPLY, WRONG_ID, SHORT_HEADER, SHORT_ERROR, MIG_ERROR,
    MISSING_STATUS, PARTIAL_STATUS, SERVICE_DENIED, SERVICE_ERROR
};
static enum scenario mode;
static unsigned cases, events;
static char trace[32];
/* I interface, F Foundation, L lookup, G get reply port, M message,
   P put or D retire reply port, S release server, X destroy complex reply. */
static void event(char c) {
    assert(events+1 < sizeof(trace));
    trace[events++]=c; trace[events]=0;
}
static unsigned if_nametoindex(const char *name) {
    assert(!strcmp(name,"en1")); event('I'); return mode==NO_INTERFACE ? 0 : 3;
}
struct data { const uint8_t *bytes; size_t length; };
static const uint8_t binary_plist[] = { PLIST_BYTES };
static const struct data *serialize(void) {
    static const struct data method={binary_plist,sizeof(binary_plist)};
    event('F'); return mode==NO_PLIST ? NULL : &method;
}
static size_t copy_name(char *dst, const char *src, size_t capacity) {
    size_t n=strlen(src);
    assert(n<capacity); memcpy(dst,src,n+1); return n;
}
#define strlcpy copy_name
mach_port_t bootstrap_port=0x311;
static mach_port_t cache, next=0x413, borrowed, last_retired;
static int server_owned;
kern_return_t bootstrap_look_up(mach_port_t port, const char *name, mach_port_t *out) {
    assert(port==bootstrap_port && !strcmp(name,"com.apple.network.IPConfiguration"));
    assert(!server_owned && !borrowed && *out==MACH_PORT_NULL); event('L');
    if (mode==NO_SERVICE) return LOOKUP_ERROR;
    server_owned=1; *out=SERVER; return KERN_SUCCESS;
}
static mach_port_t mach_task_self(void) { return TASK; }
static kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t port) {
    assert(task==TASK && port==SERVER && server_owned);
    event('S'); server_owned=0; return KERN_SUCCESS;
}
static mach_port_t mig_get_reply_port(void) {
    assert(server_owned && !borrowed); event('G');
    if (mode==NULL_PORT) return MACH_PORT_NULL;
    if (mode==DEAD_PORT) return UINT32_MAX;
    if (!cache) cache=next++;
    assert(cache!=last_retired);
    return borrowed=cache;
}
static void mig_put_reply_port(mach_port_t port) {
    assert(borrowed && port==borrowed && port==cache); borrowed=0; event('P');
}
static void mig_dealloc_reply_port(mach_port_t port) {
    assert(borrowed && port==borrowed && port==cache);
    event('D'); last_retired=port; borrowed=cache=0;
}
static mach_msg_header_t *complex_message;
static void mach_msg_destroy(mach_msg_header_t *head) {
    assert(head && head==complex_message && (head->msgh_bits & MACH_MSGH_BITS_COMPLEX));
    event('X'); complex_message=NULL;
}
static uint32_t get32(const uint8_t *p) {
    uint32_t n; memcpy(&n,p,sizeof(n)); return n;
}
static void put32(uint8_t *p, uint32_t n) { memcpy(p,&n,sizeof(n)); }
static kern_return_t mach_msg(mach_msg_header_t *head, uint32_t options,
        uint32_t send_size, uint32_t receive_size, mach_port_t receiver,
        uint32_t timeout, mach_port_t notify) {
    assert(server_owned && borrowed && receiver==borrowed);
    assert(options==0x113 && timeout==350 && notify==0); event('M');
    /* Check the wire bytes independently of both production struct layouts. */
    uint8_t *wire=(uint8_t *)head;
    assert(send_size==72 && receive_size==236);
    assert(get32(wire)==0x80001513u && get32(wire+4)==72);
    assert(get32(wire+8)==SERVER && get32(wire+12)==receiver && !get32(wire+16));
    assert(get32(wire+20)==20011 && get32(wire+24)==1);
    const void *address;
    memcpy(&address,wire+28,sizeof(address));
    assert(address==binary_plist && get32(wire+36)==0x01000100u);
    assert(get32(wire+40)==sizeof(binary_plist) && get32(wire+68)==sizeof(binary_plist));
    assert(!memcmp(wire+44,NDR_record.bytes,8) && !memcmp(wire+52,(char[16]){"en1"},16));
    switch (mode) {
        case SEND_EXPIRED: return SEND_TIMEOUT;
        case RECEIVE_EXPIRED: return RCV_TIMEOUT;
        case BAD_REPLY_PORT: return MACH_SEND_INVALID_REPLY;
        case RECEIVE_LARGE: return RCV_TOO_LARGE;
        default: break;
    }
    /* Success has a 168-byte reply. A MIG failure can contain just 36 bytes.
       Poison the unused bytes so a truncated success cannot look like status 0. */
    memset(wire,0xa5,receive_size);
    memset(wire,0,36);
    put32(wire+4,168); put32(wire+12,receiver); put32(wire+20,20111);
    memcpy(wire+24,NDR_record.bytes,8); put32(wire+164,0);
    switch (mode) {
        case SUCCESS: break;
        case SERVICE_DENIED: put32(wire+164,1); break;
        case SERVICE_ERROR: put32(wire+164,2); break;
        case COMPLEX_REPLY: put32(wire,0x80000000u); complex_message=head; break;
        case WRONG_ID: put32(wire+20,20110); break;
        case SHORT_HEADER: put32(wire+4,24); break;
        case SHORT_ERROR: put32(wire+4,35); put32(wire+32,MIG_BAD_ID); break;
        case MIG_ERROR: put32(wire+4,36); put32(wire+32,MIG_BAD_ID); break;
        case MISSING_STATUS: put32(wire+4,164); break;
        case PARTIAL_STATUS: put32(wire+4,167); break;
        default: assert(0);
    }
    return KERN_SUCCESS;
}
'''

TESTS = r'''
_Static_assert(sizeof(void *)==8 && sizeof(struct pn_set_request)==72, "LP64 request");
_Static_assert(offsetof(struct pn_set_reply,service)==36, "MIG error reply");
_Static_assert(offsetof(struct pn_set_reply,status)==164, "service status");
_Static_assert(offsetof(struct pn_set_reply,trailer)==168, "reply without trailer");
static void check(enum scenario which, int expected, const char *calls) {
    mode=which; events=0; trace[0]=0;
    int result=pn_request_dhcp();
    if (result!=expected || strcmp(trace,calls)) {
        fprintf(stderr,"case %d: got %d/%s, expected %d/%s\n",which,result,trace,expected,calls);
        assert(0);
    }
    assert(!server_owned && !borrowed && !complex_message); ++cases;
}
int main(void) {
    check(NO_INTERFACE,ENXIO,"I");
    check(NO_PLIST,EINVAL,"IF");
    check(NO_SERVICE,LOOKUP_ERROR,"IFL");
    check(NULL_PORT,MACH_SEND_INVALID_REPLY,"IFLGS");
    check(DEAD_PORT,MACH_SEND_INVALID_REPLY,"IFLGS");
    check(SUCCESS,0,"IFLGMPS");
    mach_port_t first=cache;
    check(SERVICE_DENIED,1,"IFLGMPS");
    check(SERVICE_ERROR,2,"IFLGMPS"); assert(cache==first);
    check(RECEIVE_EXPIRED,RCV_TIMEOUT,"IFLGMDS"); assert(!cache && last_retired==first);
    check(SUCCESS,0,"IFLGMPS"); assert(cache && cache!=first);
    check(SEND_EXPIRED,SEND_TIMEOUT,"IFLGMDS");
    check(BAD_REPLY_PORT,MACH_SEND_INVALID_REPLY,"IFLGMDS");
    check(RECEIVE_LARGE,RCV_TOO_LARGE,"IFLGMDS");
    check(COMPLEX_REPLY,EIO,"IFLGMPSX");
    check(WRONG_ID,EIO,"IFLGMPS");
    check(SHORT_HEADER,EIO,"IFLGMPS");
    check(SHORT_ERROR,EIO,"IFLGMPS");
    check(MIG_ERROR,MIG_BAD_ID,"IFLGMPS");
    check(MISSING_STATUS,EIO,"IFLGMPS");
    check(PARTIAL_STATUS,EIO,"IFLGMPS");
    check(SUCCESS,0,"IFLGMPS");
    printf("PASS mobile DHCP: %u cases covering IPConfiguration wire format, MIG ports, timeouts and reply validation\n",cases);
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, nargs="?", default=DEFAULT,
                        help="path to mobile-dhcp.m (defaults to the working driver tree)")
    path = parser.parse_args().source
    plist = plistlib.dumps({"ConfigMethod": "DHCP"}, fmt=plistlib.FMT_BINARY)
    prelude = PRELUDE.replace("PLIST_BYTES", ", ".join(map(str, plist)))
    with tempfile.TemporaryDirectory(prefix="polaris-mobile-dhcp-") as directory:
        tmp = Path(directory)
        stub, exe = tmp / "dhcp.c", tmp / "dhcp"
        stub.write_text(prelude + "\n" + rpc_source(path) + "\n" + TESTS, encoding="utf-8")
        subprocess.run([
            "clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            str(stub), "-o", str(exe),
        ], cwd=tmp, check=True, timeout=30)
        subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)


if __name__ == "__main__":
    main()
