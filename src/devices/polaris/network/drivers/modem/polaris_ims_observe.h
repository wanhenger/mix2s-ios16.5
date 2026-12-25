/* SPDX-License-Identifier: MIT */
/* Read-only IMS observations. Never log registration URIs or identities. */
static int ims_pdp=-1;
static uint32_t ims_status_epoch;
SYSCTL_INT(_kern,OID_AUTO,hakios_ims_pdp,CTLFLAG_RD|CTLFLAG_LOCKED,&ims_pdp,0,"IMS PDP status, -1 unknown");
static void ims_status_reset(void){
 __atomic_store_n(&ims_registration,-1,__ATOMIC_RELEASE);
 __atomic_store_n(&ims_voice_service,-1,__ATOMIC_RELEASE);
 __atomic_store_n(&ims_pdp,-1,__ATOMIC_RELEASE);
}
static void ims_status_peer_changed(void){
 __atomic_add_fetch(&ims_status_epoch,1,__ATOMIC_RELEASE);
 ims_status_reset();
}
static bool ims_observer_current(uint64_t address,uint32_t epoch){
 return address && LOAD(&S->address[IMSA])==address && LOAD(&ims_status_epoch)==epoch &&
        !LOAD(&S->stop) && !LOAD(&S->panic) && !LOAD(&bb_cellular_airplane);
}
/* SDM845 IMSA 1.36 type 2 is a packed u32 reason type + u16 cause.
 * Failure code zero in 0x26/0x28 means OTHER_FAILURE, not success. */
static void ims_pdp_detail(const uint8_t *p,size_t n,unsigned tag){
 size_t len;const uint8_t *v=tlv(p,n,tag,&len);
 if(v && len==6)log_line("voice-net: IMS PDP detail msg=%x type=%u cause=%u\n",
                        (unsigned)le16(p+3),le32(v),(unsigned)le16(v+4));
}
/* GET 0x37 and indication 0x38 share two optional IMSA type 3 aggregates.
 * Use the packed wire offsets, not the aligned C struct offsets. Report
 * only the member selected by the modem, keeping unknown masks opaque. */
static void ims_block_fields(const uint8_t *p,size_t n){
 unsigned msg=le16(p+3),present=0;
 for(unsigned tag=0x10;tag<=0x11;tag++){
  size_t len;const uint8_t *v=tlv(p,n,tag,&len);
  if(!v || len!=22)continue;
  present++;
  uint64_t mask=le32(v)|((uint64_t)le32(v+4)<<32);
  if(mask==1 || mask==4){
   const uint8_t *detail=v+(mask==1?8:16);
   log_line("voice-net: IMS block msg=%x tag=%x %s type=%u cause=%u\n",
            msg,tag,mask==1?"pdp":"handover",le32(detail),(unsigned)le16(detail+4));
  }else if(mask==2){
   log_line("voice-net: IMS block msg=%x tag=%x registration cause=%u\n",msg,tag,(unsigned)le16(v+14));
  }else log_line("voice-net: IMS block msg=%x tag=%x mask=%llx\n",msg,tag,mask);
 }
 if(!present && msg==0x37)log_line("voice-net: IMS block no valid detail\n");
}
/* Decide while 0x21 is still in the shared reply buffer. A malformed voice
 * TLV must not qualify as an absent one in the UT-only case. */
static bool ims_voice_unavailable(const uint8_t *p,size_t n){
 size_t bytes;const uint8_t *v=tlv(p,n,0x11,&bytes);
 if(v)return bytes==4 && le32(v)==0;
 uint64_t ut,rat;
 return exact(p,n,0x16,4,&ut) && ut==2 && exact(p,n,0x17,4,&rat) && rat==1;
}
/* Called by the bound IMSA worker only, after all consumers of 0x21.
 * At most two samples per endpoint, including timeouts and unsupported GETs. */
