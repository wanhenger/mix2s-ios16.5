/* Use the iOS 16.5 IPConfiguration service described in userland/src/net_test.m.
 * Only create a transient DHCP service for the modem interface. No persistent
 * network preferences, DNS replacements or default-route writes. */
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <mach/mig.h>
#include <net/if.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t,const char *,mach_port_t *);

#pragma pack(push,4)
struct pn_set_request {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_ool_descriptor_t method;
    NDR_record_t ndr;
    char name[16];
    mach_msg_type_number_t method_length;
};
struct pn_set_reply {
    mach_msg_header_t head;
    NDR_record_t ndr;
    kern_return_t result;
    char service[128];
    int status;
    mach_msg_max_trailer_t trailer;
};
#pragma pack(pop)

int pn_request_dhcp(void) {
    @autoreleasepool {
        if (!if_nametoindex("en1")) return ENXIO;
        __attribute__((objc_precise_lifetime)) NSData *method=
            [NSPropertyListSerialization dataWithPropertyList:@{@"ConfigMethod":@"DHCP"}
            format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
        if (!method) return EINVAL;
        mach_port_t server=MACH_PORT_NULL;
        kern_return_t kr=bootstrap_look_up(bootstrap_port,"com.apple.network.IPConfiguration",&server);
        if (kr!=KERN_SUCCESS) return kr;
        /* IPConfiguration requires a reply port with MIG semantics. A generic
         * receive right fails with MACH_SEND_INVALID_REPLY on the phone. */
        mach_port_t reply=mig_get_reply_port();
        if (!MACH_PORT_VALID(reply)) {
            mach_port_deallocate(mach_task_self(),server);
            return MACH_SEND_INVALID_REPLY;
        }
        union { struct pn_set_request q; struct pn_set_reply r; } m={0};
        m.q.head.msgh_bits=MACH_MSGH_BITS_COMPLEX|
            MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE);
        m.q.head.msgh_size=sizeof(m.q);
        m.q.head.msgh_remote_port=server;
        m.q.head.msgh_local_port=reply;
        m.q.head.msgh_id=20011;
        m.q.body.msgh_descriptor_count=1;
        m.q.method.address=(void *)method.bytes;
        m.q.method.size=m.q.method_length=(mach_msg_type_number_t)method.length;
        m.q.method.copy=MACH_MSG_VIRTUAL_COPY;
        m.q.method.type=MACH_MSG_OOL_DESCRIPTOR;
        m.q.ndr=NDR_record;
        strlcpy(m.q.name,"en1",sizeof(m.q.name));
        kr=mach_msg(&m.q.head,MACH_SEND_MSG|MACH_RCV_MSG|MACH_SEND_TIMEOUT|MACH_RCV_TIMEOUT,
                    sizeof(m.q),sizeof(m),reply,350,MACH_PORT_NULL);
        /* Retire the thread's reply port on timeout before another RPC can
         * consume a stale response. A valid reply can reuse the normal port. */
        if (kr!=KERN_SUCCESS) mig_dealloc_reply_port(reply);
        else mig_put_reply_port(reply);
        mach_port_deallocate(mach_task_self(),server);
        if (kr!=KERN_SUCCESS) return kr;
        if (m.r.head.msgh_bits&MACH_MSGH_BITS_COMPLEX) {
            mach_msg_destroy(&m.r.head);
            return EIO;
        }
        if (m.r.head.msgh_id!=20111 || m.r.head.msgh_size<offsetof(struct pn_set_reply,service)) return EIO;
        if (m.r.result!=KERN_SUCCESS) return m.r.result;
        return m.r.head.msgh_size<offsetof(struct pn_set_reply,trailer) ? EIO : m.r.status;
    }
}
