/* SPDX-License-Identifier: MIT */
/* IMS data-control host. SDM845 IMSDCM v01, with the packed profile and
 * stop acknowledgement observed in the OpenIMSd Android captures. */
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include "polaris_ims_dcm_codec.h"
#define IMS_DATA_LOCAL_ID 0x14u
static int ims_registration=-1,ims_voice_service=-1;
SYSCTL_INT(_kern,OID_AUTO,hakios_ims_registration,CTLFLAG_RD|CTLFLAG_LOCKED,&ims_registration,0,"Actual IMS registration, -1 unknown");
SYSCTL_INT(_kern,OID_AUTO,hakios_ims_voice,CTLFLAG_RD|CTLFLAG_LOCKED,&ims_voice_service,0,"Actual IMS voice availability, -1 unknown");
static struct qrtr_port *ims_host;
struct ims_transport_peers {uint64_t dpm,wda,wds,dsd,ipa,epoch;uint32_t home,config,card;};
enum ims_bearer_stage {
 IMS_DPM_OPEN=1, IMS_WDA_VERIFIED, IMS_MUX_BOUND, IMS_PRIMARY_QUERY,
 IMS_PRIMARY_VERIFIED, IMS_FAMILY_BOUND, IMS_CLIENT_BLOCKED
};
static struct {
 uint32_t node,port;uint16_t transaction,message,indication_tx;
 struct ims_dcm_option sequence,subscription,slot,instance,request_instance;
 uint32_t family;uint16_t profile;
 char apn[101];bool pending;
 uint32_t handle;uint8_t local_id;
 bool uncertain,notified,closing,suspended,accepting,bootstrap;uint64_t next_poll;unsigned stage;
 struct ims_transport_peers peers;
 /* DPM owns the physical embedded port. It has no SIM or subscription
  * binding. Never reuse an OPEN across a QRTR transport restart. */
 uint64_t cold_dpm,cold_ipa,cold_epoch;
 bool cold_attempted,cold_open,cold_uncertain;
 bool publish_pending,host_published,prepare_attempted;unsigned prepared,wda_reports;
 uint64_t publish_deadline;
 bool port_candidate,port_recheck;unsigned port_stage;
 char address[80];
} ims_data={.local_id=IMS_DATA_LOCAL_ID};
static LCK_GRP_DECLARE(ims_data_group,"polaris-ims-data");
static LCK_MTX_DECLARE(ims_data_lock,&ims_data_group);
static bool ims_data_accept(void);
static bool ims_data_indication(bool,unsigned);
/* Keep each rejection reason visible even if other malformed frames flood
 * the host. Only count frames and log header metadata, never payloads. */
