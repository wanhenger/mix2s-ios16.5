"""Replay the actual Internet PDN state machine and IPA rings without a modem."""
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
modem = tests.parent / 'drivers/modem'
src = (modem/'hakios.polaris_baseband.c').read_text()
transport = (modem/'polaris_ims_data.h').read_text()

def cut(text, begin, end):
    start = text.index(begin)
    return text[start:text.index(end, start)]

assert src.count('read_network_status();data_serving_sample();') == 4
assert src.count('data_tick();') == 3 and src.count('data_stop();') == 1
assert src.index('data_stop();') < src.index('ims_wds_close();')
assert src.count('polaris_ipa_path_poll(&S->ipa_path);') == 1

prelude = r'''
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#define REPLY_MAX 4096
#define LOAD(p) __atomic_load_n(p,__ATOMIC_ACQUIRE)
#define STORE(p,v) __atomic_store_n(p,v,__ATOMIC_RELEASE)
#define POLARIS_DATA_HOST_TEST
#define LCK_GRP_DECLARE(n,label) unsigned n
#define LCK_MTX_DECLARE(n,group) unsigned n
#define SYSCTL_PROC(...)
static void lck_mtx_lock(unsigned *p){assert(!*p);*p=1;}
static void lck_mtx_unlock(unsigned *p){assert(*p);*p=0;}
struct sysctl_oid {int pad;};
struct sysctl_req {int *newptr;int old;};
static int sysctl_io_number(struct sysctl_req *req,int old,size_t len,int *p,int *dirty){
    assert(len==4 && !dirty);req->old=old;
    if(req->newptr){if(!p)return EPERM;*p=*req->newptr;}
    return 0;
}
''' + cut(src,'struct qrtr_port;', 'extern void *modem_gl;') + cut(src, 'enum { DMS,', 'static const uint32_t service_ids') + r'''
struct qrtr_port { int n; };
struct polaris_ipa_path { unsigned tx_ready,rx_ready,tables_ready,diag_fault_bits,failure; };
static struct {
    const struct qrtr_ops *ops; struct qrtr_port *port,*ims_wds_port;
    uint64_t address[SERVICES],transport_epoch;
    unsigned stop,panic,mode,home_packet,registered,sim_ready,ipa_complete_sent,nas_status_error;
    struct polaris_ipa_path ipa_path;
    struct { unsigned firmware_started,firmware_stopped,clock_on,clock_off; } ipa_hw;
    unsigned last_qmi_error,reply_length;uint8_t reply[160];
} state;
#define S (&state)
static unsigned bb_cellular_airplane,airplane_offline,ims_home_epoch,ims_card_epoch;
static uint64_t ticks;
static uint64_t now_ms(void){return ticks;}
static void log_line(const char *s,...){(void)s;}
static bool single;
static bool polaris_ipa_path_single_rx(const struct polaris_ipa_path *p){assert(p==&S->ipa_path);return single;}
static bool request(unsigned,unsigned,const uint8_t *,size_t,bool);
static bool ims_transport_open(void);
''' + cut(src,'static uint16_t le16(', 'void polaris_ipa_event(') + cut(src,'static void put16(', 'static uint64_t now_ms(') + cut(src,'static bool envelope_ok(', 'static void location_indication(') + cut(transport,'enum {IMS_WDA_DL_COUNT=', 'static const char *ims_wda_incompatible(')
cases = r'''
#include "hakios.polaris_data.h"
static unsigned controls,opens,closes,starts,stops,up,down,sent,binds,cleans;
static unsigned scenario;
static struct qrtr_port control,ims,net;
static struct qrtr_port *mock_open(receive_fn rx,server_fn server,void *ctx) {
    assert(!data_lock && rx==data_receive && !server && ctx==&pd);++opens;
    return scenario==30?NULL:&net;
}
static void mock_close(struct qrtr_port *port){assert(!data_lock && port==&net);++closes;}
static void field(uint8_t *p,unsigned tag,uint64_t value,unsigned width) {
    size_t n=le16(p+5)+7;assert(n+3+width<=160);
    p[n]=tag;put16(p+n+1,width);
    for(unsigned i=0;i<width;i++)p[n+3+i]=(uint8_t)(value>>(8*i));
    put16(p+5,(unsigned)n-7+3+width);
}
static bool ims_transport_open(void){++binds;return true;}
static bool request(unsigned svc,unsigned msg,const uint8_t *body,size_t n,bool cleanup) {
    assert(svc==WDA && !cleanup && !data_lock && body);
    assert((msg==0x21 && n==11) || (msg==0x20 && n==71));
    ++controls;
    uint8_t *r=S->reply;memset(r,0,160);r[0]=2;
    unsigned protocol=scenario==20 && controls==1?0:5;
    field(r,0x10,0,1);field(r,0x11,2,4);field(r,0x12,protocol,4);field(r,0x13,protocol,4);
    field(r,0x15,10,4);field(r,0x16,scenario==21?62:scenario==22 && controls==2?8192:63,4);
    field(r,0x17,32,4);field(r,0x18,scenario==23?1503:16384,4);field(r,0x1a,0,4);
    S->reply_length=le16(r+5)+7;
    if(scenario==24)++S->transport_epoch;
    return scenario!=25;
}
bool polaris_cell_start(struct polaris_ipa_path *p){assert(!data_lock && p==&S->ipa_path);return scenario!=26;}
void polaris_cell_stop(void){++cleans;}
void polaris_cell_poll(struct polaris_ipa_path *p){assert(!data_lock && p==&S->ipa_path);}
void hakios_cell_session(bool online,uint32_t ip,uint32_t mask,uint32_t gw,uint32_t d1,uint32_t d2,uint32_t mtu) {
    assert(!data_lock && online==polaris_cell_online());
    if(online){++up;assert(ip==0x0a123456 && mask==0xffffff00 && gw==0x0a123401 &&
                            d1==0x08080808 && d2==0x01010101 && mtu==1440);}
    else {++down;assert(!ip && !gw && !mask && !d1 && !d2 && !mtu);}
}
static int mock_send(struct qrtr_port *client,uint32_t node,uint32_t port,const void *data,size_t n) {
    assert(!data_lock && client==&net && node==7 && port==23);
    const uint8_t *q=data;
    assert(envelope_ok(q,n) && q[0]==0 && le16(q+1)==pd.seq);
    uint8_t r[160]={2};memcpy(r+1,q+1,4);
    unsigned msg=le16(q+3);++sent;
    if(msg==0x21){assert(n==14 && le32(q+10)==0x12345678);++stops;return 0;}
    field(r,2,(scenario==8 && msg==0x20) || (scenario==13 && msg==0x85)?0x470001:0,4);
    uint64_t v=0;
    switch(msg) {
    case 0x22:field(r,1,(pd.stage==DATA_PREFLIGHT || scenario==9)?1:2,1);break;
    case 0xa2:assert(n==22 && q[21]==1 && le32(q+10)==4 && le32(q+14)==1);break;
    case 0xaf:assert(n==14 && le32(q+10)==1);break;
    case 0xb0:field(r,0x10,scenario==1?2:1,4);break;
    case 0x4d:assert(n==11 && q[10]==4);break;
    case 0x85:field(r,0x10,scenario==2?0x736d69:0x74656e6d63,scenario==2?3:5);break;
    case 0x20:
        assert(exact(q,n,0x19,1,&v) && v==4 && exact(q,n,0x35,1,&v) && v==1);
        assert(exact(q,n,0x38,4,&v) && v==1 && exact(q,n,0x39,1,&v) && v==1);
        assert(n==(scenario==13?26:34));
        if(scenario!=13)assert(exact(q,n,0x14,5,&v) && v==0x74656e6d63);
        ++starts;
        if(scenario==3)return 0;
        field(r,1,scenario==4?0xffffffffu:0x12345678,4);field(r,0x13,scenario==5?2:1,1);
        field(r,0x12,0x100000004ull,8);break;
    case 0x2d:
        assert(n==14 && le32(q+10)==0xa310);
        field(r,0x1e,scenario==6?0:0x0a123456,4);field(r,0x20,0x0a123401,4);field(r,0x21,0xffffff00,4);
        field(r,0x15,0x08080808,4);field(r,0x16,0x01010101,4);
        field(r,0x29,scenario==7?1501:1440,4);field(r,0x2b,scenario==10?6:4,1);break;
    default:assert(0);
    }
    size_t len=le16(r+5)+7;
    data_receive(NULL,node,port,r,len);data_receive(&pd,node+1,port,r,len);
    data_receive(&pd,node,port+1,r,len);data_receive(&pd,node,port,r,len-1);
    r[1]^=1;data_receive(&pd,node,port,r,len);r[1]^=1;
    r[3]^=1;data_receive(&pd,node,port,r,len);r[3]^=1;assert(!pd.done);
    data_receive(&pd,node,port,r,len);assert(pd.done);
    r[10]^=1;data_receive(&pd,node,port,r,len);assert(pd.reply[10]!=r[10]);
    return 0;
}
static const struct qrtr_ops ops={mock_open,mock_send,NULL,mock_close};
static int enable(int value) {
    struct sysctl_req req={.newptr=&value};
    return data_enable_ctl(NULL,NULL,0,&req);
}
static void check_up(int value){
    struct sysctl_req req={0};
    assert(!data_up_ctl(NULL,NULL,0,&req) && req.old==value && polaris_cell_online()==(bool)value);
    assert(!data_ipv4_ctl(NULL,NULL,0,&req) && req.old==(value?0x0a123456:0));
    assert(!data_wait_ctl(NULL,NULL,0,&req) && (!value || req.old==0));
    req.newptr=&value;assert(data_up_ctl(NULL,NULL,0,&req)==EPERM);
    assert(data_ipv4_ctl(NULL,NULL,0,&req)==EPERM);
    assert(data_wait_ctl(NULL,NULL,0,&req)==EPERM);
}
static void reset(unsigned mode){
    memset(S,0,sizeof(*S));memset(&pd,0,sizeof(pd));
    ticks=100;scenario=mode;single=true;
    controls=opens=closes=starts=stops=up=down=sent=binds=cleans=0;
    bb_cellular_airplane=airplane_offline=ims_home_epoch=ims_card_epoch=0;
    S->ops=&ops;S->port=&control;S->ims_wds_port=&ims;
    for(unsigned i=0;i<SERVICES;i++)S->address[i]=((uint64_t)7<<32)|23;
    S->registered=S->sim_ready=S->ipa_complete_sent=S->home_packet=1;
    S->ipa_path.tx_ready=S->ipa_path.rx_ready=S->ipa_path.tables_ready=1;
    S->ipa_hw.firmware_started=S->ipa_hw.clock_on=1;data_serving_sample();
    assert(!enable(1));
}
static void run(unsigned count){while(count--){data_tick();ticks+=100;}}
int main(void) {
    (void)data_group;reset(0);assert(!enable(0));assert(enable(-1)==EINVAL && enable(2)==EINVAL);
    run(20);assert(!opens && !sent && !controls);check_up(0);
    for(unsigned i=0;i<11;i++){
        reset(0);
        if(!i)S->home_packet=0;
        if(i==1)S->registered=0;
        if(i==2)bb_cellular_airplane=1;
        if(i==3)S->sim_ready=0;
        if(i==4)S->ipa_path.failure=20;
        if(i==5)S->ipa_path.diag_fault_bits=2;
        if(i==6)S->ipa_complete_sent=0;
        if(i==7)ticks+=15000;
        if(i==8)S->address[NAS]=0;
        if(i==9)S->mode=1;
        if(i==10)S->stop=1;
        run(10);assert(!opens && !sent && !controls);check_up(0);
        if(i==6 || i==4 || i==5)assert(pd.waiting==2);
        if(!i || i==1 || i==3 || i==7)assert(pd.waiting==1);
    }
    for(unsigned i=0;i<9;i++){
        reset(0);run(15);check_up(1);assert(up==1 && starts==1 && binds==0);
        if(!i)assert(!enable(0));
        if(i==1)bb_cellular_airplane=1;
        if(i==2){S->home_packet=0;data_serving_sample();}
        if(i==3)++S->transport_epoch;
        if(i==4)++ims_card_epoch;
        if(i==5){assert(!enable(0));assert(!enable(1));}
        if(i==6)ticks+=16000;
        if(i==7){
            const uint8_t ind[]={4,0,0,0x22,0,5,0,1,2,0,1,0};
            data_receive(&pd,7,23,ind,sizeof(ind));
        }
        if(i==8)S->ipa_path.failure=22;
        check_up(0);run(1);assert(down==1 && closes==1 && stops==(i!=3));
    }
    for(unsigned i=1;i<11;i++){
        reset(i);run(15);check_up(0);assert(!up && starts==(i>2));
        if(i==3){assert(!closes);ticks+=31000;data_serving_sample();run(5);assert(starts==1 && closes==1);}
        if(i==4 || i==8)assert(!stops);
        if(i==5 || i==6 || i==7 || i==9 || i==10)assert(stops==1);
    }
    for(unsigned i=20;i<27;i++){
        reset(i);run(15);check_up(i==20);assert(starts==(i==20) && binds==(i==20));
    }
    reset(0);single=false;run(15);check_up(0);assert(!opens);
    reset(13);run(15);check_up(1);ticks+=6000;run(2);check_up(1);assert(starts==1 && up==1);
    data_stop();check_up(0);assert(stops==1 && closes==1 && cleans==1 && down==1);
    reset(30);run(15);assert(!sent);check_up(0);
    puts("PASS mobile PDN client ownership, real settings, consent, home/airplane, WDA, pending and stale transactions");
}
'''

with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    c = work / 'pdn.c'
    c.write_text(prelude+cases)
    for code in (c, tests / 'test-mobile-ipa.c'):
        exe = work / code.stem
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', modem,
                        code, '-o', exe], check=True)
        subprocess.run([exe], cwd=work, check=True, timeout=10)
