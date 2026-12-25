/* Included by the accepted Polaris baseband driver, using its QRTR ABI.
 * An independent root-only client: never share NAS/GNSS transactions.
 * No modem reset, NV writes, automatic dialing, or automatic SMS sending. */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/uio.h>
#include "hakios.radio.h"
/* The inherited v1 header already provides the uint32_t HR_INFO slot.
 * HR records, including their reserved field, retain the original ABI. */
#ifndef HR_DIAL_CS_ONLY
#define HR_DIAL_CS_ONLY 1u
#endif
#define HR_QUEUE 32u
static LCK_GRP_DECLARE(hr_group,"hakios-radio");
static LCK_MTX_DECLARE(hr_lock,&hr_group);
static struct {
    const struct qrtr_ops *ops;
    struct qrtr_port *port;
    uint64_t address[2],epoch;
    unsigned head,count,dropped,opened,writers;
    struct hr_record queue[HR_QUEUE];
} hr;
static int hr_index(unsigned service) { return service==HR_VOICE?0:service==HR_WMS?1:-1; }
static void hr_receive(void *ctx,uint32_t node,uint32_t port,const void *data,size_t n)
{
    (void)ctx;
    bool valid=n<=HR_MAX && frame_ok(data,n);
    lck_mtx_lock(&hr_lock);
    int index=-1;
    for(int i=0;i<2;i++) if(hr.address[i]==((uint64_t)node<<32|port)) index=i;
    if(index==0 && hr.opened) {
        if(valid)voice_note_status(data,n);else voice_invalidate_idle();
    }
    if(valid && index>=0 && hr.opened) {
        if(hr.count==HR_QUEUE) hr.dropped++;
        else {
            struct hr_record *r=&hr.queue[(hr.head+hr.count)%HR_QUEUE];
            *r=(struct hr_record){.version=HR_VERSION,.service=index?HR_WMS:HR_VOICE,
                .length=(uint32_t)n,.epoch=hr.epoch};
            copy_bytes(r->data,data,n);hr.count++;
        }
    }
    lck_mtx_unlock(&hr_lock);
}
static void hr_server(void *ctx,bool arrived,uint32_t service,uint32_t version,uint32_t instance,uint32_t node,uint32_t port)
{
    (void)ctx;(void)version;
    int i=hr_index(service);if(i<0 || instance || !port) return;
    uint64_t address=(uint64_t)node<<32|port;
    lck_mtx_lock(&hr_lock);
    uint64_t next=arrived?address:hr.address[i]==address?0:hr.address[i];
    if(next!=hr.address[i]) {voice_invalidate_idle();hr.address[i]=next;hr.epoch++;hr.head=hr.count=0;}
    lck_mtx_unlock(&hr_lock);
}
static int hr_open(dev_t dev,int flags,int type,struct proc *p)
{
    (void)dev;(void)flags;(void)type;(void)p;
    lck_mtx_lock(&hr_lock);int error=hr.opened?EBUSY:0;
    if(!error){hr.opened=1;hr.head=hr.count=0;}
    lck_mtx_unlock(&hr_lock);return error;
}
static int hr_close(dev_t dev,int flags,int type,struct proc *p)
{
    (void)dev;(void)flags;(void)type;(void)p;
    lck_mtx_lock(&hr_lock);voice_invalidate_idle();hr.opened=hr.head=hr.count=0;
    memset(hr.queue,0,sizeof(hr.queue));lck_mtx_unlock(&hr_lock);return 0;
}
static int hr_ioctl(dev_t dev,u_long command,caddr_t data,int flags,struct proc *p)
{
    (void)dev;(void)flags;(void)p;if(command!=HR_INFO)return ENOTTY;
    lck_mtx_lock(&hr_lock);
    *(struct hr_info *)data=(struct hr_info){.version=HR_VERSION,.services=(hr.address[0]?1u:0u)|(hr.address[1]?2u:0u),
        .dropped=hr.dropped,.reserved=hr.address[0] && voice_route_current()?HR_DIAL_CS_ONLY:0,.epoch=hr.epoch};
    lck_mtx_unlock(&hr_lock);return 0;
}
static int hr_read(dev_t dev,struct uio *uio,int flags)
{
    (void)dev;(void)flags;int error=0;
    lck_mtx_lock(&hr_lock);
    if(!hr.count) error=EAGAIN;
    else {
        struct hr_record *r=&hr.queue[hr.head];size_t bytes=offsetof(struct hr_record,data)+r->length;
        if(uio_resid(uio)<(user_ssize_t)bytes) error=EMSGSIZE;
        else if(!(error=uiomove((caddr_t)r,(int)bytes,uio))) {
            memset(r,0,sizeof(*r));hr.head=(hr.head+1)%HR_QUEUE;hr.count--;
        }
    }
    lck_mtx_unlock(&hr_lock);return error;
}
static bool hr_allowed(unsigned service,unsigned msg)
{
    if(service==HR_VOICE) {
        /* As in v4: DTMF burst/start/stop and manage calls. */
        return msg==3 || (msg>=0x20 && msg<=0x22) || msg==0x2f ||
               msg==0x28 || msg==0x29 || msg==0x2a || msg==0x31 || msg==0x44 || msg==0x4e;
    }
    if(service==HR_WMS) return msg==1 || msg==0x20 || msg==0x22 || msg==0x31 || msg==0x32 || msg==0x37;
    return false;
}
static bool hr_cs_dial(const uint8_t *p,size_t n)
{
    uint64_t service;
    return exact(p,n,0x16,4,&service) && service==9;
}
static int hr_write(dev_t dev,struct uio *uio,int flags)
{
    (void)dev;(void)flags;struct hr_record r;
    size_t header=offsetof(struct hr_record,data);
    if(uio_resid(uio)<(user_ssize_t)header)return EINVAL;
    memset(&r,0,sizeof(r));int error=uiomove((caddr_t)&r,(int)header,uio);if(error)return error;
    if(r.version!=HR_VERSION || r.reserved || r.length>HR_MAX || r.length<7 || uio_resid(uio)!=(user_ssize_t)r.length)return EINVAL;
    error=uiomove((caddr_t)r.data,(int)r.length,uio);if(error)return error;
    if(!envelope_ok(r.data,r.length) || r.data[0] || !le16(r.data+1) || !hr_allowed(r.service,le16(r.data+3)))return EINVAL;
    if(r.service==HR_VOICE && le16(r.data+3)==0x44 &&
       (r.length!=11 || r.data[7]!=1 || le16(r.data+8)!=1 || r.data[10]!=0))return EINVAL;
    /* MANAGE_IP_CALLS also includes conference, transfer and end-all.
     * Admit only HOLD/RESUME with exactly one nonzero call ID. */
    if(r.service==HR_VOICE && le16(r.data+3)==0x4e &&
       (r.length!=15 || r.data[7]!=1 || le16(r.data+8)!=1 ||
        (r.data[10]!=0x0c && r.data[10]!=0x0d) ||
        r.data[11]!=0x10 || le16(r.data+12)!=1 || !r.data[14]))return EINVAL;
    int i=hr_index(r.service);if(i<0)return EINVAL;
    /* Do not hold hr_lock across send: QRTR may invoke callbacks inline. The
     * owner closes this port only after any in-flight writer has left. */
    lck_mtx_lock(&hr_lock);
    if(!hr.port || !hr.address[i])error=ENOTCONN;
    else if(r.epoch!=hr.epoch)error=ESTALE;
    else if(i==0 && le16(r.data+3)==0x20 && !voice_route_current() && hr_cs_dial(r.data,r.length))error=ESTALE;
    else {
        uint64_t address=hr.address[i];
        if(i==0)voice_note_request(r.data);
        hr.writers++;lck_mtx_unlock(&hr_lock);
        error=hr.ops->send(hr.port,(uint32_t)(address>>32),(uint32_t)address,r.data,r.length);
        lck_mtx_lock(&hr_lock);hr.writers--;
    }
    lck_mtx_unlock(&hr_lock);return error;
}
static const struct cdevsw hr_cdevsw={.d_open=hr_open,.d_close=hr_close,.d_read=hr_read,.d_write=hr_write,
    .d_ioctl=hr_ioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,.d_mmap=eno_mmap,.d_strategy=eno_strat,.d_type=0};