static bool ims_data_trace(unsigned *counter){
 unsigned n=__atomic_add_fetch(counter,1,__ATOMIC_RELAXED);
 return n<=4 || !(n&(n-1));
}
static void ims_data_result_instance(uint32_t node,uint32_t port,uint16_t tx,uint16_t msg,
                                     unsigned error,struct ims_dcm_option instance){
 static unsigned replies,rejections,send_failures;
 uint8_t p[21];
 size_t bytes=ims_dcm_reply(p,sizeof(p),tx,msg,error,(struct ims_dcm_ids){.instance=instance});
 if(!bytes)return;
 int sent=S->ops->send(ims_host,node,port,p,bytes);
 if(ims_data_trace(sent?&send_failures:error?&rejections:&replies))
  log_line("ims-data: host ACK msg=%04x error=%u send_error=%u instance_echo=%u\n",
           msg,error,(unsigned)sent,(unsigned)instance.present);
}
static void ims_data_result(uint32_t node,uint32_t port,uint16_t tx,uint16_t msg,unsigned error){
 ims_data_result_instance(node,port,tx,msg,error,(struct ims_dcm_option){0});
}
/* Keep carrier policy and state ownership separate from wire decoding. */
static unsigned ims_data_activation_policy(const struct ims_dcm_request *req){
 const uint8_t *apn=req->apn;
 if(req->apn_bytes!=3 || (apn[0]|32)!='i' || (apn[1]|32)!='m' || (apn[2]|32)!='s')return 94;
 if(req->type!=0 || (req->rat!=1 && req->rat!=2) || req->family>1)return 48;
 /* EPC captures carry 0xffff0002 for 3GPP profile 2. Never forward the
  * high half of the profile word as a 3GPP2 index. */
 uint16_t profile=(uint16_t)req->profile;
 if(((req->profile>>16)!=0 && (req->profile>>16)!=0xffff) || (profile>255 && profile!=0xffff))return 10;
 return 0;
}
static void ims_data_rx(void *ctx,uint32_t node,uint32_t port,const void *data,size_t size){
 (void)ctx;const uint8_t *p=data;
 static unsigned malformed,wrong_kind,zero_tx,control,activation;
 if(!envelope_ok(p,size)){
  if(ims_data_trace(&malformed))log_line("ims-data: dropped invalid envelope msg=%04x bytes=%u\n",
      p && size>=7?(unsigned)le16(p+3):0,(unsigned)size);
  return;
 }
 unsigned msg=le16(p+3);uint16_t tx=le16(p+1);
 if(p[0]!=0 || !tx){
  if(ims_data_trace(p[0]?&wrong_kind:&zero_tx))log_line("ims-data: dropped %s msg=%04x bytes=%u\n",
      p[0]?"non-request":"zero transaction",msg,(unsigned)size);
  return;
 }
 if(ims_data_trace(msg==0x20 || msg==0x21?&activation:&control))
  log_line("ims-data: host request msg=%04x bytes=%u\n",msg,(unsigned)size);
 struct ims_dcm_request req;
 bool valid=ims_dcm_decode(msg,p+7,size-7,&req);
 if(msg==0x23){
  static unsigned links;
  if(ims_data_trace(&links))log_line("ims-data: modem link format_valid=%u family=%u\n",
                                    (unsigned)valid,valid?req.family:255u);
 }
 if(!valid){ims_data_result(node,port,tx,msg,msg==0x21 || msg==0x22?9:1);return;}
 if(msg==0x2e || msg==0x31){
  ims_data_result_instance(node,port,tx,msg,0,req.instance);return;
 }
 if(msg==0x33 && req.instance.present)log_line("ims-data: modem release instance=%u\n",req.instance.value);
 if(req.has_rcs)log_line("ims-data: RCS mask=%llx\n",(unsigned long long)req.rcs_mask);
 if(msg!=0x20 && msg!=0x21 && msg!=0x22){
  ims_data_result(node,port,tx,msg,0);return;
 }
 if(msg==0x21 || msg==0x22){
  if(req.local!=ims_data.local_id){ims_data_result(node,port,tx,msg,9);return;}
  lck_mtx_lock(&ims_data_lock);
  if(ims_data.pending){lck_mtx_unlock(&ims_data_lock);ims_data_result(node,port,tx,msg,19);return;}
  if(!ims_data.handle || node!=ims_data.node || port!=ims_data.port ||
     (req.instance.present && !ims_dcm_same(req.instance,ims_data.instance))){
   lck_mtx_unlock(&ims_data_lock);ims_data_result(node,port,tx,msg,9);return;
  }
  ims_data.transaction=tx;ims_data.message=msg;ims_data.request_instance=req.instance;
  ims_data.closing=msg==0x21;ims_data.pending=true;
  lck_mtx_unlock(&ims_data_lock);return;
 }
 unsigned error=ims_data_activation_policy(&req);
 if(error){ims_data_result(node,port,tx,msg,error);return;}
 uint16_t profile=(uint16_t)req.profile;
 lck_mtx_lock(&ims_data_lock);
 if(ims_data.pending){lck_mtx_unlock(&ims_data_lock);ims_data_result(node,port,tx,msg,19);return;}
 if((ims_data.handle || ims_data.uncertain) && (node!=ims_data.node || port!=ims_data.port ||
    req.family!=ims_data.family || profile!=ims_data.profile || !ims_dcm_same(req.subscription,ims_data.subscription) ||
    !ims_dcm_same(req.slot,ims_data.slot) || !ims_dcm_same(req.instance,ims_data.instance))){
  lck_mtx_unlock(&ims_data_lock);ims_data_result(node,port,tx,msg,94);return;
 }
 if(ims_data.family!=req.family && ims_data.stage==IMS_FAMILY_BOUND)ims_data.stage=IMS_PRIMARY_VERIFIED;
 ims_data.node=node;ims_data.port=port;ims_data.transaction=tx;ims_data.message=msg;
 ims_data.sequence=req.sequence;ims_data.subscription=req.subscription;ims_data.slot=req.slot;ims_data.instance=req.instance;
 ims_data.suspended=false;ims_data.next_poll=0;ims_data.family=req.family;ims_data.profile=profile;
 copy_bytes(ims_data.apn,req.apn,req.apn_bytes);ims_data.apn[req.apn_bytes]=0;
 ims_data.pending=ims_data.accepting=true;
 lck_mtx_unlock(&ims_data_lock);
 /* The modem's QMI request deadline is independent of radio/IPA startup.
  * This ACK confirms syntax only. No connected indication precedes a real IP. */
 bool acknowledged=ims_data_accept();
 lck_mtx_lock(&ims_data_lock);ims_data.accepting=false;if(!acknowledged)ims_data.pending=false;lck_mtx_unlock(&ims_data_lock);
 log_line("ims-data: modem requested PDN family=%u rat=%u instance_present=%u profile=%u apn_bytes=%u\n",
          req.family,req.rat,(unsigned)req.instance.present,(unsigned)profile,(unsigned)req.apn_bytes);
}
static void ims_data_init(void){
 if(ims_host)return;
 ims_host=S->ops->open(ims_data_rx,NULL,NULL);
 ims_data.publish_pending=ims_host!=NULL;
 log_line("ims-data: host service=770 open=%u waiting for IMS port\n",(unsigned)ims_data.publish_pending);
}
static bool ims_data_host_available(void){
 return ims_host && (ims_data.publish_pending || ims_data.host_published);
}
/* The worker owns publication. Allow the modem to discover IMSDCM after
 * the idle IMS port is bound. Limit the wait on a slow attach or missing
 * mapping, so receiving control requests never requires a working PDN. */
enum {IMS_HOST_WAIT_MS=25000};
static void ims_data_publish(bool prebound){
 if(!ims_host || !ims_data.publish_pending || LOAD(&S->stop) || LOAD(&S->panic))return;
 if(S->mode || LOAD(&bb_cellular_airplane)){ims_data.publish_deadline=0;return;}
 uint64_t now=now_ms();
 if(!ims_data.publish_deadline)ims_data.publish_deadline=now+IMS_HOST_WAIT_MS;
 if(!prebound && now<ims_data.publish_deadline)return;
 void *gl=__atomic_load_n(&modem_gl,__ATOMIC_ACQUIRE);
 if(!gl)return;
 lck_mtx_lock(&ims_data_lock);
 bool busy=ims_data.pending || ims_data.accepting || ims_data.handle || ims_data.closing ||
           ims_data.uncertain || ims_data.notified || ims_data.stage || ims_data.bootstrap;
 lck_mtx_unlock(&ims_data_lock);
 if(busy || LOAD(&S->stop) || LOAD(&S->panic) || LOAD(&bb_cellular_airplane))return;
 /* A request may arrive synchronously. Never hold the receive lock or
  * publish twice, even if the transport returns an ambiguous error. */
 ims_data.publish_pending=false;
 int error=mi8_glink_qrtr_publish(gl,ims_host,770,1,0);
 ims_data.host_published=error==0;
 log_line("ims-data: host service=770 published error=%u phase=%s wait_ms=%u\n",
          (unsigned)error,prebound?"prebound":"timeout",(unsigned)(now+IMS_HOST_WAIT_MS-ims_data.publish_deadline));
}