static void ims_block_poll(uint64_t address,uint32_t epoch){
 static uint32_t sampled_epoch;
 static unsigned attempts;
 static uint64_t next;
 if(!ims_observer_current(address,epoch) || LOAD(&ims_voice_service)==2)return;
 if(sampled_epoch!=epoch){sampled_epoch=epoch;attempts=0;next=0;}
 uint64_t now=now_ms();
 if(attempts>=2 || now<next)return;
 attempts++;next=now+30000;
 bool ok=request(IMSA,0x37,NULL,0,false);
 if(!ims_observer_current(address,epoch))return;
 if(ok)ims_block_fields(S->reply,S->reply_length);
 else log_line("voice-net: IMS block read error=%u\n",S->last_qmi_error);
}
static void ims_service_fields(const uint8_t *p,size_t n,unsigned message){
 for(unsigned tag=0x10;tag<=0x19;tag++){
  size_t bytes=0;const uint8_t *v=tlv(p,n,tag,&bytes);
  if(!v)continue;
  uint64_t value=0;
  if(bytes==1 || bytes==2 || bytes==4){
   for(unsigned i=0;i<bytes;i++)value|=(uint64_t)v[i]<<(8*i);
   log_line("voice-net: IMSA status msg=%x tag=%x bytes=%u value=%u\n",message,tag,(unsigned)bytes,(unsigned)value);
  }else log_line("voice-net: IMSA status msg=%x tag=%x bytes=%u\n",message,tag,(unsigned)bytes);
 }
}
/* SDM845 IMSA 1.36 P-Associated-URI: up to 30 type 1 aggregates.
 * Only inspect the u8 count and u8 length prefixes. Skip all identity bytes. */
static bool ims_associated_uris_nonempty(const uint8_t *p,size_t n,unsigned tag,bool *present){
 size_t len;const uint8_t *v=tlv(p,n,tag,&len);
 *present=v!=NULL;
 if(!v || !len || !v[0] || v[0]>30)return false;
 size_t at=1;
 for(unsigned i=0;i<v[0];i++){
  if(at>=len)return false;
  unsigned bytes=v[at++];
  if(!bytes || bytes>len-at)return false;
  at+=bytes;
 }
 return at==len;
}
static void ims_status_indication(const uint8_t *p,size_t n){
 unsigned msg=le16(p+3);
 if(msg==0x23){
  uint64_t state=0xffffffffu,error=0xffffffffu,technology=255,legacy=255;
  (void)exact(p,n,0x11,4,&state);bool has_error=exact(p,n,0x10,2,&error);(void)exact(p,n,0x13,4,&technology);
  (void)exact(p,n,1,1,&legacy);
  if(state<=3){
   __atomic_store_n(&ims_registration,(int)state,__ATOMIC_RELEASE);
   if(state!=2){
    __atomic_store_n(&ims_voice_service,-1,__ATOMIC_RELEASE);
    __atomic_store_n(&ims_pdp,-1,__ATOMIC_RELEASE);
   }
  }
  bool present,nonempty=ims_associated_uris_nonempty(p,n,0x14,&present);
  log_line("voice-net: IMS registration indication state=%u error=%u technology=%u legacy=%u error_present=%u p_assoc_present=%u p_assoc_valid_nonempty=%u\n",
           (unsigned)state,(unsigned)error,(unsigned)technology,(unsigned)legacy,(unsigned)has_error,
           (unsigned)present,(unsigned)nonempty);
 }else if(msg==0x24){
  ims_service_fields(p,n,msg);
  uint64_t voice=0xffffffffu;
  if(exact(p,n,0x11,4,&voice) && voice<=2)__atomic_store_n(&ims_voice_service,(int)voice,__ATOMIC_RELEASE);
 }else if(msg==0x26){
  uint64_t connected,error=0xffffffffu;
  if(!exact(p,n,1,1,&connected) || connected>1)return;
  __atomic_store_n(&ims_pdp,(int)connected,__ATOMIC_RELEASE);
  (void)exact(p,n,0x10,4,&error);
  log_line("voice-net: PDP indication connected=%u failure=%u\n",(unsigned)connected,(unsigned)error);
  if(!connected)ims_pdp_detail(p,n,0x11);
 }else if(msg==0x27){
  uint64_t status,error=0;
  if(!exact(p,n,1,4,&status) || status>1)return;
  bool present=exact(p,n,0x10,2,&error);
  log_line("voice-net: IMS ACS failure=%u error_present=%u error=%u\n",
           (unsigned)status,(unsigned)present,(unsigned)error);
 }else if(msg==0x29){
  uint64_t pco;
  if(exact(p,n,1,1,&pco))log_line("voice-net: IMS LTE attach PCO=%u\n",(unsigned)pco);
 }else if(msg==0x38){
  ims_block_fields(p,n);
 }else if(msg==0x2b){
  uint64_t type,status,error=0xffff;
  if(!exact(p,n,1,4,&type) || !exact(p,n,2,1,&status))return;
  (void)exact(p,n,0x11,2,&error);
  log_line("voice-net: subscription type=%u status=%u error=%u\n",(unsigned)type,(unsigned)status,(unsigned)error);
 }else if(msg==0x2c){
  uint64_t status;
  if(exact(p,n,1,4,&status))log_line("voice-net: network provisioning status=%u\n",(unsigned)status);
 }
}
static uint64_t ims_subscribed;
static uint32_t ims_subscribed_epoch;
static bool ims_subscribed_current(void){
 return ims_observer_current(ims_subscribed,ims_subscribed_epoch);
}
static void ims_subscribe(void){
 uint32_t epoch=LOAD(&ims_status_epoch);
 uint64_t address=LOAD(&S->address[IMSA]);
 if(!ims_observer_current(address,epoch) || ims_subscribed_current())return;
 const uint8_t enable[]={0x10,1,0,1,0x11,1,0,1,0x13,1,0,1,0x16,1,0,1,0x17,1,0,1,
                         0x1b,1,0,1,0x14,1,0,1,0x15,1,0,1};
 bool accepted=request(IMSA,0x22,enable,sizeof(enable),false);
 if(!ims_observer_current(address,epoch))return;
 bool extras=accepted;
 /* Fall back to the original notifications only on explicit rejection.
  * PCO is indication-only here. Its GET requires an already connected PDP. */
 if(!accepted && S->last_qmi_error!=0xffffffffu)
  accepted=request(IMSA,0x22,enable,sizeof(enable)-8,false);
 if(!ims_observer_current(address,epoch))return;
 bool block=accepted;
 if(!accepted && S->last_qmi_error!=0xffffffffu)
  accepted=request(IMSA,0x22,enable,sizeof(enable)-12,false);
 if(!ims_observer_current(address,epoch))return;
 if(accepted){ims_subscribed=address;ims_subscribed_epoch=epoch;}
 log_line("voice-net: IMS registration and service notifications accepted=%u block=%u acs_pco=%u\n",
          (unsigned)accepted,(unsigned)block,(unsigned)extras);
}
/* The same primary client observes first attach and later status samples.
 * No registration, policy or data request is issued from this helper. */