static void hr_init(void)
{
    int major=cdevsw_add(-1,&hr_cdevsw);
    if(major<0 || !devfs_make_node(makedev(major,0),DEVFS_CHAR,UID_ROOT,GID_WHEEL,0600,"hakios-radio"))
        log_line("radio: device creation failed\n");
}
static void hr_start(const struct qrtr_ops *ops)
{
    hr.ops=ops;struct qrtr_port *port=ops->open(hr_receive,hr_server,NULL);
    lck_mtx_lock(&hr_lock);hr.port=port;lck_mtx_unlock(&hr_lock);
    if(port){(void)ops->lookup(port,HR_VOICE,0,0);(void)ops->lookup(port,HR_WMS,0,0);}
}
static void hr_stop(void)
{
    lck_mtx_lock(&hr_lock);struct qrtr_port *port=hr.port;
    voice_invalidate_idle();hr.address[0]=hr.address[1]=0;hr.epoch++;hr.head=hr.count=0;lck_mtx_unlock(&hr_lock);
    for(;;){lck_mtx_lock(&hr_lock);unsigned writers=hr.writers;
        if(!writers)hr.port=NULL;lck_mtx_unlock(&hr_lock);if(!writers)break;sleep_ms(1);}
    if(port)hr.ops->close(port);
}