static bool ims_data_accept(void){
 uint8_t p[32];
 struct ims_dcm_ids ids={ims_data.local_id,ims_data.sequence,ims_data.instance};
 size_t bytes=ims_dcm_reply(p,sizeof(p),ims_data.transaction,0x20,0,ids);
 if(!bytes)return false;
 int error=S->ops->send(ims_host,ims_data.node,ims_data.port,p,bytes);
 log_line("ims-data: activation syntax ACK send_error=%u\n",(unsigned)error);
 return error==0;
}
static bool ims_data_pdp_reply(void){
 uint8_t p[25];
 struct ims_dcm_ids ids={.local=ims_data.local_id,.instance=ims_data.request_instance};
 size_t bytes=ims_dcm_reply(p,sizeof(p),ims_data.transaction,ims_data.message,0,ids);
 if(!bytes)return false;
 int sent=S->ops->send(ims_host,ims_data.node,ims_data.port,p,bytes);
 log_line("ims-data: %s ACK send_error=%u\n",ims_data.closing?"deactivation":"address query",(unsigned)sent);
 return sent==0;
}
static bool ims_data_indication(bool connected,unsigned error){
 uint8_t p[80];
 struct ims_dcm_ids ids={ims_data.local_id,ims_data.sequence,
                         ims_data.message==0x22?ims_data.request_instance:ims_data.instance};
 /* The serialized poller owns the independent non-zero indication sequence. */
 if(++ims_data.indication_tx==0)ims_data.indication_tx=1;
 size_t bytes=ims_dcm_indication(p,sizeof(p),ims_data.indication_tx,ims_data.message,ids,error,ims_data.family,
                                 connected?ims_data.address:NULL,connected?strlen(ims_data.address):0);
 if(!bytes)return false;
 int result_code=S->ops->send(ims_host,ims_data.node,ims_data.port,p,bytes);
 log_line("ims-data: bearer indication connected=%u send_error=%u\n",connected,(unsigned)result_code);
 return result_code==0;
}
static bool ims_data_settings(void){
 const uint8_t ask[]={0x10,4,0,0,0x23,0,0};
 if(!ims_wds_request(0x2d,ask,sizeof(ask)))return false;
 size_t n;const uint8_t *ip=tlv(S->reply,S->reply_length,ims_data.family?0x25:0x1e,&n);
 if(!ip || n!=(ims_data.family?17u:4u))return false;
 if(ims_data.family){
  if(ip[16]>128)return false;
  bool nonzero=false;for(unsigned i=0;i<16;i++)if(ip[i])nonzero=true;if(!nonzero)return false;
  snprintf(ims_data.address,sizeof(ims_data.address),"%x:%x:%x:%x:%x:%x:%x:%x",
   ip[0]*256+ip[1],ip[2]*256+ip[3],ip[4]*256+ip[5],ip[6]*256+ip[7],
   ip[8]*256+ip[9],ip[10]*256+ip[11],ip[12]*256+ip[13],ip[14]*256+ip[15]);
 }else{
  uint32_t value=le32(ip);if(!value)return false;
  snprintf(ims_data.address,sizeof(ims_data.address),"%u.%u.%u.%u",
   (unsigned)(value>>24),(unsigned)((value>>16)&255),(unsigned)((value>>8)&255),(unsigned)(value&255));
 }
 return true;
}
static struct ims_transport_peers ims_transport_snapshot(void){
 /* Sample the generation first. The matching check after the address loads
  * also detects a peer that disappeared and returned at the same port. */
 uint64_t epoch=LOAD(&S->transport_epoch);
 uint32_t home=LOAD(&ims_home_epoch),config=LOAD(&ims_config_epoch),card=LOAD(&ims_card_epoch);
 return (struct ims_transport_peers){LOAD(&S->address[DPM]),LOAD(&S->address[WDA]),
   LOAD(&S->address[WDS]),LOAD(&S->address[DSD]),LOAD(&S->address[IPA]),epoch,home,config,card};
}
static bool ims_transport_current(const struct ims_transport_peers *peers){
 return peers->dpm==LOAD(&S->address[DPM]) && peers->wda==LOAD(&S->address[WDA]) &&
        peers->wds==LOAD(&S->address[WDS]) && peers->dsd==LOAD(&S->address[DSD]) &&
        peers->ipa==LOAD(&S->address[IPA]) && peers->epoch==LOAD(&S->transport_epoch) &&
        peers->home==LOAD(&ims_home_epoch) && peers->config==LOAD(&ims_config_epoch) &&
        peers->card==LOAD(&ims_card_epoch);
}
static bool ims_transport_open(void){
 /* SDM845 embedded interface 1, AP transmit endpoint 2, receive endpoint 10.
  * DPM returns only the standard QMI result, validated by request(). */
 const uint8_t open[]={0x11,17,0,1,4,0,0,0,1,0,0,0,2,0,0,0,10,0,0,0};
 if(ims_data.cold_attempted && ims_data.cold_epoch==LOAD(&S->transport_epoch) &&
    ims_data.cold_dpm==LOAD(&S->address[DPM]) && ims_data.cold_ipa==LOAD(&S->address[IPA])){
  if(ims_data.cold_uncertain)return false;
  if(ims_data.cold_open)return true;
 }
 return request(DPM,0x20,open,sizeof(open),false);
}
/* DL must fit the AP's 8 KiB receive buffer. UL describes the modem's
 * aggregate capacity observed on Polaris. The AP still sends one frame
 * per transfer with a 1500-byte IP MTU and a four-byte QMAPv1 header. */