static bool ims_observer_bind(uint64_t address,uint32_t epoch){
 static uint64_t bound_address;
 static uint32_t bound_epoch;
 if(!ims_observer_current(address,epoch))return false;
 if(address!=bound_address || epoch!=bound_epoch){
  const uint8_t binding[]={0x10,4,0,0,0,0,0};
  if(!request(IMSA,0x33,binding,sizeof(binding),false) || !ims_observer_current(address,epoch))return false;
  bound_address=address;bound_epoch=epoch;
  log_line("voice-net: IMSA client binding=0 accepted\n");
 }
 ims_subscribe();
 return ims_observer_current(address,epoch);
}
/* The worker samples once per registered client and primary application.
 * A peer can disappear and return at the same address during a GET. */
struct ims_observation {
 uint64_t imsa,imss;
 uint32_t status_epoch,config_epoch,home_epoch,card_epoch,sim_ready;
 uint16_t primary_gw;
};
static struct ims_observation ims_observation_begin(void){
 return (struct ims_observation){
  LOAD(&S->address[IMSA]),LOAD(&S->address[IMSCFG]),
  LOAD(&ims_status_epoch),LOAD(&ims_config_epoch),LOAD(&ims_home_epoch),LOAD(&ims_card_epoch),
  LOAD(&S->sim_ready),LOAD(&S->sim.primary_gw)
 };
}
static bool ims_observation_current(const struct ims_observation *sample){
 return ims_observer_current(sample->imsa,sample->status_epoch) && LOAD(&ims_registration)==2 &&
        sample->imss==LOAD(&S->address[IMSCFG]) && sample->config_epoch==LOAD(&ims_config_epoch) &&
        sample->home_epoch==LOAD(&ims_home_epoch) && sample->card_epoch==LOAD(&ims_card_epoch) &&
        sample->sim_ready==LOAD(&S->sim_ready) &&
        sample->primary_gw==LOAD(&S->sim.primary_gw);
}
/* Distinguish an unavailable/stale reply from a current QMI error. */
static bool ims_observation_get(const struct ims_observation *sample,unsigned svc,unsigned msg,bool *ok){
 uint64_t peer=LOAD(&S->address[svc]);
 if(!peer || !ims_observation_current(sample))return false;
 *ok=request(svc,msg,NULL,0,false);
 return peer==LOAD(&S->address[svc]) && ims_observation_current(sample);
}
/* IMSS 0x9a reports active subscriptions independently of DMS capability
 * and the client binding. Missing or invalid booleans stay unknown (255). */
