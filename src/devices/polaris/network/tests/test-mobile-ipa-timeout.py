"""Replay IPA initialization at different points in system uptime with a mock clock."""
from pathlib import Path
import subprocess
import tempfile


base = Path(__file__).resolve().parents[1]
src = (base / "drivers/modem/hakios.polaris_baseband.c").read_text()


def section(start, end):
    pos = src.index(start)
    return src[pos:src.index(end, pos)]


prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LOAD(p) __atomic_load_n(p,__ATOMIC_ACQUIRE)
#define STORE(p,v) __atomic_store_n(p,v,__ATOMIC_RELEASE)
#define REPLY_MAX 4096
''' + section('struct qrtr_port;', 'extern void *modem_gl;') + section(
    'enum { DMS,', '#define SESSION ') + r'''
struct qrtr_port { unsigned id; };
static struct qrtr_port control;
static struct {
    const struct qrtr_ops *ops;
    struct qrtr_port *port,*ims_wds_port;
    uint64_t address[SERVICES],expected_address;
    unsigned expected_tx,expected_msg,expected_ims_wds,done,stop,panic,persistent;
    unsigned reply_length,last_qmi_error,responses,malformed,timeouts,sequence;
    unsigned pdc_reports,pdc_active_bytes[2],pdc_pending_bytes[2],pdc_errors[2];
    uint8_t reply[REPLY_MAX];
} state;
#define S (&state)
static int bb_cellular_airplane;
static uint8_t ims_active_profile[124];
static unsigned ims_active_profile_bytes,ims_active_profile_sequence;
static void log_line(const char *fmt,...){(void)fmt;}
#define location_indication(...) assert(0)
#define carrier_indication(...) assert(0)
#define ims_status_indication(...) assert(0)
#define ims_config_indication(...) assert(0)
#define ims_dsd_indication(...) assert(0)
#define voice_nas_indication(...) assert(0)
#define voice_route_changed() assert(0)
static uint64_t ticks,started;
static uint64_t now_ms(void){ return ticks; }
static void sleep_ms(unsigned);
'''

production = (
    section('static uint16_t le16(', 'void polaris_ipa_event(')
    + section('static void put16(', 'static uint64_t now_ms(')
    + section('static bool envelope_ok(', 'static void location_indication(')
    + section('static void receive(', 'static void server(')
    + section('static bool ims_wds_start_ok(', 'static bool ims_wds_request(')
    + section('static size_t ipa_init_payload(', '#include "hakios.polaris_radio.h"')
)

tests = r'''
enum scenario {
    ACK, SLOW_ACK, SILENT, STOP, PANIC, PEER_CHANGED, WRONG_PEER, NOISE_THEN_ACK,
    QMI_ERROR, SEND_ERROR, ORDINARY, SCENARIOS
};
static enum scenario mode;
static unsigned sends;
static uint8_t reply[]={
    2,0,0,0x21,0,25,0, 2,4,0,0,0,0,0,
    0x10,4,0,12,0,0,0, 0x11,4,0,12,0,0,0, 0x12,1,0,1
};

static int send_mock(struct qrtr_port *client,uint32_t node,uint32_t port,
                     const void *data,size_t length) {
    const uint8_t *q=data;
    assert(client==&control && node==0 && port==29 && sends++==0);
    assert(envelope_ok(q,length) && !q[0] && le16(q+1)==S->expected_tx);
    assert(!S->expected_ims_wds && S->expected_address==29);
    if(mode==ORDINARY) assert(length==7 && le16(q+3)==0x24);
    else assert(length>7 && le16(q+3)==0x21);
    memcpy(reply+1,q+1,4);
    reply[10]=reply[12]=0;
    return mode==SEND_ERROR ? 5 : 0;
}
static const struct qrtr_ops ops={.send=send_mock};