enum {IMS_WDA_DL_COUNT=10,IMS_WDA_DL_BYTES=8192,IMS_WDA_UL_COUNT=32,IMS_WDA_UL_BYTES=16384,IMS_WDA_MIN_BYTES=1504};
struct ims_wda_format {unsigned link,ul,dl,count,bytes,qos,padding,tx_count,tx_bytes;};
static unsigned ims_wda_field(bool received,unsigned tag,unsigned width){
 /* A timeout may leave the previous reply in the shared buffer. */
 uint64_t value;
 return received && exact(S->reply,S->reply_length,tag,width,&value)?(unsigned)value:0xffffffffu;
}
static struct ims_wda_format ims_format_reply(bool accepted,const char *phase,bool report){
 bool received=accepted || S->last_qmi_error!=0xffffffffu;
 struct ims_wda_format f={
  .link=ims_wda_field(received,0x11,4),.ul=ims_wda_field(received,0x12,4),.dl=ims_wda_field(received,0x13,4),
  .count=ims_wda_field(received,0x15,4),.bytes=ims_wda_field(received,0x16,4),
  .qos=ims_wda_field(received,0x10,1),.padding=ims_wda_field(received,0x1a,4),
  .tx_count=ims_wda_field(received,0x17,4),.tx_bytes=ims_wda_field(received,0x18,4)
 };
 if(report){
  log_line("ims-data: WDA %s link=%u ul=%u dl=%u count=%u bytes=%u qos=%u padding=%u tx_count=%u tx_bytes=%u error=%u\n",
           phase,f.link,f.ul,f.dl,f.count,f.bytes,f.qos,f.padding,f.tx_count,f.tx_bytes,S->last_qmi_error);
  /* Only expose the fixed-width DL size, before GET reuses the SET buffer. */
  size_t n=0;const uint8_t *raw=received?tlv(S->reply,S->reply_length,0x16,&n):NULL;
  if(raw && n==4)
   log_line("ims-data: WDA wire phase=%s tag=16 raw=%02x%02x%02x%02x\n",
            phase,(unsigned)raw[0],(unsigned)raw[1],(unsigned)raw[2],(unsigned)raw[3]);
  else log_line("ims-data: WDA wire phase=%s tag=16 raw=unknown width=%u\n",phase,(unsigned)n);
 }
 return f;
}
static const char *ims_wda_protocol_error(const struct ims_wda_format *f){
 if(f->link!=2)return "link";
 if(f->ul!=5)return "ul_protocol";
 if(f->dl!=5)return "dl_protocol";
 if(f->qos)return "qos";
 if(f->padding)return "padding";
 if(!f->count || f->count>IMS_WDA_DL_COUNT)return "dl_count";
 if(!f->tx_count || f->tx_count>IMS_WDA_UL_COUNT)return "ul_count";
 if(f->tx_bytes<IMS_WDA_MIN_BYTES)return "ul_bytes_too_small";
 if(f->tx_bytes>IMS_WDA_UL_BYTES)return f->tx_bytes==0xffffffffu?"ul_bytes_invalid":"ul_bytes_too_large";
 return NULL;
}
static const char *ims_wda_incompatible(const struct ims_wda_format *f){
 const char *reason=ims_wda_protocol_error(f);
 if(reason)return reason;
 if(f->bytes<IMS_WDA_MIN_BYTES)return "dl_bytes_too_small";
 if(f->bytes>IMS_WDA_DL_BYTES)return f->bytes==0xffffffffu?"dl_bytes_invalid":"dl_bytes_too_large";
 return NULL;
}
static bool ims_wda_rejected(bool report,const char *phase,const char *reason){
 if(report)log_line("ims-data: WDA rejected phase=%s reason=%s\n",phase,reason);
 return false;
}
static bool ims_ipa_operational(void){
 return !LOAD(&bb_cellular_airplane) &&
        !LOAD(&S->stop) && !LOAD(&S->panic) && S->ipa_complete_sent &&
        S->ipa_path.tables_ready && S->ipa_path.rx_ready && S->ipa_path.tx_ready &&
        !S->ipa_path.failure && S->ipa_hw.firmware_started && !S->ipa_hw.firmware_stopped &&
        S->ipa_hw.clock_on && !S->ipa_hw.clock_off;
}
static bool ims_transport_hardware_ready(void){
 return S->registered && S->sim_ready && !S->mode && ims_ipa_operational();
}
static bool ims_transport_idle(const struct ims_transport_peers *peers,bool (*other_traffic_idle)(void)){
 if(!ims_transport_hardware_ready() || !ims_transport_current(peers) || !other_traffic_idle())return false;
 lck_mtx_lock(&ims_data_lock);
 bool idle=!ims_data.stage && !ims_data.pending && !ims_data.accepting && !ims_data.closing &&
           !ims_data.handle && !ims_data.uncertain && !ims_data.notified && !ims_data.bootstrap;
 lck_mtx_unlock(&ims_data_lock);
 return idle && ims_transport_current(peers);
}
static bool ims_transport_format(const struct ims_transport_peers *peers,bool (*other_traffic_idle)(void)){
 const uint8_t endpoint[]={0x10,8,0,4,0,0,0,1,0,0,0};
 /* A pending activation retries format negotiation. Bound the complete
  * diagnostic to four attempts without changing the worker's retry policy. */
 bool report=ims_data.wda_reports<4;
 if(report)ims_data.wda_reports++;
 if(other_traffic_idle){
  bool observed=request(WDA,0x21,endpoint,sizeof(endpoint),false);
  if(!ims_transport_idle(peers,other_traffic_idle))return false;
  (void)ims_format_reply(observed,"initial",report);
  if(!observed && S->last_qmi_error==0xffffffffu)return ims_wda_rejected(report,"initial","no_reply");
 }
 /* SET uses different TLVs from its response for padding and UL limits.
  * Raw IP, QMAPv1, no QoS or extra padding, embedded interface 1. */
 const uint8_t format[]={
  0x10,1,0,0,0x11,4,0,2,0,0,0,0x12,4,0,5,0,0,0,0x13,4,0,5,0,0,0,
  0x15,4,0,IMS_WDA_DL_COUNT,0,0,0,0x16,4,0,IMS_WDA_DL_BYTES&255,IMS_WDA_DL_BYTES>>8,0,0,
  0x17,8,0,4,0,0,0,1,0,0,0,0x19,4,0,0,0,0,0,
  0x1b,4,0,IMS_WDA_UL_COUNT,0,0,0,0x1c,4,0,IMS_WDA_UL_BYTES&255,IMS_WDA_UL_BYTES>>8,0,0};
 bool ok=request(WDA,0x20,format,sizeof(format),false);
 struct ims_wda_format set=ims_format_reply(ok,"SET",report);
 if(!ok)return ims_wda_rejected(report,"SET",S->last_qmi_error==0xffffffffu?"no_reply":"qmi_error");
 if(!ims_transport_current(peers))return ims_wda_rejected(report,"SET","peer_changed");
 if(!ims_transport_hardware_ready())return ims_wda_rejected(report,"SET","hardware_unavailable");
 if(other_traffic_idle && !ims_transport_idle(peers,other_traffic_idle))return ims_wda_rejected(report,"SET","no_longer_idle");
 ok=request(WDA,0x21,endpoint,sizeof(endpoint),false);
 struct ims_wda_format get=ims_format_reply(ok,"GET",report);
 if(!ok)return ims_wda_rejected(report,"GET",S->last_qmi_error==0xffffffffu?"no_reply":"qmi_error");
 if(!ims_transport_current(peers))return ims_wda_rejected(report,"GET","peer_changed");
 if(!ims_transport_hardware_ready())return ims_wda_rejected(report,"GET","hardware_unavailable");
 if(other_traffic_idle && !ims_transport_idle(peers,other_traffic_idle))return ims_wda_rejected(report,"GET","no_longer_idle");
 /* Polaris reports 63 in *both* DL-size fields. This establishes QMAP
  * framing for a client-local mux bind only. Keep the full data checks
  * below, including the 1504-byte minimum, even on a real activation. */
 if(other_traffic_idle && set.bytes==63 && get.bytes==63 &&
    !ims_wda_protocol_error(&set) && !ims_wda_protocol_error(&get) &&
    set.count==get.count && set.tx_count==get.tx_count && set.tx_bytes==get.tx_bytes)
  ims_data.port_candidate=true;
 /* Both replies must agree and respect the limits for each direction. */
 const char *reason=ims_wda_incompatible(&set);
 if(reason)return ims_wda_rejected(report,"SET",reason);
 reason=ims_wda_incompatible(&get);
 if(reason)return ims_wda_rejected(report,"GET",reason);
 if(set.count!=get.count)return ims_wda_rejected(report,"compare","dl_count_mismatch");
 if(set.bytes!=get.bytes)return ims_wda_rejected(report,"compare","dl_bytes_mismatch");
 if(set.tx_count!=get.tx_count)return ims_wda_rejected(report,"compare","ul_count_mismatch");
 if(set.tx_bytes!=get.tx_bytes)return ims_wda_rejected(report,"compare","ul_bytes_mismatch");
 return true;
}
static const char *ims_dpm_capability(bool ok,unsigned tag){
 uint64_t value;
 if(!ok || !exact(S->reply,S->reply_length,tag,1,&value) || value>1)return "unknown";
 return value?"1":"0";
}
static bool ims_cold_port_current(const struct ims_transport_peers *peers){
 return peers->dpm && peers->ipa && peers->wds && peers->wda && peers->dsd &&
        (S->mode==5 || S->mode==1) && !S->registered && !S->online_attempted &&
        ims_host && ims_data.publish_pending && !ims_data.host_published &&
        ims_ipa_operational() && ims_transport_current(peers);
}
/* The embedded endpoint is needed before the first attach. Only enter on
 * a cold, provisioned modem with RF still offline and the DCM unpublished.
 * Never bind a client, negotiate a bearer or enable RF from this path. */
