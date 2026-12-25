/* Polaris: reuse the live SDM845 MPSS QRTR link. No modem reset or NV writes.
 * Wire definitions: libqmi 1.36.0 data/qmi-service-{dms,uim,nas,loc}.json.
 * This bounded diagnostic owns only its QRTR client and LOC session 0x57.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "polaris_uim.h"
#include "polaris_ipa.h"
#include "polaris_ipa_fw.h"
#include "polaris_ipa_path.h"
#include "polaris_sysctl.h"

struct qrtr_port;
typedef void (*receive_fn)(void *, uint32_t, uint32_t, const void *, size_t);
typedef void (*server_fn)(void *, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
struct qrtr_ops {
    struct qrtr_port *(*open)(receive_fn, server_fn, void *);
    int (*send)(struct qrtr_port *, uint32_t, uint32_t, const void *, size_t);
    int (*lookup)(struct qrtr_port *, uint32_t, uint32_t, uint32_t);
    void (*close)(struct qrtr_port *);
};
extern void *modem_gl;
extern volatile bool modem_glink_up;
extern const struct qrtr_ops *mi8_glink_qrtr_ops(void *);
extern int mi8_glink_qrtr_publish(void *,struct qrtr_port *,uint32_t,uint32_t,uint32_t);
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t, uint64_t *);
extern void delay_for_interval(uint32_t, uint32_t);


extern void thread_terminate_self(void);
extern void loader_log_line(const char *);
extern void bb_wifi_resume(void);
extern int bb_cellular_up,bb_cellular_registered,bb_cellular_bars,bb_cellular_dbm,bb_cellular_radio;
extern int bb_cellular_airplane;
extern char bb_cellular_operator[40];

enum { DMS, UIM, NAS, LOC, PDS, PDC, IPA, IMSA, IMSCFG, WDS, WDA, DPM, DSD, SERVICES };
static const uint32_t service_ids[SERVICES]={2,11,3,16,6,36,49,33,18,1,26,47,42};
#define SESSION 0x57
static uint8_t ims_active_profile[124];
static unsigned ims_active_profile_bytes,ims_active_profile_sequence;
static void carrier_indication(const uint8_t *,size_t);
static void ims_status_indication(const uint8_t *,size_t);
static void ims_config_indication(const uint8_t *,size_t);
static void ims_config_changed(void);
static void ims_dsd_indication(const uint8_t *,size_t);
static bool ims_search_access_ready(void);
static bool voice_idle_now(void);
static uint32_t ims_config_epoch,ims_home_epoch,ims_card_epoch;
static void ims_status_reset(void);
static void ims_status_peer_changed(void);
static void voice_nas_peer_changed(void);
static void voice_nas_indication(uint64_t,const uint8_t *,size_t);
static void voice_route_changed(void);
static void voice_cs_begin_sample(void);
static void voice_cs_record_serving(const uint8_t *,size_t);
#define REPLY_MAX 4096
#define LOC_WINDOW_MS 70000u
#define LOC_STOP_AT_MS 130000u
#define UI_STOP_AT_MS 160000u
#define LOAD(p) __atomic_load_n((p),__ATOMIC_ACQUIRE)
#define STORE(p,v) __atomic_store_n((p),(v),__ATOMIC_RELEASE)
struct bb_state {
    const struct qrtr_ops *ops;
    struct qrtr_port *port,*ims_wds_port;
    uint64_t address[SERVICES], expected_address, transport_epoch;
    uint32_t alive, stop, panic, done, expected_tx, expected_msg, expected_ims_wds, reply_length;
    uint32_t sequence, malformed, responses, timeouts, reports, fixes, sv_reports, nmea;
    uint32_t loc_started, loc_start_attempted, loc_stop_ok, engine, engine_events;
    uint32_t engine_on_events,registration_raw,status_samples,nas_status_error,home_packet;
    uint32_t loc_begin_ms,loc_end_ms;
    char last_nmea[128];
    char nmea_gga[100],nmea_gsv[100];
    uint32_t gga_count,gsv_count,position_has_accuracy,position_has_time;
    uint32_t pref_error,pref_present,pref_rat,pref_network,pref_domain,pref_emergency;
    uint64_t pref_band,pref_lte_band;
    uint32_t system_error,system_present,system_gsm,system_wcdma,system_lte,signal_error;
    uint32_t sv_peak,sv_tracking_peak,sv_snr_max,sv_recorded;
    uint8_t sv_record[28];
    uint32_t nmea_mask_seen,nmea_mask_status,nmea_mask_valid,nmea_mask;
    uint32_t nmea_original,nmea_original_valid,nmea_config_attempted,nmea_config_ack,nmea_config_verified;
    uint32_t nmea_restore_ack,nmea_restore_verified;
    uint32_t ui_ready,ui_updates,ui_peak_bars,ui_ever_registered;
    char network_name[40],revision[100];
    struct bb_sysctl_oid firmware_oid;
    char published_revision[100];
    uint32_t firmware_published;
    uint32_t persistent;
    uint32_t mode, online_attempted, online_ack, registered, sim_ready, last_qmi_error;
    uint32_t direct_online_error, low_power_error, second_online_error, provision_attempted, provision_ack;
    struct polaris_uim_choice sim;
    struct qrtr_port *ipa_host;
    uint32_t ipa_published,ipa_register_requests,ipa_modem_ready_requests,ipa_unknown_requests,ipa_bad_requests;
    uint32_t ipa_init_attempted,ipa_init_ack,ipa_init_error;
    uint32_t ipa_complete_sent,ipa_unknown_message,ipa_bad_kind;
    uint32_t ipa_uc_ack,ipa_registration_ack,ipa_config_requests;
    uint64_t ipa_indication_peer;
    uint32_t pdc_reports,pdc_errors[2],pdc_active_bytes[2],pdc_pending_bytes[2];
    struct polaris_ipa_state ipa_hw;
    struct polaris_ipa_path ipa_path;
    uint64_t latitude, longitude, utc_ms;
    uint32_t accuracy, position_status;
    uint8_t reply[REPLY_MAX];
};
struct bb_state bb_state;
#define S (&bb_state)
_Static_assert(sizeof(struct bb_state)<=8192,"pinned BSS reservation");

/* Local ELF formatter; do not call Darwin's variadic functions with ELF varargs. */
static void log_line(const char *fmt,...)
{
    char line[360], *at=line, *end=line+sizeof(line)-1;
    __builtin_va_list args; __builtin_va_start(args,fmt);
    while (*fmt && at<end) {
        if (*fmt++!='%') { *at++=fmt[-1]; continue; }
        unsigned width=0,wide=0;
        while (*fmt>='0' && *fmt<='9') width=width*10+(unsigned)(*fmt++-'0');
        while (*fmt=='l') { wide++; fmt++; }
        char kind=*fmt++;
        if (kind=='s') {
            const char *p=__builtin_va_arg(args,const char *);
            while (*p && at<end) *at++=*p++;
        } else {
            uint64_t value=wide?__builtin_va_arg(args,uint64_t):__builtin_va_arg(args,unsigned);
            unsigned base=kind=='x'?16:10,n=0; char digits[32];
            do { unsigned d=(unsigned)(value%base); digits[n++]=(char)(d<10?'0'+d:'a'+d-10); value/=base; } while (value && n<sizeof(digits));
            while (width>n && at<end) { *at++='0'; width--; }
            while (n && at<end) *at++=digits[--n];
        }
    }
    __builtin_va_end(args); *at=0; loader_log_line(line);
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0]|(uint16_t)p[1]<<8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)le16(p)|(uint32_t)le16(p+2)<<16; }
void polaris_ipa_event(const char *label,uint32_t a,uint32_t b,uint32_t c,uint32_t d) {
    log_line("bbgnss: IPA hw %s a=%08x b=%08x c=%08x d=%08x\n",label,a,b,c,d);
}
static void put16(uint8_t *p,unsigned v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void copy_bytes(void *out,const void *in,size_t n) { uint8_t *d=out; const uint8_t *s=in; while(n--) *d++=*s++; }
static uint64_t now_ms(void) { uint64_t n; absolutetime_to_nanoseconds(mach_absolute_time(),&n); return n/1000000; }
static void sleep_ms(unsigned ms) { delay_for_interval(ms,1000000); }
static int airplane_offline, airplane_resume_pending;
static uint64_t airplane_retry_at;
static void clear_cellular(void)
{
    voice_route_changed();
    ims_status_reset();
    STORE(&bb_cellular_up,0);STORE(&bb_cellular_registered,0);
    STORE(&bb_cellular_bars,0);STORE(&bb_cellular_dbm,0);STORE(&bb_cellular_radio,0);
    bb_cellular_operator[0]=0;S->ui_ready=0;
}
static void publish_cellular(int dbm,unsigned radio)
{
    /* The accepted UI hook forces one bar for an unknown reading. Publish
     * only a complete, actually registered sample with a measured signal. */
    if(!S->registered || !S->sim_ready || S->mode!=0 || dbm<-150 || dbm>-30 || !radio || LOAD(&S->stop) ||
       LOAD(&bb_cellular_airplane) || airplane_offline) {clear_cellular();return;}
    unsigned bars=dbm<-120?1u:dbm<-110?2u:dbm<-100?3u:4u;
    STORE(&bb_cellular_up,0);STORE(&bb_cellular_registered,0);
    size_t i=0;while(i<sizeof(bb_cellular_operator)-1 && S->network_name[i]) {bb_cellular_operator[i]=S->network_name[i];i++;}
    bb_cellular_operator[i]=0;
    STORE(&bb_cellular_dbm,dbm);STORE(&bb_cellular_radio,(int)radio);STORE(&bb_cellular_bars,(int)bars);
    STORE(&bb_cellular_registered,1);STORE(&bb_cellular_up,1);
    S->ui_ready=1;S->ui_updates++;S->ui_ever_registered=1;if(bars>S->ui_peak_bars) S->ui_peak_bars=bars;
}

/* Validate the entire envelope before exposing any field. Duplicate TLVs are invalid. */
static bool envelope_ok(const uint8_t *p,size_t n)
{
    uint64_t seen[4]={0,0,0,0};
    if (!p || n<7 || n>REPLY_MAX || (p[0]!=0 && p[0]!=2 && p[0]!=4) || le16(p+5)!=n-7) return false;
    for(size_t at=7;at<n;) {
        if(n-at<3) return false;
        unsigned type=p[at],len=le16(p+at+1); at+=3;
        uint64_t mask=(uint64_t)1<<(type&63);
        if(len>n-at || (seen[type>>6]&mask)) return false;
        seen[type>>6]|=mask; at+=len;
    }
    return true;
}
static bool frame_ok(const uint8_t *p,size_t n) { return envelope_ok(p,n) && p[0]!=0; }
static const uint8_t *tlv(const uint8_t *p,size_t n,unsigned type,size_t *length)
{
    for(size_t at=7;at<n;) {
        unsigned id=p[at],len=le16(p+at+1); at+=3;
        if(id==type) { *length=len; return p+at; }
        at+=len;
    }
    *length=0; return NULL;
}
static bool exact(const uint8_t *p,size_t n,unsigned type,unsigned size,uint64_t *out)
{
    size_t len; const uint8_t *v=tlv(p,n,type,&len);
    if(!v || len!=size || size>8) return false;
    uint64_t x=0; for(unsigned i=0;i<size;i++) x|=(uint64_t)v[i]<<(8*i);
    *out=x; return true;
}
static void location_indication(const uint8_t *p,size_t n)
{
    unsigned msg=le16(p+3); uint64_t status,id,lat,lon,timestamp=0,accuracy=0;
    if(msg==0x24) {
        if(!exact(p,n,1,4,&status) || !exact(p,n,2,1,&id) || id!=SESSION) return;
        S->reports++; S->position_status=(uint32_t)status;
        bool coords=exact(p,n,0x10,8,&lat) && exact(p,n,0x11,8,&lon);
        bool acc=exact(p,n,0x12,4,&accuracy), stamp=exact(p,n,0x25,8,&timestamp);
        bool valid=status==0 && coords &&
            (lat&0x7fffffffffffffffull)<=0x4056800000000000ull &&
            (lon&0x7fffffffffffffffull)<=0x4066800000000000ull;
        if(valid) {
            S->fixes++; S->latitude=lat; S->longitude=lon; S->utc_ms=timestamp; S->accuracy=(uint32_t)accuracy;
            S->position_has_accuracy=acc;S->position_has_time=stamp;
        }
        if(S->reports<=4 || S->reports%10==0 || (valid && S->fixes<=20))
            log_line("bbgnss: position status=%u session=%u valid=%u lat=%016llx lon=%016llx accuracy=%08x has_accuracy=%u utc_ms=%llu has_time=%u\n",
                (unsigned)status,(unsigned)id,(unsigned)valid,coords?lat:0,coords?lon:0,(unsigned)accuracy,(unsigned)acc,timestamp,(unsigned)stamp);
    } else if(msg==0x25) {
        size_t len; const uint8_t *v=tlv(p,n,0x10,&len);
        if(!v || len<1 || (size_t)v[0]*28+1!=len) { S->malformed++; return; }
        S->sv_reports++;
        unsigned tracking=0;
        if(v[0]>S->sv_peak) S->sv_peak=v[0];
        for(unsigned i=0;i<v[0];i++) {
            const uint8_t *sv=v+1+28*i;uint32_t mask=le32(sv),snr=le32(sv+24);
            if((mask&8) && le32(sv+11)==2) tracking++;
            if(!S->sv_recorded || ((mask&128) && snr>S->sv_snr_max && snr<=0x42c80000u)) {
                copy_bytes(S->sv_record,sv,28);S->sv_recorded=1;
            }
            if((mask&128) && snr>S->sv_snr_max && snr<=0x42c80000u) S->sv_snr_max=snr;
        }
        if(tracking>S->sv_tracking_peak) S->sv_tracking_peak=tracking;
        if(S->sv_reports<=3 || S->sv_reports%15==0) log_line("bbgnss: satellites count=%u reports=%u\n",(unsigned)v[0],S->sv_reports);
    } else if(msg==0x26) {
        size_t len; const uint8_t *v=tlv(p,n,1,&len); if(!v || !len) return;
        S->nmea++;
        size_t used=0;
        while(used<len && used<sizeof(S->last_nmea)-1 && v[used]>=32 && v[used]<127) { S->last_nmea[used]=(char)v[used]; used++; }
        S->last_nmea[used]=0;
        if(len>=6 && v[0]=='$' && v[3]=='G' && ((v[4]=='G' && v[5]=='A') || (v[4]=='S' && v[5]=='V'))) {
            char *sample=v[4]=='G'?S->nmea_gga:S->nmea_gsv;
            size_t count=used<99?used:99;copy_bytes(sample,S->last_nmea,count);sample[count]=0;
            if(v[4]=='G') S->gga_count++;else S->gsv_count++;
        }
        if(S->nmea<=8) {
            char text[128]; size_t used=0;
            while(used<len && used<sizeof(text)-1 && v[used]>=32 && v[used]<127) { text[used]=(char)v[used]; used++; }
            text[used]=0; log_line("bbgnss: nmea %s\n",text);
        }
    } else if(msg==0x2b && exact(p,n,1,4,&status)) {
        unsigned previous=S->engine;
        S->engine=(uint32_t)status; S->engine_events++;
        if(status==1) S->engine_on_events++;
        if(previous!=status || S->engine_events<=3)
            log_line("bbgnss: engine=%u events=%u\n",(unsigned)status,S->engine_events);
    } else if(msg==0x3f && exact(p,n,1,4,&status)) {
        uint64_t mask;S->nmea_mask_seen=1;S->nmea_mask_status=(uint32_t)status;
        if(status==0 && exact(p,n,0x10,4,&mask)) {S->nmea_mask=(uint32_t)mask;S->nmea_mask_valid=1;}
    } else if((msg==0x3b || msg==0x4b) && exact(p,n,1,4,&status)) {
        uint64_t value=0; bool present=exact(p,n,0x10,4,&value);
        log_line("bbgnss: loc query=%04x status=%u value=%u present=%u\n",msg,(unsigned)status,(unsigned)value,(unsigned)present);
    }
}
static void receive(void *ctx,uint32_t node,uint32_t port,const void *data,size_t n)
{
    const uint8_t *p=data; uint64_t address=(uint64_t)node<<32|port;
    bool bearer=ctx==&S->ims_wds_port;
    if(ctx && !bearer)return;
    if(!frame_ok(p,n)) { S->malformed++; return; }
    if(p[0]==4) {
        if(bearer)return;
        unsigned event=le16(p+3);
        if((address==LOAD(&S->address[UIM]) && (event==0x32 || event==0x33 || event==0x48)) ||
           (address==LOAD(&S->address[IMSA]) && (event==0x23 || event==0x24 || event==0x26 || event==0x2b)) ||
           (address==LOAD(&S->address[NAS]) && (event==0x4e || event==0x68)) ||
           (address==LOAD(&S->address[IMSCFG]) && (event==0x91 || event==0x99)))
            voice_route_changed();
        if(address==LOAD(&S->address[LOC])) location_indication(p,n);
        if(address==LOAD(&S->address[PDC]))carrier_indication(p,n);
        if(address==LOAD(&S->address[IMSA]))ims_status_indication(p,n);
        if(address==LOAD(&S->address[IMSCFG]))ims_config_indication(p,n);
        if(address==LOAD(&S->address[DSD]))ims_dsd_indication(p,n);
        if(address==LOAD(&S->address[NAS]))voice_nas_indication(address,p,n);
        if(address==LOAD(&S->address[PDC]) && le16(p+3)==0x28){
            uint64_t error=0,token=0;
            if(exact(p,n,1,2,&error) && !error && exact(p,n,0x10,4,&token) && token==0x9300){
                size_t bytes;const uint8_t *description=tlv(p,n,0x12,&bytes);
                if(description && bytes && (size_t)description[0]+1==bytes && bytes<=121){
                    char name[121];for(size_t i=1;i<bytes;i++)name[i-1]=description[i]>=32 && description[i]<127?description[i]:'?';
                    name[bytes-1]=0;log_line("voice-net: active modem profile=%s\n",name);
                }
            }
        }
        if(address==LOAD(&S->address[PDC]) && le16(p+3)==0x22) {
            uint64_t token,error;
            if(exact(p,n,0x10,4,&token) && token>=0x9200 && token<=0x9201 && exact(p,n,1,2,&error)) {
                unsigned i=(unsigned)token-0x9200;size_t len;
                const uint8_t *v=tlv(p,n,0x11,&len);
                unsigned active=v && len && (size_t)v[0]+1==len?v[0]:0;
                if(i==1 && !error && active && active<=sizeof(ims_active_profile)){copy_bytes(ims_active_profile,v+1,active);__atomic_store_n(&ims_active_profile_bytes,active,__ATOMIC_RELEASE);__atomic_add_fetch(&ims_active_profile_sequence,1,__ATOMIC_RELEASE);}
                v=tlv(p,n,0x12,&len);
                unsigned pending=v && len && (size_t)v[0]+1==len?v[0]:0;
                S->pdc_reports++;S->pdc_errors[i]=(unsigned)error;
                S->pdc_active_bytes[i]=active;S->pdc_pending_bytes[i]=pending;
                log_line("bbgnss: PDC type=%u error=%u active_bytes=%u pending_bytes=%u\n",i,(unsigned)error,active,pending);
            }
        }
        return;
    }
    uint32_t tx=LOAD(&S->expected_tx);
    if(p[0]==2 && tx && tx==le16(p+1) && bearer==S->expected_ims_wds &&
       address==S->expected_address && le16(p+3)==S->expected_msg && !LOAD(&S->done)) {
        copy_bytes(S->reply,p,n); S->reply_length=(uint32_t)n; STORE(&S->done,1);
    }
}
static void server(void *ctx,bool arrived,uint32_t service,uint32_t version,uint32_t instance,uint32_t node,uint32_t port)
{
    (void)ctx; if(!port) return;
    uint64_t address=(uint64_t)node<<32|port;
    for(unsigned i=0;i<SERVICES;i++) if(service_ids[i]==service) {
        if(instance!=(i==IPA?2u:0u)) return;
        bool changed;
        if(arrived) changed=__atomic_exchange_n(&S->address[i],address,__ATOMIC_ACQ_REL)!=address;
        else { uint64_t expected=address; changed=__atomic_compare_exchange_n(&S->address[i],&expected,0,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE); }
        if(changed && (i==WDS || i==WDA || i==DPM || i==DSD || i==IPA))
            __atomic_add_fetch(&S->transport_epoch,1,__ATOMIC_RELEASE);
        if(changed && i==IPA){
            STORE(&S->ipa_indication_peer,0);
            STORE(&S->ipa_registration_ack,0);STORE(&S->ipa_uc_ack,0);
            STORE(&S->ipa_init_ack,0);STORE(&S->ipa_complete_sent,0);
        }
        if(changed && i==IMSA)ims_status_peer_changed();
        if(changed && (i==NAS || i==IMSA || i==IMSCFG || i==UIM || i==PDC))voice_route_changed();
        if(changed && i==IMSCFG)__atomic_add_fetch(&ims_config_epoch,1,__ATOMIC_RELEASE);
        if(changed && (i==UIM || i==PDC || i==NAS))__atomic_add_fetch(&ims_home_epoch,1,__ATOMIC_RELEASE);
        if(changed && (i==IMSCFG || i==UIM || i==PDC || i==NAS))ims_config_changed();
        if(changed && i==NAS)voice_nas_peer_changed();
        if(changed && !arrived && i==NAS)clear_cellular();
        log_line("bbgnss: service=%u version=%u instance=%u node=%u port=%u arrived=%u\n",service,version,instance,node,port,(unsigned)arrived);
    }
}
/* SDM845 ipa_mhi_handle_ipa_config_req() consumes the MHI sync options
 * only on non-GSI transports. On Polaris they are a notification. Check
 * the original ipa_config_req_msg_v01 wire widths before acknowledging. */
static unsigned ipa_gsi_config(const uint8_t *p,size_t n){
    if(n>7+102)return 1;
    for(size_t at=7;at<n;){
        unsigned tag=p[at],width=le16(p+at+1);
        if(tag<0x10 || tag>0x1e)return 94;
        if(width!=(tag==0x11?1u:4u))return 1;
        if(tag==0x11 && p[at+3]>1)return 48;
        at+=3+width;
    }
    return 0;
}
static unsigned ipa_limit(const uint8_t *p,size_t n,unsigned tag,unsigned width){
    uint64_t value;
    return exact(p,n,tag,width,&value)?(unsigned)value:0xffffffffu;
}
static void ipa_config_observe(const uint8_t *p,size_t n){
    unsigned tags=0;
    for(size_t at=7;at<n;at+=3+le16(p+at+1))tags|=1u<<(p[at]-0x10);
    log_line("bbgnss: IPA config tags=%x peripheral=%u max_frame=%u dl_packets=%u dl_bytes=%u ul_fifo=%u dl_fifo=%u dl_buffer=%u\n",
        tags,ipa_limit(p,n,0x10,4),ipa_limit(p,n,0x12,4),ipa_limit(p,n,0x16,4),ipa_limit(p,n,0x17,4),
        ipa_limit(p,n,0x1c,4),ipa_limit(p,n,0x1d,4),ipa_limit(p,n,0x1e,4));
}
static void ipa_init_observe(const uint8_t *p,size_t n){
    log_line("bbgnss: IPA init control_endpoint=%u default_endpoint=%u pending=%u\n",
             ipa_limit(p,n,0x10,4),ipa_limit(p,n,0x11,4),ipa_limit(p,n,0x12,1));
}
/* A syntax ACK does not mean AP hardware is ready. Only the worker can
 * send INIT_COMPLETE after the firmware, tables and both GSI paths pass. */
static void ipa_receive(void *ctx,uint32_t node,uint32_t port,const void *data,size_t n)
{
    (void)ctx;const uint8_t *p=data;
    uint64_t peer=LOAD(&S->address[IPA]);
    if(!peer || !port || node!=(uint32_t)(peer>>32) || !envelope_ok(p,n) || p[0]!=0) { S->ipa_bad_requests++;S->ipa_bad_kind=p&&n?p[0]:255;return; }
    unsigned msg=le16(p+3),error=0;
    bool subscribed=true;
    if(msg==0x20){
        S->ipa_register_requests++;
        size_t bytes;const uint8_t *flag=tlv(p,n,0x10,&bytes);
        if(flag && (bytes!=1 || *flag>1))error=1;
        else if(flag)subscribed=*flag!=0;
    }
    else if(msg==0x27){
        S->ipa_config_requests++;error=ipa_gsi_config(p,n);
        if(!error && S->ipa_config_requests<=2)ipa_config_observe(p,n);
    }
    else if(msg==0x35){
        S->ipa_modem_ready_requests++;
        uint64_t ready;
        if(!exact(p,n,1,1,&ready) || ready>1)error=1;
        else subscribed=ready!=0;
    }
    else { S->ipa_unknown_requests++;S->ipa_unknown_message=msg;error=94; }
    uint8_t reply[14]={2,0,0,0,0,7,0,2,4,0,0,0,0,0};
    put16(reply+1,le16(p+1));put16(reply+3,msg);
    put16(reply+10,error?1:0);put16(reply+12,error);
    int result=S->ops->send(S->ipa_host,node,port,reply,sizeof(reply));
    if(!result && !error && peer==LOAD(&S->address[IPA])){
        if(msg==0x35)STORE(&S->ipa_uc_ack,subscribed?1u:0u);
        if(msg==0x20){
            STORE(&S->ipa_indication_peer,subscribed?((uint64_t)node<<32|port):0);
            STORE(&S->ipa_registration_ack,subscribed?1u:0u);
        }
    }
    if(S->ipa_register_requests+S->ipa_config_requests+S->ipa_modem_ready_requests+S->ipa_unknown_requests<=8)
        log_line("bbgnss: IPA host request=%04x reply_error=%u send_errno=%u bytes=%u client_port=%u service_port=%u registered=%u uc_ready=%u\n",
                 msg,error,(unsigned)result,(unsigned)n,port,(unsigned)peer,LOAD(&S->ipa_registration_ack),LOAD(&S->ipa_uc_ack));
}
/* A single outstanding request. The QRTR delivery thread never waits here. */
static void ims_wds_open(void)
{
    if(!S->port || S->ims_wds_port || LOAD(&S->stop) || LOAD(&S->panic))return;
    /* Only the main client discovers servers. The bearer keeps its local
     * source port for the entire worker lifetime, including failed binds. */
    S->ims_wds_port=S->ops->open(receive,NULL,&S->ims_wds_port);
    log_line("ims-data: separate WDS client open=%u\n",(unsigned)(S->ims_wds_port!=NULL));
}
static void ims_wds_close(void)
{
    if(S->ims_wds_port)S->ops->close(S->ims_wds_port);
    S->ims_wds_port=NULL;
}
/* Match the exact embedded IMS request produced by the IMSDCM worker.
 * Never route a default APN, global STOP or profile mutation through it. */
static bool ims_wds_start_ok(const uint8_t *p,size_t n)
{
    if(n!=25 && n!=29)return false;
    if(p[0]!=0x14 || le16(p+1)!=3 || (p[3]|32)!='i' || (p[4]|32)!='m' || (p[5]|32)!='s' ||
       p[6]!=0x19 || le16(p+7)!=1 || (p[9]!=4 && p[9]!=6) ||
       p[10]!=0x35 || le16(p+11)!=1 || p[13]!=1)return false;
    if(n==29 && (p[14]!=0x31 || le16(p+15)!=1))return false;
    p+=n-11;
    return p[0]==0x38 && le16(p+1)==4 && le32(p+3)==2 && p[7]==0x39 && le16(p+8)==1 && p[10]==1;
}
/* Only the two IMS profile switches may be changed: P-CSCF via PCO and
 * the IM CN flag. Keep the selector and every optional TLV exact so this
 * host can never rewrite APN, PDP, authentication or default data. */
static bool wds_ims_profile_edit_ok(const uint8_t *p,size_t n)
{
    if(!p || n<9 || p[0]!=1 || le16(p+1)!=2 || p[3]!=0 || !p[4])return false;
    size_t at=5;unsigned seen=0;
    while(at<n){
        if(n-at<4)return false;
        unsigned tag=p[at],len=le16(p+at+1);
        if(len!=1 || at+4>n || p[at+3]>1)return false;
        if(tag==0x1f){if(seen&1)return false;seen|=1;}
        else if(tag==0x22){if(seen&2)return false;seen|=2;}
        else return false;
        at+=4;
    }
    return at==n && seen;
}
static bool wds_request_allowed(bool bearer,unsigned msg,const uint8_t *p,size_t n)
{
    if(n && !p)return false;
    if(msg==0x28)return !bearer && wds_ims_profile_edit_ok(p,n);
    if(msg==0xa2)return bearer && n==15 && p[0]==0x10 && le16(p+1)==8 && le32(p+3)==4 &&
        le32(p+7)==1 && p[11]==0x11 && le16(p+12)==1 && p[14]==2;
    if(msg==0xaf)return n==7 && p[0]==1 && le16(p+1)==4 && le32(p+3)==1;
    if(msg==0xb0 || msg==0x22)return !n;
    if(!bearer)return msg==0x1f || msg==0x2a || msg==0x2b ||
                        msg==0x6c || msg==0x85 || msg==0xa9;
    /* GET_PROFILE_SETTINGS only, one 3GPP index on the dedicated port. */
    if(msg==0x2b)return n==5 && p[0]==1 && le16(p+1)==2 && p[3]==0;
    if(msg==0x4d)return n==4 && p[0]==1 && le16(p+1)==1 && (p[3]==4 || p[3]==6);
    if(msg==0x20)return ims_wds_start_ok(p,n);
    if(msg==0x21)return n==7 && p[0]==1 && le16(p+1)==4 && le32(p+3) && le32(p+3)!=0xffffffffu;
    return msg==0x2d && n==7 && p[0]==0x10 && le16(p+1)==4 && le32(p+3)==0x2300;
}
static bool request_on(unsigned svc,unsigned msg,const uint8_t *payload,size_t length,bool cleanup,bool bearer)
{
    uint8_t packet[256];
    S->last_qmi_error=0xffffffffu;
    if(svc>=SERVICES || msg>65535 || length>sizeof(packet)-7 || (length && !payload) ||
       LOAD(&S->panic) || (!cleanup && LOAD(&S->stop)))return false;
    if(bearer && (svc!=WDS || LOAD(&bb_cellular_airplane)))return false;
    if(svc==WDS && (cleanup || !wds_request_allowed(bearer,msg,payload,length)))return false;
    struct qrtr_port *local=bearer?S->ims_wds_port:S->port;
    uint64_t address=LOAD(&S->address[svc]);
    if(!address || !local || (bearer && local==S->port))return false;
    unsigned seq=++S->sequence; if(seq>65535) { S->sequence=seq=1; }
    packet[0]=0; put16(packet+1,seq); put16(packet+3,msg); put16(packet+5,(unsigned)length);
    if(length) copy_bytes(packet+7,payload,length);
    STORE(&S->expected_tx,0); STORE(&S->done,0);
    S->expected_address=address; S->expected_msg=msg; S->expected_ims_wds=bearer; S->reply_length=0;
    STORE(&S->expected_tx,seq);
    if(seq<=4) log_line("bbgnss: request begin service=%u msg=%04x seq=%u\n",service_ids[svc],msg,seq);
    int error=S->ops->send(local,(uint32_t)(address>>32),(uint32_t)address,packet,length+7);
    if(seq<=4) log_line("bbgnss: request sent service=%u msg=%04x seq=%u errno=%u\n",service_ids[svc],msg,seq,(unsigned)error);
    if(error) { STORE(&S->expected_tx,0); log_line("bbgnss: send service=%u msg=%04x errno=%u\n",service_ids[svc],msg,(unsigned)error); return false; }
    /* The counter includes time spent at the bootloader prompt. A RAM boot
     * can already be past 75 seconds before the first modem request. Bound
     * the handshake from submission and still honor cancellation below. */
    uint64_t deadline=now_ms()+((svc==IPA && msg==0x21) || (svc==WDS && msg==0x20)?30000:2500);
    while(!LOAD(&S->done) && now_ms()<deadline && !LOAD(&S->panic) && (cleanup || !LOAD(&S->stop)) && LOAD(&S->address[svc])==address) sleep_ms(10);
    STORE(&S->expected_tx,0);
    if(!LOAD(&S->done)) { S->timeouts++; log_line("bbgnss: timeout service=%u msg=%04x\n",service_ids[svc],msg); return false; }
    uint64_t result; S->responses++;
    if(!exact(S->reply,S->reply_length,2,4,&result)) { S->malformed++; log_line("bbgnss: missing result service=%u msg=%04x\n",service_ids[svc],msg); return false; }
    log_line("bbgnss: response service=%u msg=%04x result=%u error=%u bytes=%u\n",service_ids[svc],msg,(unsigned)(result&65535),(unsigned)(result>>16),S->reply_length);
    S->last_qmi_error=(unsigned)(result>>16);
    return result==0;
}
static bool request(unsigned svc,unsigned msg,const uint8_t *payload,size_t length,bool cleanup)
{
    return request_on(svc,msg,payload,length,cleanup,false);
}
static bool ims_wds_request(unsigned msg,const uint8_t *payload,size_t length)
{
    return request_on(WDS,msg,payload,length,false,true);
}
static bool read_nmea_mask(bool cleanup)
{
    S->nmea_mask_seen=S->nmea_mask_valid=0;S->nmea_mask_status=0xffffffffu;
    if(!request(LOC,0x3f,NULL,0,cleanup)) return false;
    uint64_t deadline=now_ms()+1000;
    while(!S->nmea_mask_seen && now_ms()<deadline && !LOAD(&S->panic) && (cleanup || !LOAD(&S->stop))) sleep_ms(10);
    return S->nmea_mask_seen && S->nmea_mask_valid && S->nmea_mask_status==0;
}
static bool set_nmea_mask(uint32_t value,bool cleanup)
{
    uint8_t payload[7]={1,4,0,0,0,0,0};
    for(unsigned i=0;i<4;i++) payload[3+i]=(uint8_t)(value>>(8*i));
    return request(LOC,0x3e,payload,sizeof(payload),cleanup);
}
static void configure_nmea(void)
{
    if(!read_nmea_mask(false)) return;
    S->nmea_original=S->nmea_mask;S->nmea_original_valid=1;
    uint32_t target=S->nmea_original|0x1fu;
    if(target==S->nmea_original) {S->nmea_config_verified=1;return;}
    S->nmea_config_attempted=1;S->nmea_config_ack=set_nmea_mask(target,false);
    if(S->nmea_config_ack && read_nmea_mask(false) && S->nmea_mask==target) S->nmea_config_verified=1;
}
static void restore_nmea(void)
{
    if(!S->nmea_original_valid || !S->nmea_config_attempted) return;
    S->nmea_restore_ack=set_nmea_mask(S->nmea_original,true);
    if(S->nmea_restore_ack && read_nmea_mask(true) && S->nmea_mask==S->nmea_original) S->nmea_restore_verified=1;
}
static bool read_mode(void)
{
    uint64_t mode,reason=0,restricted=0;
    if(!request(DMS,0x2d,NULL,0,false) || !exact(S->reply,S->reply_length,1,1,&mode)) return false;
    S->mode=(uint32_t)mode;
    bool has_reason=exact(S->reply,S->reply_length,0x10,2,&reason);
    bool has_restricted=exact(S->reply,S->reply_length,0x11,1,&restricted);
    log_line("bbgnss: operating_mode=%u offline_reason=%u has_reason=%u hardware_restricted=%u has_restricted=%u\n",
        (unsigned)mode,(unsigned)reason,(unsigned)has_reason,(unsigned)restricted,(unsigned)has_restricted);
    return true;
}
static void modem_go_offline(void)
{
    if(airplane_offline || LOAD(&S->stop) || !LOAD(&S->address[DMS])) return;
    uint64_t now=now_ms();
    if(airplane_retry_at && now<airplane_retry_at) return;
    /* Normal DMS Set Operating Mode: low power (1). This modem rejects waking
     * from offline (3) with error 60, and low power is the modem's own
     * airplane-style radio-off state that can return to online (0). */
    const uint8_t low_power[4]={1,1,0,1};
    bool ok=request(DMS,0x2e,low_power,sizeof(low_power),false);
    if(ok) {
        airplane_offline=1; airplane_retry_at=0;
        S->mode=1; S->registered=0; S->network_name[0]=0;
        clear_cellular();
        log_line("bbgnss: airplane mode on: modem low-power ack=1\n");
    } else {
        airplane_retry_at=now+5000;
        log_line("bbgnss: airplane mode on: low-power refused error=%u\n",S->last_qmi_error);
    }
}
static void enable_online(void)
{
    if(LOAD(&bb_cellular_airplane)) { modem_go_offline(); return; }
    if(!read_mode() || S->mode==0 || LOAD(&S->stop)) return;
    /* Only normal RF enable. No reset, factory command, SIM PIN or NV command. */
    const uint8_t payload[4]={1,1,0,0};
    S->online_attempted=1;
    S->online_ack=request(DMS,0x2e,payload,sizeof(payload),false);
    S->direct_online_error=S->last_qmi_error;
    /* Existing modem client's bounded DeviceNotReady recovery: low-power,
     * verify that state, then normal online. Never reset or enter factory mode. */
    /* DeviceNotReady (52), or mode 3 (offline, left by airplane mode) -> low-power -> online path;
     * this modem rejects a direct offline->online request with error 60. */
    if(!S->online_ack && (S->last_qmi_error==52 || S->last_qmi_error==60 || S->mode==3) && !LOAD(&S->stop)) {
        const uint8_t low_power[4]={1,1,0,1};
        log_line("bbgnss: device-not-ready: requesting normal low-power transition\n");
        bool low_ok=request(DMS,0x2e,low_power,sizeof(low_power),false);
        S->low_power_error=S->last_qmi_error;
        if(low_ok) {
            uint64_t until=now_ms()+10000;
            while(!LOAD(&S->stop) && now_ms()<until) {
                if(read_mode() && S->mode==1) break;
                sleep_ms(500);
            }
            if(S->mode==1 && !LOAD(&S->stop)) {
                sleep_ms(2000);
                S->online_ack=request(DMS,0x2e,payload,sizeof(payload),false);
                S->second_online_error=S->last_qmi_error;
                log_line("bbgnss: low-power->online ack=%u error=%u\n",(unsigned)S->online_ack,(unsigned)S->second_online_error);
            }
        }
    }
    /* A rejected mode change is not an asynchronous transition to await. */
    if(!S->online_ack) { (void)read_mode(); return; }
    uint64_t deadline=now_ms()+20000;
    while(!LOAD(&S->stop) && !LOAD(&S->panic) && !LOAD(&bb_cellular_airplane) && now_ms()<deadline) {
        if(read_mode() && S->mode==0) break;
        sleep_ms(1000);
    }
    if(LOAD(&bb_cellular_airplane)) modem_go_offline();
}
#include "polaris_voice_cs_access.h"
static void airplane_sync(void)
{
    if(LOAD(&bb_cellular_airplane)) {
        modem_go_offline();
        S->registered=0;
        clear_cellular();
        return;
    }
    if(airplane_offline) {
        airplane_offline=0; airplane_resume_pending=1; airplane_retry_at=0;
        log_line("bbgnss: airplane mode off: modem online requested\n");
    }
    if(airplane_resume_pending && now_ms()>=airplane_retry_at) {
        enable_online();
        if(S->mode==0) {
            airplane_resume_pending=0; airplane_retry_at=0;
            log_line("bbgnss: airplane mode off: modem online mode=0\n");
        } else {
            airplane_retry_at=now_ms()+5000;
            log_line("bbgnss: airplane mode off: modem still mode=%u\n",S->mode);
        }
    }
}
static void read_signal(void);
static void read_network_status(void)
{
    size_t n;const uint8_t *v;
    airplane_sync();
    S->home_packet=0;
    if(LOAD(&bb_cellular_airplane)) { S->registered=0; clear_cellular(); return; }
    S->registered=0;S->registration_raw=255;
    voice_cs_begin_sample();
    if(request(NAS,0x24,NULL,0,false)) {
        S->nas_status_error=0;
        v=tlv(S->reply,S->reply_length,1,&n);
        if(v && n>=5 && (size_t)v[4]+5==n) {
            S->registration_raw=v[0];S->status_samples++;
            S->registered=v[0]==1;
            /* Serving System uses 1 for roaming OFF. The DSD roaming
             * preference says nothing about the current serving cell. */
            uint64_t roam=255;
            (void)exact(S->reply,S->reply_length,0x10,1,&roam);
            voice_cs_record_serving(S->reply,S->reply_length);
            S->home_packet=S->registered && v[2]==1 && v[3]==2 && roam==1;
            size_t access_bytes;
            const uint8_t *access=tlv(S->reply,S->reply_length,0x25,&access_bytes);
            if(access && access_bytes==8)
                log_line("voice-net: serving access cs=%u ps=%u\n",le32(access),le32(access+4));
            S->network_name[0]=0;
            size_t pn;const uint8_t *plmn=tlv(S->reply,S->reply_length,0x12,&pn);
            if(S->registered && plmn && pn>=5 && (size_t)plmn[4]+5==pn) {
                size_t used=plmn[4]<sizeof(S->network_name)-1?plmn[4]:sizeof(S->network_name)-1;
                copy_bytes(S->network_name,plmn+5,used);S->network_name[used]=0;
            }
            log_line("bbgnss: registration=%u cs=%u ps=%u network=%u radios=%u first_radio=%u roaming_indicator=%u\n",(unsigned)v[0],(unsigned)v[1],(unsigned)v[2],(unsigned)v[3],(unsigned)v[4],v[4]?(unsigned)v[5]:0,(unsigned)roam);
            if(S->registered) read_signal();else clear_cellular();
        } else {
            clear_cellular();
        }
    } else {S->nas_status_error=S->last_qmi_error;clear_cellular();}
}
static void read_preferences(void)
{
    S->pref_present=0;S->pref_error=0xffffffffu;
    if(!request(NAS,0x34,NULL,0,false)) { S->pref_error=S->last_qmi_error;return; }
    S->pref_error=0;
    const unsigned types[]={0x11,0x16,0x18,0x10};
    const unsigned sizes[]={2,1,4,1};
    uint32_t *values[]={&S->pref_rat,&S->pref_network,&S->pref_domain,&S->pref_emergency};
    for(unsigned i=0;i<4;i++) {uint64_t value;if(exact(S->reply,S->reply_length,types[i],sizes[i],&value)) {*values[i]=(uint32_t)value;S->pref_present|=1u<<i;}}
    if(exact(S->reply,S->reply_length,0x12,8,&S->pref_band)) S->pref_present|=16;
    if(exact(S->reply,S->reply_length,0x15,8,&S->pref_lte_band)) S->pref_present|=32;
}
static void read_system_info(void)
{
    S->system_error=0xffffffffu;
    if(!request(NAS,0x4d,NULL,0,false)) {S->system_error=S->last_qmi_error;return;}
    S->system_error=0;
    uint32_t *values[]={&S->system_gsm,&S->system_wcdma,&S->system_lte};
    for(unsigned i=0;i<3;i++) {
        size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,0x12+i,&n);
        if(v && n==3) {*values[i]=v[0];S->system_present|=1u<<i;}
    }
}
static void read_signal(void)
{
    if(LOAD(&bb_cellular_airplane) || airplane_offline) { clear_cellular(); return; }
    if(request(NAS,0x4f,NULL,0,false)) {
        S->signal_error=0;
        size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,0x14,&n);
        if(v && n==6) {
            log_line("bbgnss: lte rssi_raw=%u rsrq_raw=%u rsrp_raw=%u snr_raw=%u\n",(unsigned)v[0],(unsigned)v[1],(unsigned)le16(v+2),(unsigned)le16(v+4));
            publish_cellular((int16_t)le16(v+2),8);
        } else {
            v=tlv(S->reply,S->reply_length,0x13,&n);
            if(v && n==3) publish_cellular((int8_t)v[0],5);
            else {
                v=tlv(S->reply,S->reply_length,0x12,&n);
                if(v && n==1) publish_cellular((int8_t)v[0],4);
                else {
                    v=tlv(S->reply,S->reply_length,0x15,&n);
                    if(v && n==1) publish_cellular((int8_t)v[0],9);
                    else clear_cellular();
                }
            }
        }
    } else {S->signal_error=S->last_qmi_error;clear_cellular();}
}
static void publish_firmware(const uint8_t *value,size_t length)
{
    if(S->firmware_published || !value || !length) return;
    if(value[length-1]==0) length--;
    if(!length || length>=sizeof(S->published_revision)) return;
    for(size_t i=0;i<length;i++) if(value[i]<32 || value[i]>=127) return;
    copy_bytes(S->published_revision,value,length);S->published_revision[length]=0;
    S->firmware_oid=(struct bb_sysctl_oid){
        .oid_parent=&sysctl__kern_children,.oid_number=-1,.oid_kind=(int)0x80c00003u,
        .oid_arg1=S->published_revision,.oid_arg2=0,.oid_name="hakios_baseband_revision",
        .oid_handler=sysctl_handle_string,.oid_fmt="A",.oid_descr="Actual QMI DMS modem firmware revision",.oid_version=1
    };
    /* kern is an extensible node in this exact XNU. hakios is not. The OID
     * and immutable published value live for the remainder of this boot. */
    sysctl_register_oid(&S->firmware_oid);S->firmware_published=1;
    log_line("bbgnss: actual firmware sysctl registered number=%u bytes=%u\n",(unsigned)S->firmware_oid.oid_number,(unsigned)length);
}
#include "polaris_ims_data.h"
#include "polaris_ims_rtp.h"
#include "polaris_carrier_diag.h"
#include "polaris_ims_observe.h"
#include "polaris_ims_access.h"
#include "polaris_voice_domain.h"
#include "polaris_ims_home.h"
#include "polaris_ims_config.h"
#include "polaris_voice_cs_route.h"
#include "hakios.polaris_data.h"
static uint64_t ims_config_address;
static uint32_t config_bound_epoch;
static bool ims_search_access_ready(void){
    return ims_config_address && ims_config_address==LOAD(&S->address[IMSCFG]) &&
           config_bound_epoch==LOAD(&ims_config_epoch) && ims_config_search_ready() &&
           !S->pref_error && (S->pref_present&8) && !S->pref_emergency && ims_home_matches();
}
/* Sample the initial SIM/profile and local switches without starting IMS
 * on an unselected RAT. LTE gets its own fresh, mapped policy pass. */