static void ims_active_subscription_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x9a,&ok))return;
 if(!ok){
  log_line("voice-net: IMS active subscription read error=%u\n",S->last_qmi_error);return;
 }
 unsigned active[3]={255,255,255};
 for(unsigned i=0;i<3;i++){
  uint64_t value;
  if(exact(S->reply,S->reply_length,0x11+i,1,&value) && value<=1)active[i]=(unsigned)value;
 }
 log_line("voice-net: IMS active subscription primary=%u secondary=%u tertiary=%u\n",
          active[0],active[1],active[2]);
}
/* NAS 0x73, type 150 on SDM845. The wire format packs the one-byte RAT
 * immediately before the 64-bit call mask, without C struct padding. */
static void ims_nas_preference_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,NAS,0x73,&ok))return;
 if(!ok){
  log_line("voice-net: NAS IMS preference read error=%u\n",S->last_qmi_error);return;
 }
 size_t len;const uint8_t *v=tlv(S->reply,S->reply_length,0x10,&len);
 if(!v || len!=9){
  log_line("voice-net: NAS IMS preference present=%u valid=0\n",(unsigned)(v!=NULL));return;
 }
 uint64_t mask=le32(v+1)|((uint64_t)le32(v+5)<<32);
 log_line("voice-net: NAS IMS preference rat=%u mask=%llx voice=%u sms=%u\n",
          (unsigned)v[0],(unsigned long long)mask,(unsigned)(mask&1),(unsigned)((mask>>1)&1));
}
/* IMSS 0x70: optional P-CSCF string (max 255 bytes) and little-endian
 * uint16_t port. Neither the address nor the port belongs in the log. */
static void ims_registration_manager_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x70,&ok))return;
 if(!ok){
  log_line("voice-net: IMS registration-manager read error=%u\n",S->last_qmi_error);return;
 }
 size_t len;const uint8_t *v=tlv(S->reply,S->reply_length,0x14,&len);
 unsigned server=v && len<=255?(unsigned)(len && v[0]):255;
 uint64_t port;
 unsigned configured=exact(S->reply,S->reply_length,0x15,2,&port)?(unsigned)(port!=0):255;
 log_line("voice-net: IMS registration-manager pcscf_server_set=%u pcscf_port_set=%u\n",server,configured);
}
/* IMSS 0x8d: an absent allowed RAT mask leaves the operator policy in
 * effect. Only consume 0x11, never the adjacent phone context URI. */
static void ims_common_config_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x8d,&ok))return;
 if(!ok){
  log_line("voice-net: IMS common read error=%u\n",S->last_qmi_error);return;
 }
 uint64_t mask;
 if(!exact(S->reply,S->reply_length,0x11,8,&mask)){
  size_t len;bool present=tlv(S->reply,S->reply_length,0x11,&len)!=NULL;
  log_line("voice-net: IMS common allowed_rat_mask present=%u valid=0\n",(unsigned)present);return;
 }
 log_line("voice-net: IMS common allowed_rat_mask=%llx lte=%u epc=%u\n",
          (unsigned long long)mask,(unsigned)((mask&0x400)!=0),(unsigned)((mask&0x1000)!=0));
}
static unsigned ims_subscription_value(unsigned tag,unsigned width,unsigned max){
 uint64_t v;
 return exact(S->reply,S->reply_length,tag,width,&v) && v<=max?(unsigned)v:255;
}
/* IMSS 0x26 TLV 0x13 is the legacy registration test-mode flag.
 * It is independent of the 0x84 conformance flag. Do not read the adjacent
 * CSCF address or change IMSA state based on a configuration value. */