static void ims_data_cold_port(void){
 const struct ims_transport_peers peers=ims_transport_snapshot();
 if(ims_data.cold_attempted || !ims_cold_port_current(&peers))return;
 uint64_t status,shim;
 bool idle=request(WDS,0x22,NULL,0,false) && exact(S->reply,S->reply_length,1,1,&status) && status==1;
 if(!idle || !ims_cold_port_current(&peers)){
  log_line("ims-data: cold port idle=%u error=%u skipped=1\n",idle,S->last_qmi_error);return;
 }
 bool caps=request(DPM,0x22,NULL,0,false);
 bool supported=caps && exact(S->reply,S->reply_length,0x10,1,&shim) && shim==1;
 log_line("ims-data: cold DPM shim=%s error=%u\n",ims_dpm_capability(caps,0x10),S->last_qmi_error);
 if(!supported || !ims_cold_port_current(&peers))return;
 ims_data.cold_dpm=peers.dpm;ims_data.cold_ipa=peers.ipa;ims_data.cold_epoch=peers.epoch;
 ims_data.cold_attempted=true;
 bool ack=ims_transport_open();
 ims_data.cold_open=ack && ims_cold_port_current(&peers);
 ims_data.cold_uncertain=!ims_data.cold_open && (ack || !S->last_qmi_error || S->last_qmi_error==0xffffffffu);
 log_line("ims-data: cold DPM opened=%u uncertain=%u error=%u\n",
          ims_data.cold_open,ims_data.cold_uncertain,S->last_qmi_error);
}
/* Optional, called only by the serialized worker after both primary client
 * bindings and the IMS APN mapping were verified. The callback rechecks
 * client identity and other traffic without doing QMI I/O. No poller calls
 * this implicitly. A prepared port is not a WDS session or a connected PDN. */