static void ims_search_poll(void){
    static unsigned samples;
    if(samples>=4 || ims_search_read || ims_config_submitted || !ims_config_search_ready() ||
       !ims_config_address || ims_config_address!=LOAD(&S->address[IMSCFG]) ||
       config_bound_epoch!=LOAD(&ims_config_epoch))return;
    ++samples;
    uint32_t nas_epoch=LOAD(&voice_nas_epoch),home_epoch=LOAD(&ims_home_epoch);
    carrier_home_read();
    carrier_inventory.active_fresh=carrier_refresh_active();
    if(!carrier_inventory.home_known)ims_home_probe();
    bool matched=ims_home_matches();
    log_line("voice-net: IMS initial search sample=%u home=%u profile_match=%u\n",
             samples,(unsigned)carrier_inventory.home_known,(unsigned)matched);
    if(!matched || !ims_config_search_ready())return;
    read_preferences();
    if(ims_search_access_ready() && nas_epoch==LOAD(&voice_nas_epoch) && home_epoch==LOAD(&ims_home_epoch)){
        ims_access_search();
        if(nas_epoch==LOAD(&voice_nas_epoch) && home_epoch==LOAD(&ims_home_epoch))
            ims_config_diagnostic(ims_config_address,config_bound_epoch);
    }
}
static bool ims_transport_idle_voice(void){
    return ims_mapping_current() && voice_idle_now() && S->system_lte==2 && !S->system_error &&
           !S->pref_error && (S->pref_present&8) && !S->pref_emergency;
}
/* Do not reassign a bearer client owned by a different subscription.
 * Only a fresh ANY readback can enter the idle port setup. */