static void sleep_ms(unsigned ms) {
    ticks+=ms;
    uint64_t elapsed=ticks-started;
    assert(ms && elapsed<=30000 && S->expected_tx && !S->done);
    if(mode==SLOW_ACK && elapsed==29990) receive(NULL,0,29,reply,sizeof(reply));
    if(mode==NOISE_THEN_ACK && elapsed==40) receive(NULL,0,29,reply,sizeof(reply));
    if(elapsed!=20) return;
    switch(mode) {
    case ACK: receive(NULL,0,29,reply,sizeof(reply)); break;
    case STOP: S->stop=1; break;
    case PANIC: S->panic=1; break;
    case PEER_CHANGED: S->address[IPA]=30; break;
    case WRONG_PEER:
    case NOISE_THEN_ACK:
        receive(NULL,1,29,reply,sizeof(reply));
        receive(NULL,0,94,reply,sizeof(reply)); /* Modem's indication client. */
        receive(&S->ims_wds_port,0,29,reply,sizeof(reply));
        reply[1]^=1; receive(NULL,0,29,reply,sizeof(reply)); reply[1]^=1;
        reply[3]^=1; receive(NULL,0,29,reply,sizeof(reply)); reply[3]^=1;
        receive(NULL,0,29,reply,sizeof(reply)-1);
        assert(!S->done && !S->reply_length);
        break;
    case QMI_ERROR:
        reply[10]=1; reply[12]=94;
        receive(NULL,0,29,reply,sizeof(reply));
        break;
    default: break;
    }
}

static void run(uint64_t uptime,enum scenario scenario) {
    memset(S,0,sizeof(*S));
    S->persistent=1; S->port=&control; S->ops=&ops;
    S->address[IPA]=29; S->address[NAS]=29;
    ticks=started=uptime; sends=0; mode=scenario;
    uint8_t payload[192];
    size_t length=ipa_init_payload(payload,sizeof(payload));
    assert(length);
    bool ok=mode==ORDINARY ? request(NAS,0x24,NULL,0,false) :
                             request(IPA,0x21,payload,length,false);
    unsigned expected=20;
    if(mode==SLOW_ACK) expected=29990;
    if(mode==SILENT || mode==WRONG_PEER) expected=30000;
    if(mode==NOISE_THEN_ACK) expected=40;
    if(mode==SEND_ERROR) expected=0;
    if(mode==ORDINARY) expected=2500;
    if(ticks-started!=expected) {
        fprintf(stderr,"IPA replay mode=%u uptime=%llu waited=%llu expected=%u ms\n",
                (unsigned)mode,(unsigned long long)started,
                (unsigned long long)(ticks-started),expected);
        assert(ticks-started==expected);
    }
    assert(sends==1 && !S->expected_tx);
    assert(ok==(mode==ACK || mode==SLOW_ACK || mode==NOISE_THEN_ACK));
    assert(S->last_qmi_error==(ok ? 0u : mode==QMI_ERROR ? 94u : UINT32_MAX));
    if(ok || mode==QMI_ERROR) {
        assert(S->responses==1 && S->done && S->reply_length==sizeof(reply));
        assert(!memcmp(S->reply,reply,sizeof(reply)));
    } else {
        /* A response delivered after retirement must not revive the request. */
        receive(NULL,0,29,reply,sizeof(reply));
        assert(!S->responses && !S->done && !S->reply_length);
    }
}
int main(void) {
    const uint64_t starts[]={31780,74990,75000,100956,180000,UINT64_C(0xffffffff)-10};
    for(size_t i=0;i<sizeof(starts)/sizeof(starts[0]);i++)
        for(unsigned j=0;j<SCENARIOS;j++) run(starts[i],(enum scenario)j);
    puts("PASS IPA INIT_DRIVER relative timeout, delayed ACK, cancellation, reply isolation and errors");
}
'''

with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / "ipa-timeout"
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-x", "c", "-", "-o", exe],
                   text=True, input=prefix + production + tests, check=True)
    subprocess.run([exe], check=True, timeout=10)