static inline bool ims_data_prepare_transport(bool primary_and_mapping_verified,bool (*other_traffic_idle)(void)){
 if(!primary_and_mapping_verified || !other_traffic_idle || !ims_data_host_available() ||
    ims_data.prepare_attempted)return false;
 const struct ims_transport_peers peers=ims_transport_snapshot();
 if(!peers.dpm || !peers.wda || !peers.wds || !peers.dsd || !peers.ipa ||
    !ims_transport_idle(&peers,other_traffic_idle))return false;
 ims_data.prepare_attempted=true;
 uint64_t status=0;
 bool disconnected=request(WDS,0x22,NULL,0,false) &&
                   exact(S->reply,S->reply_length,1,1,&status) && status==1;
 log_line("ims-data: transport preflight disconnected=%u status=%u error=%u\n",
          disconnected,(unsigned)status,S->last_qmi_error);
 if(!disconnected || !ims_transport_idle(&peers,other_traffic_idle))return false;
 /* Optional diagnostic in idle preflight only. Unsupported or missing
  * capabilities leave OPEN_PORT unchanged. Activation skips this query. */
 if(!ims_data.cold_attempted || ims_data.cold_epoch!=peers.epoch){
  bool caps=request(DPM,0x22,NULL,0,false);
  log_line("ims-data: DPM capabilities ok=%u shim=%s error=%u cap11=%s cap12=%s\n",
           (unsigned)caps,ims_dpm_capability(caps,0x10),S->last_qmi_error,
           ims_dpm_capability(caps,0x11),ims_dpm_capability(caps,0x12));
 }
 if(!ims_transport_idle(&peers,other_traffic_idle))return false;
 bool opened=ims_transport_open() && ims_transport_current(&peers) && ims_transport_hardware_ready();
 log_line("ims-data: transport DPM opened=%u error=%u\n",opened,S->last_qmi_error);
 if(!opened)return false;
 ims_data.peers=peers;ims_data.prepared=IMS_DPM_OPEN;
 if(!ims_transport_idle(&peers,other_traffic_idle))return false;
 bool verified=ims_transport_format(&peers,other_traffic_idle) && ims_transport_current(&peers) && ims_transport_hardware_ready();
 log_line("ims-data: transport WDA verified=%u error=%u\n",verified,S->last_qmi_error);
 if(!verified)return false;
 ims_data.prepared=IMS_WDA_VERIFIED;
 ims_data.port_candidate=true;
 return ims_transport_idle(&peers,other_traffic_idle);
}
static bool ims_bearer_ready(void){
 return ims_data.peers.wds && ims_transport_current(&ims_data.peers) &&
        ims_transport_hardware_ready() && (ims_data.handle || S->home_packet);
}
static bool ims_port_ready(bool (*idle)(void)){
 return ims_bearer_ready() && (!idle || ims_transport_idle(&ims_data.peers,idle));
}
static bool ims_port_disconnected(bool (*idle)(void)){
 if(!ims_port_ready(idle))return false;
 uint64_t status=255;
 bool ok=ims_wds_request(0x22,NULL,0) && ims_port_ready(idle) &&
         exact(S->reply,S->reply_length,1,1,&status) && status==1;
 log_line("ims-data: bearer WDS disconnected=%u status=%u error=%u\n",(unsigned)ok,(unsigned)status,S->last_qmi_error);
 return ok;
}
/* Client setup is independent of family selection and WDS START. Only the
 * serialized worker advances either cursor. Recheck after every QMI wait. */
