/* SDM845 Internet PDN. Only the baseband worker issues requests. The
 * independent QRTR client owns mux 1 and one non-global WDS handle.
 * No modem profiles, roaming preferences or autoconnect settings are written. */
#ifndef HAKIOS_POLARIS_DATA_H
#define HAKIOS_POLARIS_DATA_H
#ifndef POLARIS_DATA_HOST_TEST
#include <sys/errno.h>
#endif
extern bool polaris_cell_start(struct polaris_ipa_path *);
extern void polaris_cell_stop(void);
extern void polaris_cell_poll(struct polaris_ipa_path *);
extern void hakios_cell_session(bool,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
bool polaris_cell_online(void);

enum data_stage {
    DATA_IDLE, DATA_PREFLIGHT, DATA_BIND_MUX, DATA_BIND_SIM, DATA_VERIFY_SIM,
    DATA_FAMILY, DATA_ATTACH, DATA_START, DATA_STATUS, DATA_SETTINGS, DATA_ONLINE
};
static struct {
    int enabled,up,waiting;
    uint32_t generation,active_generation,card,home,detached;
    uint64_t home_until,epoch,peer,retry,deadline;
    struct qrtr_port *port;
    enum data_stage stage;
    uint32_t handle,seq,expected,msg,done,n,ipv4;
    uint8_t reply[REPLY_MAX];
} pd;
static LCK_GRP_DECLARE(data_group,"polaris-internet");
static LCK_MTX_DECLARE(data_lock,&data_group);

/* Nonblocking checks are also used by en1 and the AP. A fast off/on must
 * not resurrect the old session before the worker has torn it down. */
static bool data_current(void) {
    return LOAD(&pd.enabled)==1 && LOAD(&pd.active_generation)==LOAD(&pd.generation) &&
           !LOAD(&bb_cellular_airplane) && !LOAD(&S->panic) && !LOAD(&S->stop) &&
           LOAD(&pd.home_until)>now_ms() && LOAD(&pd.epoch)==LOAD(&S->transport_epoch) &&
           LOAD(&pd.home)==LOAD(&ims_home_epoch) && LOAD(&pd.card)==LOAD(&ims_card_epoch) &&
           LOAD(&pd.peer) && LOAD(&pd.peer)==LOAD(&S->address[WDS]) &&
           LOAD(&S->address[NAS]) && LOAD(&S->address[UIM]) && LOAD(&S->ipa_complete_sent) &&
           !LOAD(&S->ipa_path.failure) && !LOAD(&S->ipa_path.diag_fault_bits) && !LOAD(&pd.detached);
}
bool polaris_cell_online(void) {
    return LOAD(&pd.up)==1 && data_current();
}
static int data_enable_ctl(struct sysctl_oid *oidp,void *arg1,int arg2,struct sysctl_req *req) {
    (void)oidp;(void)arg1;(void)arg2;
    int value=LOAD(&pd.enabled);
    int err=sysctl_io_number(req,value,sizeof(value),&value,NULL);
    if(err || !req->newptr)return err;
    if(value!=0 && value!=1)return EINVAL;
    if(__atomic_exchange_n(&pd.enabled,value,__ATOMIC_ACQ_REL)!=value) {
        __atomic_add_fetch(&pd.generation,1,__ATOMIC_RELEASE);
        log_line("bbdata: enabled=%u\n",(unsigned)value);
    }
    return 0;
}
static int data_up_ctl(struct sysctl_oid *oidp,void *arg1,int arg2,struct sysctl_req *req) {
    (void)oidp;(void)arg1;(void)arg2;
    int value=polaris_cell_online();
    return sysctl_io_number(req,value,sizeof(value),NULL,NULL);
}
static int data_ipv4_ctl(struct sysctl_oid *oidp,void *arg1,int arg2,struct sysctl_req *req) {
    (void)oidp;(void)arg1;(void)arg2;
    uint32_t value=polaris_cell_online()?LOAD(&pd.ipv4):0;
    return sysctl_io_number(req,(int)value,sizeof(value),NULL,NULL);
}
static int data_wait_ctl(struct sysctl_oid *oidp,void *arg1,int arg2,struct sysctl_req *req) {
    (void)oidp;(void)arg1;(void)arg2;
    int value=LOAD(&pd.enabled) && !polaris_cell_online()?LOAD(&pd.waiting):0;
    return sysctl_io_number(req,value,sizeof(value),NULL,NULL);
}
static void data_wait(int value) {
    if(__atomic_exchange_n(&pd.waiting,value,__ATOMIC_ACQ_REL)!=value && value)
        log_line("bbdata: waiting=%u\n",(unsigned)value);
}
SYSCTL_PROC(_kern,OID_AUTO,hakios_data_enabled,CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,NULL,0,
            data_enable_ctl,"I","Opt in to home-network mobile data");
SYSCTL_PROC(_kern,OID_AUTO,hakios_data_up,CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,NULL,0,
            data_up_ctl,"I","Internet WDS session with valid IPv4 settings");
SYSCTL_PROC(_kern,OID_AUTO,hakios_data_ipv4,CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,NULL,0,
            data_ipv4_ctl,"IU","Active modem IPv4 address in host order");
SYSCTL_PROC(_kern,OID_AUTO,hakios_data_wait,CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED,NULL,0,
            data_wait_ctl,"I","Pending mobile data: 1 home, 2 IPA, 3 transport, 4 WDS, 5 retry");

static void data_serving_sample(void) {
    /* NAS serving-system samples are taken every five seconds. Unknown
     * roaming, service loss and unsuccessful reads invalidate immediately. */
    bool home=S->home_packet && S->registered && !S->nas_status_error && !LOAD(&bb_cellular_airplane);
    STORE(&pd.home_until,home?now_ms()+15000:0);
}
static bool data_hardware(void) {
    return LOAD(&pd.enabled)==1 && LOAD(&pd.home_until)>now_ms() && S->home_packet &&
           S->registered && S->sim_ready && !S->mode && !airplane_offline &&
           !LOAD(&bb_cellular_airplane) && !LOAD(&S->panic) && !LOAD(&S->stop) &&
           LOAD(&S->address[NAS]) && LOAD(&S->address[UIM]) && LOAD(&S->address[WDS]) &&
           LOAD(&S->address[WDA]) && LOAD(&S->address[DPM]) && LOAD(&S->address[IPA]) &&
           LOAD(&S->ipa_complete_sent) && S->ipa_hw.firmware_started && !S->ipa_hw.firmware_stopped &&
           S->ipa_hw.clock_on && !S->ipa_hw.clock_off && S->ipa_path.tables_ready &&
           S->ipa_path.rx_ready && S->ipa_path.tx_ready && !LOAD(&S->ipa_path.failure) &&
           !LOAD(&S->ipa_path.diag_fault_bits);
}

/* WDA's DL maximum applies to aggregated packets. The Polaris MPSS has
 * repeatedly reported 63 in this field even for an 8192-byte request.
 * Only permit that reading with a verified non-aggregating RX10 endpoint.
 * Never use it as the MTU, a unit conversion, or evidence of connectivity.
 * The GSI allocation remains 8192 bytes and the decoder checks every frame. */
static bool data_format_valid(const struct ims_wda_format *f) {
    return !ims_wda_protocol_error(f) &&
           ((f->bytes>=1504 && f->bytes<=8192) ||
            (f->bytes==63 && polaris_ipa_path_single_rx(&S->ipa_path)));
}
static bool data_prepare(void) {
    const uint8_t endpoint[]={0x10,8,0,4,0,0,0,1,0,0,0};
    if(!request(WDA,0x21,endpoint,sizeof(endpoint),false) || !data_current())return false;
    struct ims_wda_format first=ims_format_reply(true,"data-initial",false);
    if(first.ul==0 && first.dl==0) {
        /* No shared transport has been configured. DPM and WDA run only
         * on the existing control port, never on the packet client. */
        if(!ims_transport_open() || !data_current())return false;
        const uint8_t format[]={
            0x10,1,0,0,0x11,4,0,2,0,0,0,0x12,4,0,5,0,0,0,0x13,4,0,5,0,0,0,
            0x15,4,0,1,0,0,0,0x16,4,0,0,32,0,0,0x17,8,0,4,0,0,0,1,0,0,0,
            0x19,4,0,0,0,0,0,0x1b,4,0,32,0,0,0,0x1c,4,0,0,64,0,0};
        if(!request(WDA,0x20,format,sizeof(format),false) || !data_current())return false;
        first=ims_format_reply(true,"data-set",false);
    }
    if(!data_format_valid(&first) || !request(WDA,0x21,endpoint,sizeof(endpoint),false) ||
       !data_current())return false;
    struct ims_wda_format current=ims_format_reply(true,"data-readback",false);
    bool ok=data_format_valid(&current) && first.count==current.count && first.bytes==current.bytes &&
            first.tx_count==current.tx_count && first.tx_bytes==current.tx_bytes;
    log_line("bbdata: WDA verified=%u dl_count=%u dl_bytes=%u nonaggregate=%u\n",
             (unsigned)ok,current.count,current.bytes,(unsigned)polaris_ipa_path_single_rx(&S->ipa_path));
    return ok;
}

/* QRTR may deliver synchronously inside send(). Never hold data_lock across
 * send, close, a link notification or an operation on an unrelated client. */
static void data_receive(void *ctx,uint32_t node,uint32_t port,const void *data,size_t n) {
    const uint8_t *p=data;
    if(ctx!=&pd || !frame_ok(p,n) || (((uint64_t)node<<32)|port)!=LOAD(&pd.peer) ||
       LOAD(&pd.epoch)!=LOAD(&S->transport_epoch))return;
    if(p[0]==4 && le16(p+3)==0x22) {
        size_t bytes=0;
        const uint8_t *status=tlv(p,n,1,&bytes);
        if(status && bytes==2 && (status[0]!=2 || status[1]))STORE(&pd.detached,1);
        return;
    }
    lck_mtx_lock(&data_lock);
    if(p[0]==2 && pd.expected && pd.expected==le16(p+1) && pd.msg==le16(p+3) && !pd.done) {
        copy_bytes(pd.reply,p,n);pd.n=(uint32_t)n;pd.done=1;
    }
    lck_mtx_unlock(&data_lock);
}
static unsigned data_seq(void) {
    if(++pd.seq>65535)pd.seq=1;
    return pd.seq;
}
static bool data_send(enum data_stage stage,unsigned msg,const uint8_t *body,size_t n) {
    uint8_t q[144];
    if(n>sizeof(q)-7 || (n && !body) || !data_current() || !pd.port)return false;
    unsigned seq=data_seq();
    q[0]=0;put16(q+1,seq);put16(q+3,msg);put16(q+5,(unsigned)n);
    if(n)copy_bytes(q+7,body,n);
    pd.stage=stage;pd.deadline=now_ms()+(stage==DATA_START?30000:3500);
    lck_mtx_lock(&data_lock);
    pd.expected=seq;pd.msg=msg;pd.done=0;pd.n=0;
    lck_mtx_unlock(&data_lock);
    return data_current() && !S->ops->send(pd.port,(uint32_t)(pd.peer>>32),(uint32_t)pd.peer,q,n+7);
}
static void data_close(void) {
    if(__atomic_exchange_n(&pd.up,0,__ATOMIC_ACQ_REL)) {
        STORE(&pd.ipv4,0);
        hakios_cell_session(false,0,0,0,0,0,0);
        log_line("bbdata: en1 disconnected\n");
    }
    lck_mtx_lock(&data_lock);
    pd.expected=0;pd.done=0;
    lck_mtx_unlock(&data_lock);
    if(pd.port) {
        /* A recycled QRTR peer must never see an earlier generation's
         * handle. DEL_CLIENT also releases an ambiguous pending START. */
        if(pd.handle && pd.handle!=0xffffffffu && pd.peer==LOAD(&S->address[WDS]) &&
           pd.epoch==LOAD(&S->transport_epoch) && !LOAD(&S->panic)) {
            uint8_t stop[]={0,0,0,0x21,0,7,0,1,4,0,0,0,0,0};
            put16(stop+1,data_seq());
            for(unsigned i=0;i<4;i++)stop[10+i]=(uint8_t)(pd.handle>>(8*i));
            int error=S->ops->send(pd.port,(uint32_t)(pd.peer>>32),(uint32_t)pd.peer,stop,sizeof(stop));
            log_line("bbdata: local WDS stop send_errno=%u\n",(unsigned)error);
        }
        S->ops->close(pd.port);pd.port=NULL;
    }
    pd.stage=DATA_IDLE;pd.handle=0;STORE(&pd.peer,0);STORE(&pd.detached,0);
}
static void data_stop(void) {
    data_close();polaris_cell_stop();
}

/* Use the network-provided LTE attach APN if valid. With no advertised
 * APN the modem selects its default Internet profile. Do not copy an IMS
 * or SOS APN, a credential, or a profile index from a different client. */
static bool data_start(bool attached) {
    size_t n=0;const uint8_t *apn=attached?tlv(pd.reply,pd.n,0x10,&n):NULL;
    uint8_t payload[124];size_t at=0;
    if(apn && n) {
        if(n>100 || (n==3 && (((apn[0]|32)=='i' && (apn[1]|32)=='m' && (apn[2]|32)=='s') ||
                              ((apn[0]|32)=='s' && (apn[1]|32)=='o' && (apn[2]|32)=='s'))))return false;
        for(size_t i=0;i<n;i++) {
            unsigned c=apn[i];
            if(!((c>='0' && c<='9') || ((c|32)>='a' && (c|32)<='z') || c=='.' || c=='-'))return false;
        }
        payload[0]=0x14;put16(payload+1,(unsigned)n);copy_bytes(payload+3,apn,n);at=n+3;
    }
    const uint8_t internet[]={0x19,1,0,4,0x35,1,0,1,0x38,4,0,1,0,0,0,0x39,1,0,1};
    copy_bytes(payload+at,internet,sizeof(internet));
    log_line("bbdata: WDS start mux=1 family=4 attached_apn=%u roaming=0\n",(unsigned)(at!=0));
    return data_send(DATA_START,0x20,payload,at+sizeof(internet));
}
static bool data_settings(void) {
    uint64_t ip=0,mask=0,gw=0,dns1=0,dns2=0,mtu=1500,family=4;
    size_t n;
    if(!pd.handle || !exact(pd.reply,pd.n,0x1e,4,&ip) || !(ip>>24) || (ip>>24)==127 || (ip>>24)>=224 ||
       (tlv(pd.reply,pd.n,0x2b,&n) && (!exact(pd.reply,pd.n,0x2b,1,&family) || family!=4)) ||
       (tlv(pd.reply,pd.n,0x29,&n) && (!exact(pd.reply,pd.n,0x29,4,&mtu) || mtu<576 || mtu>1500)))return false;
    (void)exact(pd.reply,pd.n,0x21,4,&mask);(void)exact(pd.reply,pd.n,0x20,4,&gw);
    (void)exact(pd.reply,pd.n,0x15,4,&dns1);(void)exact(pd.reply,pd.n,0x16,4,&dns2);
    if(!data_current())return false;
    STORE(&pd.ipv4,(uint32_t)ip);
    STORE(&pd.up,1);
    data_wait(0);
    hakios_cell_session(true,(uint32_t)ip,(uint32_t)mask,(uint32_t)gw,(uint32_t)dns1,(uint32_t)dns2,(uint32_t)mtu);
    log_line("bbdata: en1 IPv4 configured mtu=%u dns=%u\n",(unsigned)mtu,(unsigned)(dns1!=0 || dns2!=0));
    pd.stage=DATA_ONLINE;pd.retry=now_ms()+5000;
    return data_current();
}
static bool data_advance(void) {
    uint64_t result=0,value=0;
    if(!exact(pd.reply,pd.n,2,4,&result))return false;
    if(result) {
        uint64_t reason=0,verbose=0;
        (void)exact(pd.reply,pd.n,0x10,2,&reason);(void)exact(pd.reply,pd.n,0x11,4,&verbose);
        log_line("bbdata: WDS msg=%04x error=%u reason=%u verbose=%08x\n",
                 pd.msg,(unsigned)(result>>16),(unsigned)reason,(unsigned)verbose);
        if(pd.stage==DATA_ATTACH)return data_start(false);
        return false;
    }
    switch(pd.stage) {
    case DATA_PREFLIGHT: {
        const uint8_t bind[]={0x10,8,0,4,0,0,0,1,0,0,0,0x11,1,0,1};
        return exact(pd.reply,pd.n,1,1,&value) && value==1 &&
               data_send(DATA_BIND_MUX,0xa2,bind,sizeof(bind));
    }
    case DATA_BIND_MUX: {
        const uint8_t primary[]={1,4,0,1,0,0,0};
        return data_send(DATA_BIND_SIM,0xaf,primary,sizeof(primary));
    }
    case DATA_BIND_SIM:return data_send(DATA_VERIFY_SIM,0xb0,NULL,0);
    case DATA_VERIFY_SIM: {
        const uint8_t family[]={1,1,0,4};
        return exact(pd.reply,pd.n,0x10,4,&value) && value==1 &&
               data_send(DATA_FAMILY,0x4d,family,sizeof(family));
    }
    case DATA_FAMILY:return data_send(DATA_ATTACH,0x85,NULL,0);
    case DATA_ATTACH:return data_start(true);
    case DATA_START: {
        size_t n;
        if(!exact(pd.reply,pd.n,1,4,&value) || !value || value==0xffffffffu)return false;
        pd.handle=(uint32_t)value;
        if(tlv(pd.reply,pd.n,0x13,&n) && (!exact(pd.reply,pd.n,0x13,1,&value) || value!=1))return false;
        if(tlv(pd.reply,pd.n,0x12,&n) && (!exact(pd.reply,pd.n,0x12,8,&value) || value!=0x100000004ull))return false;
        return data_send(DATA_STATUS,0x22,NULL,0);
    }
    case DATA_STATUS: {
        const uint8_t ask[]={0x10,4,0,0x10,0xa3,0,0};
        if(!exact(pd.reply,pd.n,1,1,&value) || value!=2)return false;
        if(!LOAD(&pd.up))return data_send(DATA_SETTINGS,0x2d,ask,sizeof(ask));
        pd.stage=DATA_ONLINE;pd.retry=now_ms()+5000;return true;
    }
    case DATA_SETTINGS:return data_settings();
    default:return false;
    }
}
static void data_tick(void) {
    polaris_cell_poll(&S->ipa_path);
    if(!data_hardware() || (pd.port && !data_current())) {
        if(pd.port)data_close();
        data_wait(!LOAD(&pd.enabled) || LOAD(&bb_cellular_airplane)?0:
                  !LOAD(&S->ipa_complete_sent) || S->ipa_path.failure || S->ipa_path.diag_fault_bits?2:
                  !S->sim_ready || !S->registered || !S->home_packet || LOAD(&pd.home_until)<=now_ms()?1:3);
        pd.retry=0;
        return;
    }
    if(!pd.port) {
        if(now_ms()<pd.retry)return;
        data_wait(3);
        pd.retry=now_ms()+15000;
        STORE(&pd.epoch,LOAD(&S->transport_epoch));STORE(&pd.peer,LOAD(&S->address[WDS]));
        STORE(&pd.home,LOAD(&ims_home_epoch));STORE(&pd.card,LOAD(&ims_card_epoch));
        STORE(&pd.active_generation,LOAD(&pd.generation));STORE(&pd.detached,0);
        if(!data_current() || !data_prepare() || !polaris_cell_start(&S->ipa_path)) {
            log_line("bbdata: waiting for transport or en1\n");return;
        }
        pd.port=S->ops->open(data_receive,NULL,&pd);
        if(!pd.port || pd.port==S->port || pd.port==S->ims_wds_port) {
            pd.port=NULL;log_line("bbdata: separate client unavailable\n");return;
        }
        if(data_send(DATA_PREFLIGHT,0x22,NULL,0)){data_wait(4);return;}
    } else if(pd.stage==DATA_ONLINE) {
        if(now_ms()<pd.retry || data_send(DATA_STATUS,0x22,NULL,0))return;
    } else {
        lck_mtx_lock(&data_lock);
        bool ready=pd.done!=0;
        if(ready)pd.expected=0;
        lck_mtx_unlock(&data_lock);
        if(!ready && now_ms()<pd.deadline)return;
        if(ready && data_current() && data_advance())return;
        log_line("bbdata: WDS stage=%u reply=%u disconnected\n",(unsigned)pd.stage,(unsigned)ready);
    }
    /* A failed or timed-out request always retires the entire client.
     * There is no START replay on an uncertain local port. */
    pd.retry=now_ms()+(pd.stage==DATA_START?60000:10000);
    data_close();
    data_wait(5);
}
#endif