static void ims_registration_test_mode_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x26,&ok))return;
 if(!ok){
  log_line("voice-net: IMS registration test-mode read error=%u\n",S->last_qmi_error);return;
 }
 log_line("voice-net: IMS registration ims_test_mode=%u\n",ims_subscription_value(0x13,1,1));
}
/* SDM845 IMSS 1.80 voice 0x78 and test 0x84. The audio feature tag is
 * a length-delimited string, not a C string or proof of voice entitlement.
 * Never log its contents, the conference URI or emergency test fields. */
static void ims_voice_config_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x78,&ok))return;
 if(!ok)log_line("voice-net: IMS voice config read error=%u\n",S->last_qmi_error);
 else{
  size_t len;const uint8_t *v=tlv(S->reply,S->reply_length,0x11,&len);
  bool valid=v && len<=127;
  for(size_t i=0;valid && i<len;i++)if(v[i]<0x20 || v[i]>0x7e)valid=false;
  unsigned mmtel=valid?0:255;
  if(valid)for(size_t i=0;i+5<=len;i++){
   if((v[i]|32)=='m' && (v[i+1]|32)=='m' && (v[i+2]|32)=='t' &&
      (v[i+3]|32)=='e' && (v[i+4]|32)=='l'){mmtel=1;break;}
  }
  log_line("voice-net: IMS voice config audio_tag_present=%u audio_tag_nonempty=%u mmtel=%u silent_redial=%u\n",
           (unsigned)(v!=NULL),valid?(unsigned)(len!=0):255,mmtel,ims_subscription_value(0x15,1,1));
 }
 if(!ims_observation_get(sample,IMSCFG,0x84,&ok))return;
 if(!ok)log_line("voice-net: IMS test config read error=%u\n",S->last_qmi_error);
 else log_line("voice-net: IMS test config conformance_test_enabled=%u\n",ims_subscription_value(0x12,1,1));
}
/* UIM 0x63 maps a zero-based logical slot index to a one-based physical
 * slot. The high byte of primary_gw is that index, not a subscription ID. */
static void ims_uim_slot_mapping(void){
 size_t len;const uint8_t *v=tlv(S->reply,S->reply_length,0x10,&len);
 bool valid=v && len && v[0]>=1 && v[0]<=5 && len==1u+4u*v[0];
 unsigned seen=0,logical=255,physical=255;
 if(valid)for(unsigned i=0;i<v[0];i++){
  unsigned slot=le32(v+1+4*i);
  if(!slot || slot>5 || (seen&(1u<<slot))){valid=false;break;}
  seen|=1u<<slot;
 }
 unsigned index=S->sim.primary_gw>>8;
 if(valid && S->sim_ready && index<v[0]){
  logical=index+1;physical=le32(v+1+4*index);
 }
 log_line("voice-net: UIM slot mapping count=%u primary_gw_logical=%u physical=%u\n",
          valid?(unsigned)v[0]:255,logical,physical);
}
/* Keep raw subscription conventions explicit: DMS primary is 1, NAS
 * primary is 0. These four GETs share the existing one-shot sample. */
static void ims_subscription_snapshot(const struct ims_observation *sample){
 static const struct {unsigned service,command;} reads[]={
  {DMS,0x55},{NAS,0x7c},{NAS,0x5c},{UIM,0x63}
 };
 for(unsigned i=0;i<sizeof(reads)/sizeof(reads[0]);i++){
  unsigned svc=reads[i].service,msg=reads[i].command;
  if(!LOAD(&S->address[svc]))continue;
  bool ok;
  if(!ims_observation_get(sample,svc,msg,&ok))return;
  if(!ok){
   log_line("voice-net: subscription GET msg=%x error=%u\n",msg,S->last_qmi_error);continue;
  }
  if(msg==0x55){
   unsigned binding=ims_subscription_value(0x10,4,3);
   log_line("voice-net: DMS bound subscription=%u\n",binding?binding:255);
  }else if(msg==0x7c){
   unsigned flags[3],systems[3];
   for(unsigned j=0;j<3;j++){
    flags[j]=ims_subscription_value(0x10+j,1,1);
    uint64_t id;
    systems[j]=exact(S->reply,S->reply_length,0x13+j,4,&id)?(unsigned)(id!=0):255;
   }
   log_line("voice-net: NAS subscription priority=%u active=%u default_data=%u voice_id_set=%u lte_voice_id_set=%u wlan_voice_id_set=%u\n",
            flags[0],flags[1],flags[2],systems[0],systems[1],systems[2]);
  }else if(msg==0x5c){
   unsigned mode=ims_subscription_value(0x10,1,7),subs[4];
   for(unsigned j=0;j<4;j++)subs[j]=ims_subscription_value(0x11+j,1,2);
   log_line("voice-net: NAS standby mode=%u priority=%u single_active=%u default_data=%u default_voice=%u active_mask=%u\n",
            !mode || mode==3?255:mode,subs[0],subs[1],subs[2],subs[3],ims_subscription_value(0x15,8,7));
  }else ims_uim_slot_mapping();
 }
}
/* The dedicated PDP can be requested before registration. Read its actual
 * state on the bound client independently of any registration indication. */