static void ims_wds_observe_binding(void){
    static bool sampled;
    if(sampled || !S->ims_wds_port || !ims_data_host_available())return;
    struct ims_transport_peers peers=ims_transport_snapshot();
    if(!peers.wds || !ims_transport_idle(&peers,ims_transport_idle_voice))return;
    sampled=true;
    bool ok=ims_wds_request(0xb0,NULL,0);
    if(!ims_transport_idle(&peers,ims_transport_idle_voice))return;
    uint64_t value=0xffffffffu;
    bool present=ok && exact(S->reply,S->reply_length,0x10,4,&value);
    log_line("ims-data: WDS bearer initial binding present=%u value=%u error=%u\n",
             (unsigned)present,(unsigned)value,S->last_qmi_error);
    if(present && value==255)ims_wds_prebind(ims_transport_idle_voice);
}

static void voice_network_diagnostic(void)
{
    voice_nas_subscribe();
    carrier_diagnostic();
    unsigned profile_bytes=carrier_inventory.active_fresh?__atomic_load_n(&ims_active_profile_bytes,__ATOMIC_ACQUIRE):0;
    static uint8_t queried_profile[124];static unsigned queried_bytes;
    if(profile_bytes && (queried_bytes!=profile_bytes || !carrier_bytes_equal(queried_profile,ims_active_profile,profile_bytes))){
        queried_bytes=profile_bytes;copy_bytes(queried_profile,ims_active_profile,profile_bytes);
        uint8_t query[140]={1,0,0,1,0,0,0};put16(query+1,profile_bytes+5);query[7]=(uint8_t)profile_bytes;
        copy_bytes(query+8,ims_active_profile,profile_bytes);
        unsigned at=profile_bytes+8;
        query[at]=0x10;put16(query+at+1,4);query[at+3]=0;query[at+4]=0x93;
        (void)request(PDC,0x28,query,at+7,false);
    }
    ims_data_poll();read_preferences();
    uint64_t usage=255,voice_domain=255;
    if(!S->pref_error){
        (void)exact(S->reply,S->reply_length,0x1f,4,&usage);
        (void)exact(S->reply,S->reply_length,0x20,4,&voice_domain);
    }
    log_line("voice-net: NAS usage=%u voice_domain=%u\n",(unsigned)usage,(unsigned)voice_domain);
    static bool preference_attempted;
    if(!preference_attempted && S->pref_error==0 && !LOAD(&bb_cellular_airplane) &&
       (S->pref_present&8) && !S->pref_emergency){
        preference_attempted=true;
        /* Same voice-centric, PS-preferred settings as supplied v4.
         * Duration zero is power-cycle only. RAT and bands remain unchanged. */
        uint8_t preference[]={0x17,1,0,0,0x18,4,0,2,0,0,0,
                             0x21,4,0,1,0,0,0,0x23,4,0,3,0,0,0};
        if(usage!=1 || voice_domain!=3 || !(S->pref_present&4) || S->pref_domain!=2){
            bool applied=request(NAS,0x33,preference,sizeof(preference),false);
            log_line("voice-net: v4 voice-centric temporary preference accepted=%u\n",applied);
            read_preferences();voice_domain=255;
            if(!S->pref_error)(void)exact(S->reply,S->reply_length,0x20,4,&voice_domain);
        }
    }
    S->system_lte=0;read_system_info();
    uint64_t ims_voice=255,lte_domain=255;
    if(!S->system_error){
        (void)exact(S->reply,S->reply_length,0x29,1,&ims_voice);
        (void)exact(S->reply,S->reply_length,0x2a,4,&lte_domain);
        voice_system_access(S->reply,S->reply_length);
        voice_nas_gsm(S->reply,S->reply_length);
    }
    log_line("voice-net: NAS IMS_voice=%u LTE_voice_domain=%u\n",(unsigned)ims_voice,(unsigned)lte_domain);
    uint32_t config_epoch=LOAD(&ims_config_epoch);
    uint64_t current_config=LOAD(&S->address[IMSCFG]);
    if(current_config && (current_config!=ims_config_address || config_epoch!=config_bound_epoch)){
        uint8_t binding[]={1,4,0,0,0,0,0};
        if(request(IMSCFG,0x98,binding,sizeof(binding),false) &&
           current_config==LOAD(&S->address[IMSCFG]) && config_epoch==LOAD(&ims_config_epoch)){
            ims_config_address=current_config;log_line("voice-net: IMS config client binding=0 accepted\n");
            config_bound_epoch=config_epoch;
        }
    }
    if(current_config && current_config==ims_config_address && config_epoch==config_bound_epoch)
        ims_config_subscribe(current_config,config_epoch);
    if(current_config && current_config==ims_config_address && config_bound_epoch==LOAD(&ims_config_epoch) && !LOAD(&bb_cellular_airplane)
            && S->mode==0 && S->system_error==0 && S->system_lte==2 && !S->ipa_path.failure){
            ims_access_sync();
            (void)ims_data_prepare_transport(ims_mapping_current(),ims_transport_idle_voice);
            ims_wds_observe_binding();
            if(!ims_data.publish_pending && config_bound_epoch==LOAD(&ims_config_epoch) && !LOAD(&bb_cellular_airplane))
                ims_config_diagnostic(ims_config_address,config_bound_epoch);
        }
    if(current_config){
        bool bound=current_config==ims_config_address && config_epoch==config_bound_epoch && !ims_data.publish_pending;
        ims_config_observe(current_config,config_epoch,bound);
        uint64_t verified_at=LOAD(&ims_config_verified_at);
        if(verified_at && LOAD(&ims_config_verified) && LOAD(&ims_voice_service)!=2 && ims_transport_idle_voice())
            ims_systems_recheck(now_ms()-verified_at,verified_at);
    }
    log_line("voice-net: pref error=%u present=%x rat=%x domain=%u network=%u; system gsm=%u wcdma=%u lte=%u\n",
        S->pref_error,S->pref_present,S->pref_rat,S->pref_domain,S->pref_network,S->system_gsm,S->system_wcdma,S->system_lte);
    if(!LOAD(&S->address[IMSA])) {ims_status_reset();log_line("voice-net: IMSA not discovered\n");return;}
    uint32_t epoch=LOAD(&ims_status_epoch);
    uint64_t address=LOAD(&S->address[IMSA]);
    if(!ims_observer_bind(address,epoch)){ims_status_reset();return;}
    bool registered_wwan=false;
    if(request(IMSA,0x20,NULL,0,false)) {
        uint64_t registration=0xffffffffu,error=0xffffffffu,technology=255,legacy=255;
        if(!ims_observer_current(address,epoch)){ims_status_reset();return;}
        (void)exact(S->reply,S->reply_length,0x12,4,&registration);
        bool has_error=exact(S->reply,S->reply_length,0x11,2,&error);
        (void)exact(S->reply,S->reply_length,0x14,4,&technology);
        (void)exact(S->reply,S->reply_length,0x10,1,&legacy);
        registered_wwan=registration==2 && technology==1 && (!has_error || !error);
        __atomic_store_n(&ims_registration,registration>3?-1:(int)registration,__ATOMIC_RELEASE);
        bool present,nonempty=ims_associated_uris_nonempty(S->reply,S->reply_length,0x15,&present);
        log_line("voice-net: IMS registration=%u error=%u technology=%u legacy=%u error_present=%u p_assoc_present=%u p_assoc_valid_nonempty=%u\n",
                 (unsigned)registration,(unsigned)error,(unsigned)technology,(unsigned)legacy,(unsigned)has_error,
                 (unsigned)present,(unsigned)nonempty);
    }else ims_status_reset();
    if(!ims_observer_current(address,epoch)){ims_status_reset();return;}
    int pdp=registered_wwan?ims_voice_prerequisites():ims_pdp_read(address,epoch);
    if(!ims_observer_current(address,epoch)){ims_status_reset();return;}
    STORE(&ims_pdp,pdp);
    if(request(IMSA,0x21,NULL,0,false)) {
        if(!ims_observer_current(address,epoch)){ims_status_reset();return;}
        ims_service_fields(S->reply,S->reply_length,0x21);
        uint64_t voice=0xffffffffu,sms=0xffffffffu,technology=255;
        (void)exact(S->reply,S->reply_length,0x11,4,&voice);
        (void)exact(S->reply,S->reply_length,0x10,4,&sms);
        (void)exact(S->reply,S->reply_length,0x14,4,&technology);
        __atomic_store_n(&ims_voice_service,voice>2?-1:(int)voice,__ATOMIC_RELEASE);
        log_line("voice-net: IMS voice=%u sms=%u technology=%u\n",(unsigned)voice,(unsigned)sms,(unsigned)technology);
        if(ims_observer_current(address,epoch)){
            bool unavailable=ims_voice_unavailable(S->reply,S->reply_length);
            if(voice==1 || voice==2)voice_route_changed();
            if(unavailable)ims_block_poll(address,epoch);
        }else {ims_status_reset();}
    }else {STORE(&ims_voice_service,-1);}
    /* Carrier inventory is read-only in RAM call trials. */
}
static void observe_cellular(void)
{
    /* A cold modem can register after GNSS sampling finishes. Keep the live
     * client and poll actual NAS state long enough for the main-thread UI to
     * consume it; do not keep a stale sample after transport/registration loss. */
    if(!S->persistent && !LOAD(&bb_cellular_airplane) && (S->mode!=0 || !S->sim_ready || !LOAD(&S->address[NAS]))) return;
    uint64_t next=now_ms(),next_identity=now_ms();
    while(!LOAD(&S->stop) && !LOAD(&S->panic) && (S->persistent || now_ms()<UI_STOP_AT_MS)) {
        airplane_sync();
        if(LOAD(&bb_cellular_airplane)) {
            voice_cs_cancel();
            clear_cellular();
            data_tick();
            sleep_ms(100);
            continue;
        }
        if(!LOAD(&S->address[NAS])) {
            clear_cellular();
            if(!S->persistent) break;
        }
        if(now_ms()>=next && (S->persistent || now_ms()+6000<UI_STOP_AT_MS)) {
            read_network_status();data_serving_sample();
            if(S->persistent && now_ms()>=next_identity) {
                if(!read_mode()) {S->mode=255;clear_cellular();}
                uint32_t home_epoch=LOAD(&ims_home_epoch);
                S->sim_ready=0;
                if(request(UIM,0x2f,NULL,0,false)) {
                    size_t bytes;const uint8_t *value=tlv(S->reply,S->reply_length,0x10,&bytes);
                    struct polaris_uim_choice choice;
                    if(value && polaris_uim_choose(value,bytes,&choice)) {S->sim=choice;S->sim_ready=choice.state==7;}
                }
                ims_config_card(home_epoch,S->sim_ready);
                if(!S->sim_ready || S->mode!=0) clear_cellular();
                voice_network_diagnostic();next_identity=now_ms()+30000;
            }
            /* A route is optional. LTE and incomplete samples stay automatic. */
            if(S->persistent)voice_cs_poll();
            next=now_ms()+5000;
        }
        ims_data_poll();data_tick();sleep_ms(100);
    }
}
static void read_status(void)
{
    size_t n; const uint8_t *v;
    if(request(DMS,0x23,NULL,0,false)) {
        v=tlv(S->reply,S->reply_length,1,&n);
        if(v && n) { publish_firmware(v,n);size_t i=0; while(i<n && i<sizeof(S->revision)-1) { S->revision[i]=(char)(v[i]>=32 && v[i]<127?v[i]:'?'); i++; } S->revision[i]=0; log_line("bbgnss: revision=%s\n",S->revision); }
    }
    (void)read_mode();
    uint32_t home_epoch=LOAD(&ims_home_epoch);
    bool parsed=false;
    if(request(UIM,0x2f,NULL,0,false)) {
        v=tlv(S->reply,S->reply_length,0x10,&n);
        if(v && n>=9) {
            struct polaris_uim_choice choice;
            if(polaris_uim_choose(v,n,&choice)) {
                S->sim=choice; S->sim_ready=choice.state==7;parsed=true;
            } else {
                S->sim=(struct polaris_uim_choice){0}; S->sim_ready=0; S->malformed++;
                log_line("bbgnss: SIM card status parse rejected bytes=%u\n",(unsigned)n);
            }
            log_line("bbgnss: sim slots=%u primary_gw=%04x\n",(unsigned)v[8],(unsigned)le16(v));
            size_t at=9; unsigned slots=v[8];
            for(unsigned slot=0;slot<slots;slot++) {
                if(n-at<6) { S->malformed++; break; }
                unsigned apps=v[at+5];
                log_line("bbgnss: sim slot=%u card_state=%u upin_state=%u error=%u apps=%u\n",slot+1,(unsigned)v[at],(unsigned)v[at+1],(unsigned)v[at+4],apps);
                at+=6;
                for(unsigned a=0;a<apps;a++) {
                    if(n-at<7 || (size_t)14+v[at+6]>n-at) { S->malformed++; return; }
                    unsigned aid=v[at+6];
                    log_line("bbgnss: sim slot=%u app=%u type=%u state=%u pin1=%u\n",slot+1,a,(unsigned)v[at],(unsigned)v[at+1],(unsigned)v[at+8+aid]);
                    if(v[at+1]==7 && (v[at]==1 || v[at]==2)) S->sim_ready=1;
                    at+=14+aid;
                }
            }
        }
    }
    ims_config_card(home_epoch,parsed);
    read_network_status();data_serving_sample();
    if(!S->registered) read_signal();
}
/* On a cold boot the UIM service can already see the card before the first
 * DMS ONLINE. Bind the sole primary GW application there if possible. The
 * modem tears down IMS clients when the primary application changes. */