static bool ims_port_bind(unsigned *stage,bool (*idle)(void)){
 if(!*stage || *stage==IMS_WDA_VERIFIED){
  const uint8_t bind[]={0x10,8,0,4,0,0,0,1,0,0,0,0x11,1,0,2};
  if(!ims_port_ready(idle))return false;
  *stage=IMS_CLIENT_BLOCKED;
  bool bound=ims_wds_request(0xa2,bind,sizeof(bind));
  log_line("ims-data: bearer WDS mux=2 accepted=%u error=%u\n",(unsigned)bound,S->last_qmi_error);
  if(!bound || !ims_transport_current(&ims_data.peers))return false;
  *stage=IMS_MUX_BOUND;
 }
 if(*stage==IMS_MUX_BOUND){
  const uint8_t primary[]={1,4,0,1,0,0,0};
  if(!ims_port_ready(idle))return false;
  /* Even on timeout the modem may already have applied BIND. Only GET
   * can resume this setup, and an explicit refusal blocks this generation. */
  *stage=IMS_PRIMARY_QUERY;
  bool accepted=ims_wds_request(0xaf,primary,sizeof(primary));
  if(!ims_transport_current(&ims_data.peers))return false;
  if(!accepted && S->last_qmi_error && S->last_qmi_error!=0xffffffffu)*stage=IMS_CLIENT_BLOCKED;
  log_line("ims-data: bearer WDS primary bind accepted=%u error=%u\n",(unsigned)accepted,S->last_qmi_error);
  if(!accepted)return false;
 }
 if(*stage==IMS_PRIMARY_QUERY){
  if(!ims_port_ready(idle))return false;
  uint64_t subscription=0;
  bool verified=ims_wds_request(0xb0,NULL,0) && ims_port_ready(idle) &&
                exact(S->reply,S->reply_length,0x10,4,&subscription) && subscription==1;
  if(!verified)return false;
  *stage=IMS_PRIMARY_VERIFIED;
  log_line("ims-data: bearer WDS primary verified\n");
 }
 return *stage==IMS_PRIMARY_VERIFIED;
}
static void ims_wds_prebind(bool (*idle)(void)){
 if(!idle || !ims_data.port_candidate || !ims_data.prepared || ims_data.port_stage ||
    !ims_data_host_available() || !ims_port_ready(idle))return;
 ims_data.port_candidate=false;
 if(!ims_port_disconnected(idle))return;
 if(!ims_port_bind(&ims_data.port_stage,idle))return;
 bool disconnected=ims_port_disconnected(idle);
 log_line("ims-data: bearer WDS prebound=%u transport_verified=%u\n",
          (unsigned)disconnected,(unsigned)(ims_data.prepared==IMS_WDA_VERIFIED));
 if(disconnected && ims_port_ready(idle))ims_data_publish(true);
}
static bool ims_bearer_bind(void){
 if(ims_data.stage==IMS_WDA_VERIFIED && ims_data.port_stage){
  /* Revalidate even a successful idle bind before choosing a family.
   * A lost mux ACK cannot be queried. Never repeat that write. */
  ims_data.stage=ims_data.port_stage==IMS_PRIMARY_VERIFIED?IMS_PRIMARY_QUERY:ims_data.port_stage;
  ims_data.port_stage=0;ims_data.port_recheck=true;
 }
 if(ims_data.stage!=IMS_FAMILY_BOUND && !ims_port_bind(&ims_data.stage,NULL))return false;
 if(ims_data.stage==IMS_PRIMARY_VERIFIED){
  if(ims_data.port_recheck && !ims_port_disconnected(NULL))return false;
  ims_data.port_recheck=false;
  uint8_t family[]={1,1,0,ims_data.family?6:4};
  if(!ims_bearer_ready())return false;
  ims_data.stage=IMS_CLIENT_BLOCKED;
  if(!ims_wds_request(0x4d,family,sizeof(family)) || !ims_transport_current(&ims_data.peers))return false;
  ims_data.stage=IMS_FAMILY_BOUND;
 }
 return ims_data.stage==IMS_FAMILY_BOUND && ims_bearer_ready();
}
/* WDS START ignores the explicit APN if a 3GPP profile index is supplied.
 * Check that exact index on the same PRIMARY client immediately before START.
 * Never substitute the control client's cached discovery or another profile. */