static int ims_pdp_read(uint64_t address,uint32_t epoch){
 int pdp=-1;
 if(!ims_observer_current(address,epoch))return pdp;
 if(request(IMSA,0x28,NULL,0,false)){
  if(!ims_observer_current(address,epoch))return pdp;
  uint64_t connected=255,error=0xffffffffu;
  (void)exact(S->reply,S->reply_length,0x10,1,&connected);
  (void)exact(S->reply,S->reply_length,0x11,4,&error);
  if(connected<=1)pdp=(int)connected;
  log_line("voice-net: IMS PDP connected=%u failure=%u\n",(unsigned)connected,(unsigned)error);
  if(!connected)ims_pdp_detail(S->reply,S->reply_length,0x12);
 }
 return pdp;
}
/* IMSS Get Media Config (0x34) uses a one-byte audio offload enum.
 * This is independent of IMSA Get Binding (also 0x34). */
static void ims_media_read(const struct ims_observation *sample){
 bool ok;
 if(!ims_observation_get(sample,IMSCFG,0x34,&ok))return;
 uint64_t offload=255;
 bool valid=ok && exact(S->reply,S->reply_length,0x28,1,&offload) && offload>=1 && offload<=3;
 log_line("voice-net: IMS media audio_offload=%u valid=%u error=%u\n",
          valid?(unsigned)offload:255u,(unsigned)valid,S->last_qmi_error);
}
static int ims_voice_prerequisites(void){
 static struct ims_observation observed;
 struct ims_observation sample=ims_observation_begin();
 if(!ims_observation_current(&sample))return -1;
 int pdp=ims_pdp_read(sample.imsa,sample.status_epoch);
 if(!ims_observation_current(&sample))return -1;
 if(!sample.imss || !sample.sim_ready || sample.primary_gw==0xffff)return pdp;
 if(ims_observation_current(&observed))return pdp;
 /* Count failures and timeouts too, so unsupported GETs cannot loop. */
 observed=sample;
 ims_active_subscription_read(&sample);
 ims_nas_preference_read(&sample);
 ims_registration_manager_read(&sample);
 ims_registration_test_mode_read(&sample);
 ims_common_config_read(&sample);
 ims_media_read(&sample);
 ims_voice_config_read(&sample);
 bool ok;
 if(ims_observation_get(&sample,IMSA,0x34,&ok) && ok){
  uint64_t subscription=255;(void)exact(S->reply,S->reply_length,0x10,4,&subscription);
  log_line("voice-net: IMSA actual subscription=%u\n",(unsigned)subscription);
 }
 if(ims_observation_get(&sample,IMSCFG,0x90,&ok) && ok){
  const unsigned tags[]={0x11,0x12,0x13,0x15,0x16,0x17,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f,0x20,0x21,0x22,0x23,0x24};
  for(unsigned i=0;i<sizeof(tags)/sizeof(tags[0]);i++){
   size_t bytes;const uint8_t *v=tlv(S->reply,S->reply_length,tags[i],&bytes);
   if(!v || (bytes!=1 && bytes!=4))continue;
   unsigned value=v[0];if(bytes==4)value=le32(v);
   log_line("voice-net: IMS policy flag tag=%x bytes=%u value=%u\n",tags[i],(unsigned)bytes,value);
  }
 }
 ims_subscription_snapshot(&sample);
 return ims_observation_current(&sample)?pdp:-1;
}