static bool cold_sim_current(uint64_t uim,uint32_t epoch)
{
    return uim && uim==LOAD(&S->address[UIM]) && epoch==LOAD(&ims_home_epoch) &&
           !LOAD(&bb_cellular_airplane) && !LOAD(&S->stop) && !LOAD(&S->panic);
}
static bool cold_sim_read(uint64_t uim,uint32_t epoch,struct polaris_uim_choice *choice)
{
    if(!cold_sim_current(uim,epoch) || !request(UIM,0x2f,NULL,0,false) ||
       !cold_sim_current(uim,epoch))return false;
    size_t n;
    const uint8_t *v=tlv(S->reply,S->reply_length,0x10,&n);
    return v && polaris_uim_choose(v,n,choice);
}
static bool cold_sim_before_online(void)
{
    uint32_t epoch=LOAD(&ims_home_epoch);
    uint64_t uim=LOAD(&S->address[UIM]);
    if(S->provision_attempted || S->online_attempted || !cold_sim_current(uim,epoch) ||
       !read_mode() || (S->mode!=5 && S->mode!=1))return false;
    struct polaris_uim_choice card={0};
    if(!cold_sim_read(uim,epoch,&card))return false;
    uint8_t payload[48];
    size_t length=polaris_uim_activation(&card,payload,sizeof(payload));
    log_line("bbgnss: before online mode=%u cards=%u candidates=%u primary_set=%u eligible=%u\n",
             S->mode,card.present_cards,card.candidates,card.primary_gw!=0xffff,length!=0);
    if(!length || !cold_sim_current(uim,epoch))return false;
    S->provision_attempted=1;
    S->provision_ack=request(UIM,0x38,payload,length,false);
    unsigned error=S->last_qmi_error;
    log_line("bbgnss: before online primary GW ack=%u error=%u\n",S->provision_ack,error);
    if(!cold_sim_current(uim,epoch))return false;
    if(!S->provision_ack){
        /* Explicit DeviceNotReady / InvalidTransition permits the existing
         * post-ONLINE path to reconsider a fresh card snapshot. A timeout,
         * a client change, or any other error never permits a repeat. */
        if(error==52 || error==60)S->provision_attempted=0;
        return false;
    }
    bool ready=false;
    unsigned samples=0,transient=0;
    const unsigned primary=((card.slot-1u)<<8)|card.application;
    uint64_t deadline=now_ms()+2000;
    for(unsigned i=0;i<8 && now_ms()<deadline && cold_sim_current(uim,epoch);i++){
        sleep_ms(250);
        struct polaris_uim_choice now={0};
        if(!cold_sim_read(uim,epoch,&now) || now.present_cards!=1 ||
           (now.primary_gw!=0xffff && now.primary_gw!=primary))break;
        samples++;
        /* The UIM decoder exposes only DETECTED and READY apps. During a
         * transition it can report one card and zero candidates. Poll only
         * GET_CARD_STATUS and require the original app before using it. */
        if(!now.candidates){transient++;continue;}
        if(now.candidates!=1 || now.slot!=card.slot || now.application!=card.application ||
           now.aid_length!=card.aid_length || !carrier_bytes_equal(now.aid,card.aid,card.aid_length))break;
        if(now.primary_gw==primary && now.state==7 && (now.pin==2 || now.pin==3)){ready=true;break;}
    }
    log_line("bbgnss: before online primary GW ready=%u samples=%u transient=%u\n",ready,samples,transient);
    return ready && cold_sim_current(uim,epoch);
}
static void activate_sim(void)
{
    uint8_t payload[48];
    size_t length=polaris_uim_activation(&S->sim,payload,sizeof(payload));
    if(!length || S->provision_attempted || LOAD(&S->stop) || LOAD(&S->panic) ||
       LOAD(&bb_cellular_airplane) || S->mode!=0) {
        log_line("bbgnss: provisioning skipped primary_gw=%04x present_cards=%u candidates=%u state=%u pin=%u\n",
            (unsigned)S->sim.primary_gw,S->sim.present_cards,S->sim.candidates,(unsigned)S->sim.state,(unsigned)S->sim.pin);
        return;
    }
    S->provision_attempted=1;
    log_line("bbgnss: activating primary GW session on logical_slot=%u application=%u aid_bytes=%u\n",
        (unsigned)S->sim.slot,(unsigned)S->sim.application,(unsigned)S->sim.aid_length);
    S->provision_ack=request(UIM,0x38,payload,length,false);
    if(!S->provision_ack) return;
    uint64_t until=now_ms()+15000;
    do {
        if(LOAD(&S->stop)) break;
        sleep_ms(1000); read_status();
    } while(!S->sim_ready && now_ms()<until);
    enable_online(); read_status();
}
static void summary(void)
{
    log_line("bbgnss: summary responses=%u timeouts=%u malformed=%u reports=%u fixes=%u sv_reports=%u nmea=%u start_ok=%u stop_ok=%u\n",S->responses,S->timeouts,S->malformed,S->reports,S->fixes,S->sv_reports,S->nmea,S->loc_started,S->loc_stop_ok);
    log_line("bbgnss: revision=%s\n",S->revision);
    log_line("bbgnss: cellular_ui ready=%u updates=%u peak_bars=%u ever_registered=%u up=%u registered=%u bars=%u radio=%u\n",S->ui_ready,S->ui_updates,S->ui_peak_bars,S->ui_ever_registered,(unsigned)LOAD(&bb_cellular_up),(unsigned)LOAD(&bb_cellular_registered),(unsigned)LOAD(&bb_cellular_bars),(unsigned)LOAD(&bb_cellular_radio));
    log_line("bbgnss: online attempted=%u ack=%u mode=%u sim_ready=%u registered=%u engine=%u engine_events=%u\n",S->online_attempted,S->online_ack,S->mode,S->sim_ready,S->registered,S->engine,S->engine_events);
    log_line("bbgnss: sampling registration_raw=%u samples=%u nas_error=%u engine_on_events=%u loc_begin_ms=%u loc_end_ms=%u\n",S->registration_raw,S->status_samples,S->nas_status_error,S->engine_on_events,S->loc_begin_ms,S->loc_end_ms);
    log_line("bbgnss: last_nmea=%s\n",S->last_nmea);
    log_line("bbgnss: nmea_gga count=%u sample=%s\n",S->gga_count,S->nmea_gga);
    log_line("bbgnss: nmea_gsv count=%u sample=%s\n",S->gsv_count,S->nmea_gsv);
    log_line("bbgnss: preferences error=%u present=%02x rat=%04x network=%u domain=%u emergency=%u band=%016llx lte_band=%016llx\n",S->pref_error,S->pref_present,S->pref_rat,S->pref_network,S->pref_domain,S->pref_emergency,S->pref_band,S->pref_lte_band);
    log_line("bbgnss: system error=%u present=%02x gsm=%u wcdma=%u lte=%u signal_error=%u\n",S->system_error,S->system_present,S->system_gsm,S->system_wcdma,S->system_lte,S->signal_error);
    log_line("bbgnss: sv_detail peak=%u tracking_peak=%u snr_max=%08x recorded=%u mask=%08x system=%u id=%u health=%u status=%u nav=%u elevation=%08x azimuth=%08x snr=%08x\n",S->sv_peak,S->sv_tracking_peak,S->sv_snr_max,S->sv_recorded,le32(S->sv_record),le32(S->sv_record+4),(unsigned)le16(S->sv_record+8),(unsigned)S->sv_record[10],le32(S->sv_record+11),(unsigned)S->sv_record[15],le32(S->sv_record+16),le32(S->sv_record+20),le32(S->sv_record+24));
    log_line("bbgnss: nmea_mask seen=%u status=%u valid=%u value=%08x\n",S->nmea_mask_seen,S->nmea_mask_status,S->nmea_mask_valid,S->nmea_mask);
    log_line("bbgnss: nmea_config original_valid=%u original=%08x attempted=%u ack=%u verified=%u restore_ack=%u restore_verified=%u\n",S->nmea_original_valid,S->nmea_original,S->nmea_config_attempted,S->nmea_config_ack,S->nmea_config_verified,S->nmea_restore_ack,S->nmea_restore_verified);
    if(S->fixes) log_line("bbgnss: position status=0 session=%u valid=1 lat=%016llx lon=%016llx accuracy=%08x has_accuracy=%u utc_ms=%llu has_time=%u\n",SESSION,S->latitude,S->longitude,S->accuracy,S->position_has_accuracy,S->utc_ms,S->position_has_time);
    log_line("bbgnss: transitions direct_error=%u low_power_error=%u retry_error=%u provision_attempted=%u provision_ack=%u primary_gw=%04x\n",
        S->direct_online_error,S->low_power_error,S->second_online_error,S->provision_attempted,S->provision_ack,(unsigned)S->sim.primary_gw);
    log_line("bbgnss: IPA published=%u register_requests=%u modem_ready_requests=%u unknown=%u bad=%u ap_hardware_ready=%u\n",
        S->ipa_published,S->ipa_register_requests,S->ipa_modem_ready_requests,S->ipa_unknown_requests,S->ipa_bad_requests,S->ipa_complete_sent);
    log_line("bbgnss: PDC reports=%u platform_error=%u platform_active=%u platform_pending=%u software_error=%u software_active=%u software_pending=%u\n",
        S->pdc_reports,S->pdc_errors[0],S->pdc_active_bytes[0],S->pdc_pending_bytes[0],S->pdc_errors[1],S->pdc_active_bytes[1],S->pdc_pending_bytes[1]);
    log_line("bbgnss: IPA clock attempted=%u on=%u off=%u timeout=%u shared_mem=%08x smmu_scr0=%08x smmu_matches=%u firmware_started=%u\n",
        S->ipa_hw.attempted,S->ipa_hw.clock_on,S->ipa_hw.clock_off,S->ipa_hw.clock_timeout,S->ipa_hw.shared_mem,S->ipa_hw.smmu_scr0,S->ipa_hw.smmu_matches,S->ipa_hw.firmware_started);
    log_line("bbgnss: IPA firmware attempted=%u metadata=%u memory=%u auth=%u started=%u stopped=%u requires_clock=%u smc_status=%08x smc_answer=%08x ap_ready=%u\n",
        S->ipa_hw.firmware_attempted,S->ipa_hw.metadata_accepted,S->ipa_hw.memory_accepted,S->ipa_hw.auth_attempted,S->ipa_hw.firmware_started,S->ipa_hw.firmware_stopped,S->ipa_hw.fw_requires_clock,S->ipa_hw.smc_status,S->ipa_hw.smc_answer,S->ipa_complete_sent);
    log_line("bbgnss: IPA path attempted=%u smmu_ready=%u gsi_enabled=%u roundtrip=%u commands=%u events=%u cleaned=%u retained=%u last_error=%08x ap_ready=%u\n",
        S->ipa_path.attempted,S->ipa_path.smmu_ready,S->ipa_path.gsi_enabled,S->ipa_path.roundtrip_ok,S->ipa_path.commands,S->ipa_path.events,S->ipa_path.cleaned,S->ipa_path.retained,S->ipa_path.last_error,S->ipa_complete_sent);
    log_line("bbgnss: IPA path failure=%u physical=%016llx detail0=%08x detail1=%08x detail2=%08x detail3=%08x\n",
        S->ipa_path.failure,S->ipa_path.physical,S->ipa_path.detail[0],S->ipa_path.detail[1],S->ipa_path.detail[2],S->ipa_path.detail[3]);
    log_line("bbgnss: IPA restore register=%08x expected=%08x actual=%08x\n",S->ipa_path.restore_register,S->ipa_path.restore_expected,S->ipa_path.restore_actual);
    log_line("bbgnss: IPA event transfer=%016llx code=%u channel=%u type=%u fault=%08x address=%016llx syndrome=%08x\n",
        S->ipa_path.last_transfer,S->ipa_path.event_code,S->ipa_path.event_channel,S->ipa_path.event_type,S->ipa_path.fault_status,S->ipa_path.fault_address,S->ipa_path.fault_syndrome);
    log_line("bbgnss: IPA tables ready=%u regions_verified=%u ap_ready=%u\n",S->ipa_path.tables_ready,S->ipa_path.table_regions_verified,S->ipa_complete_sent);
    log_line("bbgnss: IPA init attempted=%u ack=%u error=%u rx_posted0=%u rx_posted1=%u rx_received0=%u rx_received1=%u ap_ready=%u\n",
        S->ipa_init_attempted,S->ipa_init_ack,S->ipa_init_error,S->ipa_path.rx_posted[0],S->ipa_path.rx_posted[1],S->ipa_path.rx_completed[0],S->ipa_path.rx_completed[1],S->ipa_complete_sent);
    log_line("bbgnss: IPA completion sent=%u tx_ready=%u unknown_message=%04x bad_kind=%u\n",S->ipa_complete_sent,S->ipa_path.tx_ready,S->ipa_unknown_message,S->ipa_bad_kind);
}
static void ipa_complete(void) {
    if(LOAD(&S->ipa_complete_sent) || !LOAD(&S->ipa_init_ack) || !LOAD(&S->ipa_uc_ack) || !LOAD(&S->ipa_registration_ack) ||
       !S->ipa_host || !S->ipa_path.tables_ready || !S->ipa_path.rx_ready || !S->ipa_path.tx_ready || S->ipa_path.failure ||
       !S->ipa_hw.firmware_started || S->ipa_hw.firmware_stopped || !S->ipa_hw.clock_on || S->ipa_hw.clock_off || LOAD(&S->stop) || LOAD(&S->panic)) return;
    /* Match the QMI connection which registered for the indication, not
     * the unrelated modem server used for the AP's INIT_DRIVER request. */
    uint64_t peer=LOAD(&S->ipa_indication_peer),server=LOAD(&S->address[IPA]);
    if(!peer || !server || (peer>>32)!=(server>>32))return;
    const uint8_t indication[14]={4,0,0,0x22,0,7,0,2,4,0,0,0,0,0};
    int error=S->ops->send(S->ipa_host,(uint32_t)(peer>>32),(uint32_t)peer,indication,sizeof(indication));
    if(!error && peer==LOAD(&S->ipa_indication_peer) && server==LOAD(&S->address[IPA]))
        STORE(&S->ipa_complete_sent,1);
    log_line("bbgnss: IPA INIT_COMPLETE sent=%u errno=%u hardware_gates_passed=1 client_port=%u\n",
             LOAD(&S->ipa_complete_sent),(unsigned)error,(unsigned)peer);
}
static size_t ipa_init_payload(uint8_t *out,size_t capacity) {
    /* Linux ipa_qmi_msg.c INIT_DRIVER optional TLVs, original SDM845 tables. */
    const struct {unsigned id,bytes,a,b;} fields[]={
        {0x10,4,3,0},{0x11,8,0x688,0x7c7},{0x12,8,0x508,7},{0x13,8,0x608,7},
        {0x14,4,0x308,0},{0x15,4,0x408,0},{0x16,8,0xbd8,0x1024},{0x17,4,10,0},
        {0x18,1,0,0},{0x19,8,0x7d0,0x9cf},{0x1b,8,0x488,7},{0x1c,8,0x588,7},
        {0x1d,4,0x288,0},{0x1e,4,0x388,0}};
    size_t used=0;
    for(unsigned i=0;i<sizeof(fields)/sizeof(fields[0]);i++) {
        unsigned n=fields[i].bytes;if(used+3+n>capacity) return 0;
        out[used]=(uint8_t)fields[i].id;put16(out+used+1,n);
        for(unsigned j=0;j<n;j++) out[used+3+j]=(uint8_t)((j<4?fields[i].a:fields[i].b)>>(8*(j%4)));
        used+=3+n;
    }
    return used;
}
#include "hakios.polaris_radio.h"
static void worker(void *context,int wait_result)
{
    (void)context; (void)wait_result;
    uint64_t deadline=now_ms()+90000;
    while(!LOAD(&S->stop) && now_ms()<deadline) {
        void *gl=__atomic_load_n(&modem_gl,__ATOMIC_ACQUIRE);
        if(gl && LOAD(&modem_glink_up)) {
            S->ops=mi8_glink_qrtr_ops(gl);
            if(S->ops) S->port=S->ops->open(receive,server,NULL);
            if(S->port) break;
        }
        sleep_ms(100);
    }
    if(!S->port) { log_line("bbgnss: existing MPSS link unavailable\n"); goto done; }
    hr_start(S->ops);
    for(unsigned i=0;i<SERVICES;i++) {
        int error=S->ops->lookup(S->port,service_ids[i],i==IPA?1:0,i==IPA?2:0);
        if(error) log_line("bbgnss: lookup service=%u errno=%u\n",service_ids[i],(unsigned)error);
    }
    deadline=now_ms()+15000;
    while(!LOAD(&S->stop) && now_ms()<deadline && (!LOAD(&S->address[DMS]) || !LOAD(&S->address[LOC]))) sleep_ms(100);
    S->ipa_host=S->ops->open(ipa_receive,NULL,NULL);
    if(S->ipa_host) {
        void *gl=__atomic_load_n(&modem_gl,__ATOMIC_ACQUIRE);
        int error=mi8_glink_qrtr_publish(gl,S->ipa_host,49,1,1);
        S->ipa_published=error==0;
        log_line("bbgnss: IPA passive host publish errno=%u\n",(unsigned)error);
    }
    S->pdc_errors[0]=S->pdc_errors[1]=0xffffffffu;
    for(unsigned i=0;i<2;i++) {
        uint8_t query[14]={1,4,0,0,0,0,0,0x10,4,0,0,0x92,0,0};
        query[3]=(uint8_t)i;query[10]=(uint8_t)i;
        (void)request(PDC,0x22,query,sizeof(query),false);
    }
    S->mode=S->registration_raw=255;S->nas_status_error=0xffffffffu;
    S->pref_error=S->system_error=S->signal_error=0xffffffffu;
    S->direct_online_error=S->low_power_error=S->second_online_error=0xffffffffu;
    ims_wds_open();
    bool cold_ready=cold_sim_before_online();
    if(LOAD(&S->stop) || LOAD(&S->panic))goto close_clients;
    ims_data_init();ims_rtp_init();
    if(cold_ready){
        /* Subscribe before first attach. The IPA modem endpoint is already
         * present in low power. Give it the normal bounded hardware survey
         * before ONLINE, without cycling RF on an already-online modem. */
        voice_nas_subscribe();
        (void)ims_observer_bind(LOAD(&S->address[IMSA]),LOAD(&ims_status_epoch));
    }else{
        enable_online();read_status();activate_sim();voice_network_diagnostic();
    }
    log_line("bbgnss: worker reached hardware survey alive=%u stop=%u panic=%u\n",LOAD(&S->alive),LOAD(&S->stop),LOAD(&S->panic));
    if(!LOAD(&S->stop)) {
        polaris_ipa_probe(&S->ipa_hw);
        bool started=polaris_ipa_firmware_start(&S->ipa_hw,&polaris_ipa_image);
        if(started && !LOAD(&S->stop)) (void)polaris_ipa_path_start(&S->ipa_path,&S->ipa_hw);
        if(S->ipa_path.tables_ready && S->ipa_path.rx_ready && !S->ipa_path.failure && !LOAD(&S->stop)) {
            uint8_t payload[192];size_t size=ipa_init_payload(payload,sizeof(payload));
            uint64_t ipa_server=LOAD(&S->address[IPA]);
            S->ipa_init_attempted=1;
            bool ack=request(IPA,0x21,payload,size,false);
            STORE(&S->ipa_init_ack,ack && ipa_server && ipa_server==LOAD(&S->address[IPA]));
            if(LOAD(&S->ipa_init_ack))ipa_init_observe(S->reply,S->reply_length);
            S->ipa_init_error=S->last_qmi_error;
            for(unsigned ms=0;ms<5000 && !LOAD(&S->stop);ms+=100) {polaris_ipa_path_poll(&S->ipa_path);sleep_ms(100);}
            ipa_complete();
            if(cold_ready && LOAD(&S->ipa_complete_sent))ims_data_cold_port();
        }
        log_line("bbgnss: worker resumed after hardware survey alive=%u stop=%u panic=%u\n",LOAD(&S->alive),LOAD(&S->stop),LOAD(&S->panic));
        if(LOAD(&S->stop) || LOAD(&S->panic))goto close_clients;
        if(cold_ready)log_line("bbgnss: first online after IPA ready=%u\n",LOAD(&S->ipa_complete_sent));
        if(cold_ready || started)enable_online();
        read_status();
        if(cold_ready)voice_network_diagnostic();
        ims_search_poll();
    }
    if(!LOAD(&S->stop) && now_ms()+6000<LOC_STOP_AT_MS) read_preferences();
    if(LOAD(&S->address[LOC]) && !LOAD(&S->stop) && now_ms()+18000<LOC_STOP_AT_MS) {
        uint8_t events[11]={1,8,0,0x87,0,0,0,0,0,0,0};
        uint8_t start[25]={1,1,0,SESSION,0x10,4,0,1,0,0,0,0x12,4,0,1,0,0,0,0x13,4,0,0xe8,3,0,0};
        (void)request(LOC,0x3b,NULL,0,false);
        (void)request(LOC,0x4b,NULL,0,false);
        configure_nmea();
        if(request(LOC,0x21,events,sizeof(events),false)) {
            S->loc_start_attempted=1;
            S->loc_started=request(LOC,0x22,start,sizeof(start),false);
            S->loc_begin_ms=(uint32_t)now_ms();
            deadline=now_ms()+(S->mode==0?LOC_WINDOW_MS:10000);
            if(deadline>LOC_STOP_AT_MS) deadline=LOC_STOP_AT_MS;
            uint64_t next_status=now_ms(),next_voice=0;
            while(!LOAD(&S->stop) && !LOAD(&S->panic) && now_ms()<deadline && LOAD(&S->address[LOC])) {
                sleep_ms(100);
                data_tick();
                if(now_ms()>=next_status && now_ms()+6000<deadline) {
                    read_network_status();data_serving_sample();
                    if(ims_access_ready() && now_ms()>=next_voice){
                        voice_network_diagnostic();
                        next_voice=now_ms()+15000;
                    }else if(!S->registered)ims_search_poll();
                    next_status=now_ms()+5000;
                }
                if(!LOAD(&bb_cellular_airplane))ims_data_poll();
            }
            S->loc_end_ms=(uint32_t)now_ms();
        }
    } else log_line("bbgnss: no LOC service or run cancelled\n");
    if(!LOAD(&S->stop) && !LOAD(&S->panic) && now_ms()+8000<LOC_STOP_AT_MS) {read_network_status();data_serving_sample();read_signal();read_system_info();}
    if(!LOAD(&S->panic) && S->loc_start_attempted) {
        const uint8_t stop[4]={1,1,0,SESSION};
        S->loc_stop_ok=request(LOC,0x23,stop,sizeof(stop),true);
    }
    if(!LOAD(&S->panic)) restore_nmea();
    observe_cellular();
close_clients:
    if(!LOAD(&S->panic)) {
        data_stop();
        hr_stop();
        ims_rtp_stop();
        if(ims_host)S->ops->close(ims_host);
        ims_host=NULL;
        ims_wds_close();
        if(S->ipa_host) S->ops->close(S->ipa_host);
        S->ipa_host=NULL;S->ops->close(S->port);
    }
    S->port=NULL;
done:
    clear_cellular();
    if(!LOAD(&S->panic)) {
        polaris_ipa_path_quiesce(&S->ipa_path);
        polaris_ipa_firmware_stop(&S->ipa_hw);
        polaris_ipa_path_release(&S->ipa_path,!S->ipa_hw.fw_requires_clock);
        polaris_ipa_stop(&S->ipa_hw);
    }
    summary(); STORE(&S->alive,0); thread_terminate_self();
}
void bb_init(void)
{
    thread_t thread; STORE(&S->alive,1);
    S->persistent=1;
    hr_init();
    clear_cellular();
    log_line("bbgnss: polaris r114; persistent measured NAS UI; actual firmware read-only\n");
    if(kernel_thread_start(worker,NULL,&thread)==0) thread_deallocate(thread);
    else { STORE(&S->alive,0); log_line("bbgnss: worker creation failed\n"); }
}
void bb_quiesce(void) { STORE(&S->panic,1); STORE(&S->stop,1);clear_cellular(); }
void bb_stop(void)
{
    STORE(&S->stop,1);
    for(unsigned ms=0;ms<15000 && LOAD(&S->alive);ms+=10) sleep_ms(10);
    log_line("bbgnss: client stopped=%u\n",!LOAD(&S->alive));
    if(!LOAD(&S->alive)) summary();
}
void bb_wifi_stop(void)
{
    bb_stop();
    /* Do not let the owner destroy a transport while our client still uses it. */
    if(LOAD(&S->alive)) { log_line("bbgnss: retaining transport at stop deadline\n"); return; }
    bb_wifi_resume();
}

bool polaris_baseband_stopped(void) { return !LOAD(&S->alive); }