enum {IMS_DCM_INVALID_PROFILE=10,IMS_DCM_INVALID_PDP_TYPE=28};
static unsigned ims_data_profile_error(void){
 const uint8_t query[]={1,2,0,0,(uint8_t)ims_data.profile};
 if(!ims_wds_request(0x2b,query,sizeof(query))){
  log_line("ims-data: dedicated profile verification failed error=%u\n",S->last_qmi_error);
  return S->last_qmi_error==IMS_DCM_INVALID_PDP_TYPE?IMS_DCM_INVALID_PDP_TYPE:IMS_DCM_INVALID_PROFILE;
 }
 /* The QRTR receive path has already checked framing, transaction,
  * service and result. Require positive evidence for each 3GPP field. */
 const uint8_t *p=S->reply;size_t size=S->reply_length,n;
 uint64_t disabled,pdp;
 const uint8_t *apn=tlv(p,size,0x14,&n);
 if(!apn || n!=3 || (apn[0]|32)!='i' || (apn[1]|32)!='m' || (apn[2]|32)!='s' ||
    !exact(p,size,0x2f,1,&disabled) || disabled)return IMS_DCM_INVALID_PROFILE;
 if(tlv(p,size,0x8e,&n) && (n!=1 || !exact(p,size,0x8e,1,&disabled) || disabled))return IMS_DCM_INVALID_PROFILE;
 if(!exact(p,size,0x11,1,&pdp) || (pdp!=3 && pdp!=(ims_data.family?2u:0u)))return IMS_DCM_INVALID_PDP_TYPE;
 /* Home and common PDP use a different enum from the 3GPP PDP type:
  * 0/1/2 are IPv4/IPv6/dual, 255 means no override is configured. */
 const uint8_t tags[]={0x46,0x7f};
 for(unsigned i=0;i<sizeof(tags);i++){
  if(!tlv(p,size,tags[i],&n))continue;
  if(!exact(p,size,tags[i],4,&pdp) || (pdp!=255 && pdp!=2 && pdp!=ims_data.family))
   return IMS_DCM_INVALID_PDP_TYPE;
 }
 return 0;
}
static void ims_data_activation_failed(unsigned error){
 /* A failed indication send must never turn into another WDS START. */
 (void)ims_data_indication(false,error);
 lck_mtx_lock(&ims_data_lock);ims_data.pending=false;lck_mtx_unlock(&ims_data_lock);
}
static void ims_data_poll(void){
 ims_data_publish(false);
 lck_mtx_lock(&ims_data_lock);
 bool pending=ims_data.pending,accepting=ims_data.accepting;
 /* Discard partial and complete setup even if the peer disappears while
  * idle. Never hand a live or ambiguous session over to a new WDS peer. */
 if(ims_data.prepared && (!ims_transport_current(&ims_data.peers) || !ims_transport_hardware_ready()))ims_data.prepared=0;
 if(!ims_transport_current(&ims_data.peers)){
  ims_data.stage=ims_data.port_stage=0;
  ims_data.port_recheck=ims_data.port_candidate=false;
 }
 if((ims_data.handle || ims_data.uncertain) && !ims_transport_current(&ims_data.peers))
  ims_data.peers.wds=0; /* Do not reuse a stale handle if a numeric port is recycled. */
 lck_mtx_unlock(&ims_data_lock);
 if(accepting)return;
 if(pending && ims_data.message==0x22){
  /* Serialize the query with START/STOP. Never report a cached address
   * after an interface loss or a failed WDS runtime-settings read. */
  bool current=ims_data.handle && ims_data.notified && ims_transport_hardware_ready() &&
               ims_transport_current(&ims_data.peers) && ims_data_settings() &&
               ims_transport_current(&ims_data.peers) && ims_transport_hardware_ready();
  if(!current)ims_data_result(ims_data.node,ims_data.port,ims_data.transaction,0x22,13);
  else if(ims_data_pdp_reply())(void)ims_data_indication(true,0);
  lck_mtx_lock(&ims_data_lock);ims_data.pending=false;lck_mtx_unlock(&ims_data_lock);
  return;
 }
 if(pending && ims_data.closing){
  uint8_t stop[7]={1,4,0};ims_wire_put32(stop+3,ims_data.handle);
  bool okay=ims_data.handle && ims_data.peers.wds && ims_transport_current(&ims_data.peers) &&
            !LOAD(&S->stop) && !LOAD(&S->panic) && !LOAD(&bb_cellular_airplane) && !S->mode &&
            ims_wds_request(0x21,stop,sizeof(stop)) && ims_transport_current(&ims_data.peers);
  if(okay){
   (void)ims_data_pdp_reply();
   ims_data_indication(false,13); /* Actual bearer stopped: QMI NoNetwork. */
   ims_data.handle=0;ims_data.uncertain=false;ims_data.notified=false;ims_data.suspended=true;
   ims_data.next_poll=now_ms()+30000;
  }else ims_data_result(ims_data.node,ims_data.port,ims_data.transaction,0x21,53);
  lck_mtx_lock(&ims_data_lock);ims_data.pending=ims_data.closing=false;lck_mtx_unlock(&ims_data_lock);
  return;
 }
 if(!pending || ims_data.message!=0x20 || ims_data.uncertain || !ims_transport_hardware_ready() ||
    (!ims_data.handle && !S->home_packet))return;
 if(now_ms()<ims_data.next_poll)return;
 ims_data.next_poll=now_ms()+10000;
 /* Use only the modem's actual IMS activation request. */
 if(!LOAD(&S->address[WDS]) || !LOAD(&S->address[WDA]) || !LOAD(&S->address[DPM]))return;
 if(!ims_data.stage){
  if(ims_data.handle || ims_data.uncertain)return;
  if(ims_data.prepared){ims_data.stage=ims_data.prepared;ims_data.prepared=0;}
  else ims_data.peers=ims_transport_snapshot();
 }
 if(!ims_transport_current(&ims_data.peers))return;
 if(!ims_data.stage){
  if(!ims_transport_open() || !ims_bearer_ready())return;
  ims_data.stage=IMS_DPM_OPEN;
 }
 if(ims_data.stage==IMS_DPM_OPEN){
  if(!ims_transport_format(&ims_data.peers,NULL) || !ims_bearer_ready())return;
  ims_data.stage=IMS_WDA_VERIFIED;
 }
 if(!ims_bearer_bind())return;
 if(!ims_data.handle && !ims_data.uncertain){
  if(ims_data.profile<=255){
   unsigned error=ims_data_profile_error();
   if(!ims_bearer_ready())return; /* Discard even a good reply from a stale generation. */
   if(error){ims_data_activation_failed(error);return;}
  }
  uint8_t start[128]={0},family=ims_data.family?6:4;
  struct ims_wire_writer body={start,sizeof(start),0};
  ims_wire_field(&body,0x14,ims_data.apn,strlen(ims_data.apn));
  ims_wire_field(&body,0x19,&family,1);
  uint8_t embedded=1;ims_wire_field(&body,0x35,&embedded,1);
  if(ims_data.profile<=255){uint8_t profile=(uint8_t)ims_data.profile;ims_wire_field(&body,0x31,&profile,1);}
  /* WDS START 0x38 is an APN type enum, separate from the DSD selector
   * and the profile bitmap. Classify just this bearer without changing
   * any saved profile. 0x39 applies only at connection establishment. */
  const uint8_t ims_type[4]={2,0,0,0},deny_roaming=1;
  ims_wire_field(&body,0x38,ims_type,sizeof(ims_type));
  ims_wire_field(&body,0x39,&deny_roaming,1);
  if(!body.data || !S->home_packet || !ims_transport_current(&ims_data.peers) || !ims_transport_hardware_ready())return;
  ims_data.uncertain=true;
  bool okay=ims_wds_request(0x20,start,body.used);uint64_t handle=0;
  if(!ims_transport_current(&ims_data.peers))return;
  /* A successful START may have created a bearer even if its handle
   * was omitted or unusable. A global STOP handle cannot identify it. */
  if(okay && exact(S->reply,S->reply_length,1,4,&handle) && handle && handle!=0xffffffffu){
   ims_data.handle=(uint32_t)handle;ims_data.uncertain=false;
   log_line("ims-data: dedicated IMS bearer accepted family=%u\n",family);
  }else{
   bool rejected=!okay && S->last_qmi_error && S->last_qmi_error!=0xffffffffu;
   log_line("ims-data: IMS bearer start error=%u outcome_ambiguous=%u invalid_handle=%u\n",
            S->last_qmi_error,(unsigned)!rejected,(unsigned)okay);
   if(rejected){
    ims_data.uncertain=false;
    if(ims_data.profile<=255)ims_data_activation_failed(S->last_qmi_error);
    else ims_data.next_poll=now_ms()+60000;
   }
   return;
  }
 }
 if(ims_data.handle && ims_bearer_ready() && ims_data_settings() && ims_bearer_ready()){
  if(!ims_data.notified){ims_data.notified=true;log_line("ims-data: actual IMS IP configuration ready family=%u\n",ims_data.family);}
  if(pending){
   if(!ims_data_indication(true,0))return;
   lck_mtx_lock(&ims_data_lock);ims_data.pending=false;lck_mtx_unlock(&ims_data_lock);
  }
 }
}

