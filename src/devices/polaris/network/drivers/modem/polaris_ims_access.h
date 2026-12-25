/* SPDX-License-Identifier: MIT */
/* Match DSD's IMS mapping to the modem's own IMS policy and WDS profile.
 * Do not log APN names, subscriber information, addresses or URIs. */
#define POLARIS_IMS_DISCOVER_ONLY 1
#include "polaris_ims_profile.h"
static bool ims_access_ready(void){
 return S->registered && S->sim_ready && S->mode==0 && S->ipa_complete_sent &&
        !S->ipa_path.failure && !LOAD(&bb_cellular_airplane);
}
static bool ims_apn_matches(const uint8_t *v,size_t n){
 return v && n==3 && (v[0]|32)=='i' && (v[1]|32)=='m' && (v[2]|32)=='s';
}
/* IMSS GET 0x48, TLV 0x1b. The extended record moves the mask to the
 * end and widens it to 64 bits. Keep the RAT and APN selector opaque. */
static void ims_extended_routes(const uint8_t *v,size_t n){
 if(!v || n!=130){
  log_line("voice-net: IMS extended routes present=%u valid=0\n",(unsigned)(v!=NULL));return;
 }
 unsigned voice=0;
 for(unsigned i=0;i<10;i++,v+=13){
  uint64_t services=le32(v+5)|((uint64_t)le32(v+9)<<32);
  if(services&1)voice|=1u<<i;
  if(le16(v) || services)log_line("voice-net: extended route=%u rat=%x selector=%x ip=%x services=%llx\n",
   i,(unsigned)le16(v),(unsigned)v[2],(unsigned)v[4],(unsigned long long)services);
 }
 log_line("voice-net: IMS extended routes present=1 valid=1 voice_rows=%x\n",voice);
}
static bool ims_policy_has_voice_apn(void){
 if(!request(IMSCFG,0x48,NULL,0,false)){
  log_line("voice-net: policy manager read error=%u\n",S->last_qmi_error);return false;
 }
 uint64_t mask=0;bool present=exact(S->reply,S->reply_length,0x19,8,&mask);
 size_t n=0;const uint8_t *v=tlv(S->reply,S->reply_length,0x1b,&n);
 ims_extended_routes(v,n);
 v=tlv(S->reply,S->reply_length,0x11,&n);
 log_line("voice-net: policy manager service_mask_present=%u mask=%llx route_bytes=%u\n",present,mask,(unsigned)n);
 if(!present || !(mask&1) || !v || n!=70)return false;
 bool voice_route=false;
 for(unsigned i=0;i<10;i++,v+=7){
  if((le16(v)&0x10) && (le16(v+3)&1))voice_route=true;
  if(le16(v) || le16(v+3))log_line("voice-net: route=%u rat=%x apn_index=%x services=%x ip=%x\n",
      i,(unsigned)le16(v),(unsigned)v[2],(unsigned)le16(v+3),(unsigned)v[6]);
 }
 v=tlv(S->reply,S->reply_length,0x1a,&n);
 if(v){
  size_t at=0;unsigned matches=0;
  for(unsigned i=0;i<6;i++){
   if(at>=n)return false;
   unsigned len=v[at++];if(len>49 || len>n-at)return false;
   if(ims_apn_matches(v+at,len))matches|=1u<<i;
   at+=len;
  }
  if(at!=n)return false;
  log_line("voice-net: policy manager IMS APN indices=%x\n",matches);
  return voice_route && matches!=0;
 }
 return false;
}
static int ims_dsd_apn(void){
 const uint8_t type_ims[]={1,4,0,1,0,0,0};
 if(!request(DSD,0x33,type_ims,sizeof(type_ims),false)){
  log_line("voice-net: DSD IMS APN read error=%u\n",S->last_qmi_error);
  /* QMI_ERR_INFORMATION_UNAVAILABLE. No other error permits an update. */
  return S->last_qmi_error==74?0:-1;
 }
 size_t n=0;const uint8_t *v=tlv(S->reply,S->reply_length,0x10,&n);
 bool matches=ims_apn_matches(v,n);
 log_line("voice-net: DSD IMS APN present=%u bytes=%u matches=%u\n",v!=NULL,(unsigned)n,matches);
 return matches?1:-1;
}
struct ims_access_clients {uint64_t dsd,wds,epoch;uint32_t home,config,card;bool searching;};
static struct ims_access_clients ims_mapped;
static struct ims_access_clients ims_access_snapshot(bool searching){
 return (struct ims_access_clients){LOAD(&S->address[DSD]),LOAD(&S->address[WDS]),
     LOAD(&S->transport_epoch),LOAD(&ims_home_epoch),LOAD(&ims_config_epoch),LOAD(&ims_card_epoch),searching};
}
static bool ims_access_current(const struct ims_access_clients *clients){
 if(clients->dsd!=LOAD(&S->address[DSD]) || clients->wds!=LOAD(&S->address[WDS]) ||
    clients->epoch!=LOAD(&S->transport_epoch) || clients->home!=LOAD(&ims_home_epoch) ||
    clients->config!=LOAD(&ims_config_epoch) || clients->card!=LOAD(&ims_card_epoch))return false;
 if(clients->searching){
  if(!ims_search_access_ready())return false;
 }else if(!ims_access_ready() || !carrier_voice_profile_ready())return false;
 /* The QMI worker owns WDS. The separate IMSDCM receiver can queue an
  * activation while a GET is in flight. Never wait on QMI with its lock. */
 lck_mtx_lock(&ims_data_lock);
 bool idle=!ims_data.pending && !ims_data.accepting && !ims_data.closing &&
           !ims_data.handle && !ims_data.uncertain && !ims_data.notified;
 lck_mtx_unlock(&ims_data_lock);
 return idle;
}
static bool ims_mapping_current(void){
 return !ims_mapped.searching && ims_mapped.dsd && ims_mapped.wds && ims_access_current(&ims_mapped);
}
/* Some carrier profiles expose an "ims" APN without the IM CN or P-CSCF
 * flags. The modem then cannot request P-CSCF or start the IMS PDN. Repair
 * only the already-selected exact ims profile after the home profile and
 * mapping are verified. This is also allowed during search so the flags are
 * active before the first attach; verify every write with a fresh read. */
static void ims_profile_repair(const struct ims_access_clients *clients,unsigned index,unsigned flags){
 static bool attempted;static uint64_t attempted_epoch;
 if((flags&3)==3 || (attempted && attempted_epoch==clients->epoch))return;
 if(!carrier_voice_profile_ready() || !ims_access_current(clients) || !voice_idle_now())return;
 attempted=true;attempted_epoch=clients->epoch;
 const uint8_t selector[]={1,2,0,0,(uint8_t)index};
 uint8_t body[16];size_t n=sizeof(selector);copy_bytes(body,selector,n);
 if(!(flags&1)){const uint8_t pco[]={0x1f,1,0,1};copy_bytes(body+n,pco,sizeof(pco));n+=sizeof(pco);}
 if(!(flags&2)){const uint8_t imcn[]={0x22,1,0,1};copy_bytes(body+n,imcn,sizeof(imcn));n+=sizeof(imcn);}
 bool accepted=request(WDS,0x28,body,n,false);
 bool verified=false;
 if(accepted && ims_access_current(clients) &&
    request(WDS,0x2b,selector,sizeof(selector),false)){
  size_t apn_bytes=0;const uint8_t *apn=tlv(S->reply,S->reply_length,0x14,&apn_bytes);
  uint64_t pco=255,imcn=255;
  (void)exact(S->reply,S->reply_length,0x1f,1,&pco);
  (void)exact(S->reply,S->reply_length,0x22,1,&imcn);
  verified=ims_apn_matches(apn,apn_bytes) && pco==1 && imcn==1;
 }
 log_line("voice-net: WDS IMS profile repair index=%u set_pco=%u set_imcn=%u accepted=%u verified=%u error=%u\n",
          index,!(flags&1u),!(flags&2u),(unsigned)accepted,(unsigned)verified,
          accepted?0u:S->last_qmi_error);
}
static bool ims_profile_scan_current(const void *context){
 return ims_access_current((const struct ims_access_clients *)context);
}
/* SDM845 DMS 0x20. The two counted arrays have different field orders.
 * 0x16 is indexed by modem stack. 0x1c identifies the subscription explicitly. */
static void ims_device_capabilities(void){
 size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,1,&n);
 unsigned data=255,voice_data=0xffffffffu,primary=255;
 if(v && n>=11 && v[10]<=20 && n==11u+v[10])data=v[8];
 v=tlv(S->reply,S->reply_length,0x16,&n);
 if(v && n && v[0] && v[0]<=6 && n==1u+5u*v[0])voice_data=le32(v+1);
 v=tlv(S->reply,S->reply_length,0x1c,&n);
 if(v && n && v[0]<=6 && n==1u+5u*v[0]){
  for(unsigned i=0;i<v[0];i++){
   const uint8_t *entry=v+1+5*i;
   if(le32(entry)!=1)continue;
   if(primary!=255 || entry[4]>1){primary=255;break;}
   primary=entry[4];
  }
 }
 uint64_t maximum=255;
 (void)exact(S->reply,S->reply_length,0x1d,1,&maximum);
 log_line("voice-net: DMS capability data_service=%u voice_data_stack0=%u ims_primary=%u max_ims=%u\n",
          data,voice_data,primary,(unsigned)maximum);
}
/* DSD 0x24/0x26 system records contain network, RAT and a 64-bit SO mask.
 * These diagnostics must never select an APN or change transport policy. */
static const char *ims_dsd_apn_kind(const uint8_t *v,unsigned len){
 if(!len)return "empty";
 if(len==1 && v[0]=='*')return "star";
 return ims_apn_matches(v,len)?"ims":"other";
}
struct ims_dsd_system {unsigned network,rat,limited;uint64_t so;};
static struct ims_dsd_system ims_dsd_system_read(const uint8_t *v){
 struct ims_dsd_system s={.network=le32(v),.rat=le32(v+4),
                          .so=le32(v+8)|((uint64_t)le32(v+12)<<32)};
 s.limited=s.network==0 && s.rat==3 && (s.so&0x800u);
 return s;
}
static void ims_dsd_system_list(const char *kind,const uint8_t *v,unsigned count){
 if(!count){log_line("voice-net: DSD available scope=%s count=0\n",kind);return;}
 struct ims_dsd_system first=ims_dsd_system_read(v);
 log_line("voice-net: DSD available scope=%s count=%u first_network=%u rat=%u so=%llx limited=%u\n",
          kind,count,first.network,first.rat,(unsigned long long)first.so,first.limited);
}
static void ims_dsd_system_pair(const char *kind,const uint8_t *v){
 struct ims_dsd_system a=ims_dsd_system_read(v),b=ims_dsd_system_read(v+16);
 log_line("voice-net: DSD preferred scope=%s current_rat=%u so=%llx limited=%u recommended_rat=%u so=%llx limited=%u\n",
          kind,a.rat,(unsigned long long)a.so,a.limited,b.rat,(unsigned long long)b.so,b.limited);
}
static void ims_dsd_global(const uint8_t *p,size_t n){
 size_t len;const uint8_t *v=tlv(p,n,0x10,&len);
 if(v){
  if(len && v[0]<=15 && len==1u+16u*v[0])ims_dsd_system_list("global",v+1,v[0]);
  else log_line("voice-net: DSD global available invalid\n");
 }
 v=tlv(p,n,0x12,&len);
 if(v){
  if(len==32)ims_dsd_system_pair("global",v);
  else log_line("voice-net: DSD global preference invalid\n");
 }
}
/* DSD system status contains APN strings. Compare in place, consume the
 * entire bounded sequence, and report only network types for IMS. */
static bool ims_available_systems(const uint8_t *v,size_t n){
 if(!v || !n || v[0]>15)return false;
 unsigned count=0,network=0xffffffffu,rat=0xffffffffu;
 bool found=false,lte=false;
 size_t at=1;
 for(unsigned i=0;i<v[0];i++){
  if(at>=n)return false;
  unsigned len=v[at++];if(len>100 || len>=n-at)return false;
  bool ims=ims_apn_matches(v+at,len);at+=len;
  unsigned systems=v[at++];
  if(systems>15 || (size_t)systems*16>n-at)return false;
  if(ims){
   if(found)return false;
   found=true;count=systems;
   for(unsigned j=0;j<systems;j++){
    const uint8_t *s=v+at+j*16;
    if(!j){network=le32(s);rat=le32(s+4);}
    if(le32(s)==0 && le32(s+4)==3)lte=true;
   }
  }
  at+=systems*16;
 }
 if(at!=n)return false;
 /* Only a fully parsed singleton has an unambiguous diagnostic scope.
  * The empty or wildcard APN is not evidence of a dedicated IMS route. */
 if(v[0]==1)ims_dsd_system_list(ims_dsd_apn_kind(v+2,v[1]),v+3+v[1],v[2+v[1]]);
 log_line("voice-net: DSD IMS systems present=%u count=%u first_network=%u first_rat=%u lte=%u apns=%u\n",
          (unsigned)found,count,network,rat,(unsigned)lte,(unsigned)v[0]);
 return true;
}
/* DSD 0x24 and 0x26 carry separate per-APN availability and preference
 * lists. An entry on either list alone does not mean the PDN is up. */
static bool ims_preferred_systems(const uint8_t *v,size_t n){
 if(!v || !n || v[0]>15)return false;
 size_t at=1;bool found=false;
 unsigned current=0xffffffffu,recommended=0xffffffffu;
 for(unsigned i=0;i<v[0];i++){
  if(at>=n)return false;
  unsigned len=v[at++];
  if(len>100 || len+32u>n-at)return false;
  if(ims_apn_matches(v+at,len)){
   if(found)return false;
   found=true;current=le32(v+at+len+4);recommended=le32(v+at+len+20);
  }
  at+=len+32u;
 }
 if(at!=n)return false;
 if(v[0]==1)ims_dsd_system_pair(ims_dsd_apn_kind(v+2,v[1]),v+2+v[1]);
 log_line("voice-net: DSD IMS preference present=%u current_rat=%u recommended_rat=%u apns=%u\n",
          (unsigned)found,current,recommended,(unsigned)v[0]);
 return true;
}
/* DSD 1.55 GET 0x24 and IND 0x26 use the same APN records at 0x11 and
 * 0x13. Only the GET has the result TLV, already checked by request(). */
static bool ims_systems_fields(const uint8_t *p,size_t n){
 ims_dsd_global(p,n);
 size_t len;const uint8_t *v=tlv(p,n,0x11,&len);
 bool valid=true;
 if(!ims_available_systems(v,len)){
  log_line("voice-net: DSD IMS systems field_present=%u valid=0\n",(unsigned)(v!=NULL));
  if(v)valid=false;
 }
 v=tlv(p,n,0x13,&len);
 if(v && !ims_preferred_systems(v,len)){log_line("voice-net: DSD invalid preference list\n");valid=false;}
 return valid;
}
static void ims_dsd_indication(const uint8_t *p,size_t n){
 static unsigned reports;
 if(n<7 || p[0]!=4 || le16(p+3)!=0x26 || LOAD(&bb_cellular_airplane))return;
 if(__atomic_add_fetch(&reports,1,__ATOMIC_RELAXED)>16)return;
 log_line("voice-net: DSD system status indication\n");
 ims_systems_fields(p,n);
}
/* Optional field bitmaps in QMI common 0x1f start at TLV 0x10, not
 * zero. A missing or malformed list does not establish lack of support. */
static unsigned ims_supported_field(const uint8_t *p,size_t n,unsigned tag,unsigned field){
 size_t len;const uint8_t *v=tlv(p,n,tag,&len);
 if(!v || !len || v[0]>32 || len!=1u+v[0] || field<16 || field>255)return 255;
 unsigned bit=field-16;
 return bit/8<v[0]?(v[1+bit/8]>>(bit%8))&1u:0;
}
static bool ims_systems_read(const struct ims_access_clients *clients){
 if(!ims_access_current(clients))return false;
 bool ok=request(DSD,0x24,NULL,0,false);
 if(!ims_access_current(clients))return false;
 if(!ok){log_line("voice-net: DSD system status error=%u\n",S->last_qmi_error);return false;}
 return ims_systems_fields(S->reply,S->reply_length);
}
static bool ims_access_probe(const struct ims_access_clients *clients){
 static bool attempted;
 static uint64_t epoch;
 if(!ims_access_current(clients))return false;
 if(attempted && epoch==clients->epoch)return true;
 attempted=true;epoch=clients->epoch;
 /* MIUI handleRegisterForSystemStatusSync reads the snapshot first, then
  * sets just the last optional boolean (offsets 6/7, 1.55 TLV 0x13).
  * The older 1.36 IDL only documents the generic enable at 0x11.
  * Fall back only on a definitive option rejection, never on timeout. */
 bool snapshot=ims_systems_read(clients);
 if(!ims_access_current(clients))return false;
 if(snapshot){
  const uint8_t report[]={0x13,1,0,1},legacy[]={0x11,1,0,1};
  bool ok=request(DSD,0x25,report,sizeof(report),false);
  if(!ims_access_current(clients))return false;
  log_line("voice-net: DSD status subscription accepted=%u error=%u tag=13\n",ok,S->last_qmi_error);
  if(!ok && (S->last_qmi_error==48 || S->last_qmi_error==94)){
   ok=request(DSD,0x25,legacy,sizeof(legacy),false);
   if(!ims_access_current(clients))return false;
   log_line("voice-net: DSD status subscription accepted=%u error=%u tag=11\n",ok,S->last_qmi_error);
  }
 }
 const uint8_t fields[]={1,2,0,0x2b,0};
 bool ok=request(WDS,0x1f,fields,sizeof(fields),false);
 if(!ims_access_current(clients))return false;
 if(ok)log_line("voice-net: WDS profile fields type_mask=%u pcscf_pco=%u imcn=%u\n",
   ims_supported_field(S->reply,S->reply_length,0x11,0xdd),
   ims_supported_field(S->reply,S->reply_length,0x11,0x1f),
   ims_supported_field(S->reply,S->reply_length,0x11,0x22));
 else log_line("voice-net: WDS profile fields error=%u\n",S->last_qmi_error);
 return snapshot;
}
/* WDS Get PDN Throttle Info. Both counted lists put the APN after the
 * per-family flags and timers. Do not copy the names or clear any timer. */
static bool ims_throttle_list(const uint8_t *v,size_t n,unsigned families){
 if(!v || !n || v[0]>8 || (families!=2 && families!=3))return false;
 size_t at=1;unsigned v4=255,v6=255;bool found=false;
 for(unsigned i=0;i<v[0];i++){
  unsigned fixed=families*5;
  if(n-at<=fixed)return false;
  const uint8_t *entry=v+at;
  for(unsigned j=0;j<families;j++)if(entry[j]>1)return false;
  unsigned len=entry[fixed];at+=fixed+1;
  if(len>150 || len>n-at)return false;
  if(ims_apn_matches(v+at,len)){
   if(found)return false;
   found=true;v4=entry[0];v6=entry[1];
  }
  at+=len;
 }
 if(at!=n)return false;
 log_line("voice-net: WDS throttle families=%u entries=%u ims=%u v4=%u v6=%u\n",
          families,(unsigned)v[0],(unsigned)found,v4,v6);
 return true;
}
static void ims_throttle_read(const struct ims_access_clients *clients){
 const uint8_t tech[]={1,1,0,0};
 bool ok=request(WDS,0x6c,tech,sizeof(tech),false);
 if(!ims_access_current(clients))return;
 if(!ok){log_line("voice-net: WDS throttle read error=%u\n",S->last_qmi_error);return;}
 unsigned parsed=0;
 for(unsigned tag=0x10;tag<=0x11;tag++){
  size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,tag,&n);
  if(ims_throttle_list(v,n,tag==0x10?2:3))parsed++;
 }
 if(!parsed)log_line("voice-net: WDS throttle no valid list\n");
}
/* The initial DSD snapshot predates provisioning. Sample again after
 * policy readback, using only the verified mapping on the same clients. */
static void ims_systems_recheck(uint64_t elapsed,uint64_t verified_at){
 static unsigned attempts;
 static uint64_t previous;
 if(!verified_at || !ims_mapping_current())return;
 if(previous!=verified_at){previous=verified_at;attempts=0;}
 if(attempts>=2 || elapsed<(attempts?40000u:10000u))return;
 ++attempts;
 log_line("voice-net: DSD after IMS policy attempt=%u elapsed_ms=%u\n",attempts,(unsigned)elapsed);
 ims_systems_read(&ims_mapped);
 if(attempts==1 && ims_mapping_current())ims_throttle_read(&ims_mapped);
}
/* One diagnostic pass per boot, only after selecting the primary clients.
 * Never change DDS, APN policy or a live connection for these observations. */
static bool ims_access_observe(const struct ims_access_clients *clients){
 static bool attempted;
 if(!clients->dsd || !clients->wds || !ims_access_current(clients))return false;
 if(attempted)return true;
 attempted=true;
 uint64_t dms=LOAD(&S->address[DMS]);
 if(dms){
  bool ok=request(DMS,0x20,NULL,0,false);
  if(!ims_access_current(clients))return false;
  if(ok && dms==LOAD(&S->address[DMS]))ims_device_capabilities();
  else log_line("voice-net: DMS capability unavailable error=%u\n",S->last_qmi_error);
 }
 bool ok=request(DSD,0x4f,NULL,0,false);
 if(!ims_access_current(clients))return false;
 if(ok){
  uint64_t slot=0xffffffffu,duration=0xffffffffu;
  (void)exact(S->reply,S->reply_length,0x10,4,&slot);
  (void)exact(S->reply,S->reply_length,0x11,4,&duration);
  log_line("voice-net: DSD current DDS subscription=%u duration=%u\n",(unsigned)slot,(unsigned)duration);
 }else log_line("voice-net: DSD DDS read error=%u\n",S->last_qmi_error);
 bool snapshot=ims_systems_read(clients);
 if(!ims_access_current(clients))return false;
 /* WDS GET_CAPABILITIES returns a 64-bit mask for the requested bring-up
  * methods. Only the low three bits describe profile, APN name and type. */
 const uint8_t bringup[]={0x14,1,0,1};
 ok=request(WDS,0xa9,bringup,sizeof(bringup),false);
 if(!ims_access_current(clients))return false;
 uint64_t methods=0;
 bool known=ok && exact(S->reply,S->reply_length,0x14,8,&methods);
 log_line("voice-net: WDS bringup profile=%u name=%u type=%u error=%u\n",
          known?(unsigned)(methods&1):255u,known?(unsigned)((methods>>1)&1):255u,
          known?(unsigned)((methods>>2)&1):255u,ok?0u:S->last_qmi_error);
 uint64_t config=LOAD(&S->address[IMSCFG]);
 if(!config || !ims_access_current(clients))return false;
 ok=request(IMSCFG,0x41,NULL,0,false);
 if(!ims_access_current(clients) || config!=LOAD(&S->address[IMSCFG]))return false;
 if(ok){
  uint64_t mode=255;
  if(!exact(S->reply,S->reply_length,0x11,4,&mode) || mode>4)mode=255;
  size_t n;const uint8_t *name=tlv(S->reply,S->reply_length,0x12,&n);
  log_line("voice-net: IMS registration mode=%u profile_present=%u profile_is_ims=%u\n",
   (unsigned)mode,(unsigned)(name && n && n<=31),(unsigned)ims_apn_matches(name,n));
 }else log_line("voice-net: IMS registration mode unavailable error=%u\n",S->last_qmi_error);
 /* IMSS GET_XCAP_NEW_CONFIG. WWAN and WLAN have separate APNs. Do not
  * retain either name or infer the voice bearer from the XCAP setting. */
 ok=request(IMSCFG,0x73,NULL,0,false);
 if(!ims_access_current(clients) || config!=LOAD(&S->address[IMSCFG]))return false;
 unsigned match=255;
 if(ok){
  size_t n;const uint8_t *name=tlv(S->reply,S->reply_length,0x12,&n);
  if(name && n && n<=99){
   match=(unsigned)ims_apn_matches(name,n);
   for(size_t i=0;i<n;i++)if(name[i]<=0x20 || name[i]>=0x7f){match=255;break;}
  }
 }
 log_line("voice-net: XCAP WWAN apn_is_ims=%u error=%u\n",match,ok?0u:S->last_qmi_error);
 return snapshot;
}
/* Compare WDS 1.167 GET_PROFILE_LIST results by 3GPP index. The record
 * name is a profile label, not an APN. Skip it without retaining it. */
struct ims_profile_ids {uint64_t bits[4];unsigned count;};
static bool ims_profile_ids_read(struct ims_profile_ids *ids){
 size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,1,&n);
 if(!v || !n || v[0]>32)return false;
 *ids=(struct ims_profile_ids){.count=v[0]};
 size_t at=1;
 for(unsigned i=0;i<ids->count;i++){
  if(n-at<3 || v[at]!=0 || v[at+2]>50 || v[at+2]>n-at-3)return false;
  unsigned id=v[at+1];uint64_t bit=(uint64_t)1<<(id&63);
  if(ids->bits[id>>6]&bit)return false;
  ids->bits[id>>6]|=bit;at+=3+v[at+2];
 }
 return at==n;
}
static bool ims_profile_filters_live(const struct ims_access_clients *clients){
 return !clients->searching && !S->system_error && S->system_lte==2 &&
        voice_idle_now() && ims_access_current(clients);
}
static void ims_profile_filters(const struct ims_access_clients *clients,unsigned index){
 static bool attempted;
 if(attempted || index>255 || !ims_profile_filters_live(clients))return;
 attempted=true;
 const uint8_t all[]={0x10,1,0,0};
 const uint8_t name[]={0x10,1,0,0,0x11,4,0,1,0,0,0,0x12,3,0,'i','m','s'};
 const uint8_t type[]={0x10,1,0,0,0x11,4,0,2,0,0,0,0x13,8,0,2,0,0,0,0,0,0,0};
 const uint64_t bit=(uint64_t)1<<(index&63);
 struct ims_profile_ids base;
 bool ok=request(WDS,0x2a,all,sizeof(all),false);
 if(!ims_profile_filters_live(clients))return;
 bool valid=ok && ims_profile_ids_read(&base);
 unsigned selected=valid?(unsigned)!!(base.bits[index>>6]&bit):255u;
 log_line("voice-net: WDS profiles all count=%u selected=%u\n",valid?base.count:255u,selected);
 if(selected!=1)return;
 for(unsigned i=0;i<2;i++){
  if(!ims_profile_filters_live(clients))return;
  ok=request(WDS,0x2a,i?type:name,i?sizeof(type):sizeof(name),false);
  if(!ims_profile_filters_live(clients))return;
  struct ims_profile_ids result;
  valid=ok && ims_profile_ids_read(&result);
  if(valid)for(unsigned j=0;j<4;j++)if(result.bits[j]&~base.bits[j])valid=false;
  /* Identical sets, even if reordered, cannot demonstrate that a modem
   * honoured the filter. Membership describes the returned list only. */
  log_line("voice-net: WDS profiles %s count=%u selected=%u narrowed=%u\n",i?"type":"name",
           valid?result.count:255u,valid?(unsigned)!!(result.bits[index>>6]&bit):255u,
           valid?(unsigned)(result.count<base.count):255u);
 }
}
static void ims_access_update_mapping(const struct ims_access_clients *clients,bool allow_write){
 static bool attempted;
 static uint64_t attempted_epoch;
 int prior=ims_dsd_apn();
 if(prior<0 || (!allow_write && prior!=1) || !ims_access_current(clients) || !request(DSD,0x35,NULL,0,false))return;
 uint64_t data=255,roaming=255,rat=0xffffffffu,wifi=255;
 (void)exact(S->reply,S->reply_length,0x10,1,&data);
 (void)exact(S->reply,S->reply_length,0x11,1,&roaming);
 (void)exact(S->reply,S->reply_length,0x12,4,&rat);
 (void)exact(S->reply,S->reply_length,0x13,1,&wifi);
 log_line("voice-net: DSD data=%u roaming=%u rat_preference=%u wifi=%u\n",
          (unsigned)data,(unsigned)roaming,(unsigned)rat,(unsigned)wifi);
 if(data!=1 || roaming!=0 || !ims_access_current(clients) || !ims_policy_has_voice_apn())return;
 unsigned index,family,flags=0;
 if(!ims_existing_profile(&index,&family,&flags,ims_profile_scan_current,clients))return;
 log_line("voice-net: WDS IMS profile=%u family=%u flags=%u\n",index,family,flags);
 if(prior==1){
  if(ims_access_current(clients) && ims_dsd_apn()==1 && ims_access_current(clients)){
   ims_mapped=*clients;
   ims_profile_filters(clients,index);
   ims_profile_repair(clients,index,flags);
  }
  return;
 }
 /* Recheck after the profile queries. Never replace an existing APN, touch
  * default data/roaming, or start a PDN on behalf of the modem. */
 if(!allow_write || (attempted && attempted_epoch==clients->epoch) || !ims_access_current(clients) ||
    ims_dsd_apn()!=0 || !ims_access_current(clients) || !voice_idle_now())return;
 attempted=true;attempted_epoch=clients->epoch;
 const uint8_t mapping[]={1,8,0,1,0,0,0,3,'i','m','s'};
 bool accepted=request(DSD,0x32,mapping,sizeof(mapping),false);
 bool verified=accepted && ims_access_current(clients) && ims_dsd_apn()==1 && ims_access_current(clients);
 if(verified)ims_mapped=*clients;
 log_line("voice-net: DSD IMS mapping accepted=%u verified=%u\n",accepted,verified);
 if(verified)ims_profile_filters(clients,index);
}
/* DSD and WDS client-local subscription IDs are 32-bit. These are distinct
 * from the modem-wide default data subscription and IMS config's SIM IDs. */
static uint64_t ims_client_binding(unsigned svc){
 uint64_t binding=0xffffffffu;
 bool ok=request(svc,svc==DSD?0x28:0xb0,NULL,0,false);
 bool present=ok && exact(S->reply,S->reply_length,0x10,4,&binding);
 log_line("voice-net: %s binding present=%u value=%u error=%u\n",
     svc==DSD?"DSD":"WDS",present,(unsigned)binding,ok?0:S->last_qmi_error);
 return binding;
}
static bool ims_bind_primary(const struct ims_access_clients *clients,unsigned svc){
 static uint64_t epoch;
 static unsigned attempted;
 if(!ims_access_current(clients) || !voice_idle_now())return false;
 if(epoch!=clients->epoch){epoch=clients->epoch;attempted=0;}
 unsigned bit=svc==DSD?1u:2u;
 if(attempted&bit)return false;
 attempted|=bit;
 const uint8_t primary[]={1,4,0,1,0,0,0};
 bool accepted=request(svc,svc==DSD?0x27:0xaf,primary,sizeof(primary),false);
 bool verified=accepted && ims_access_current(clients) && ims_client_binding(svc)==1 &&
               ims_access_current(clients);
 log_line("voice-net: %s primary client bind accepted=%u verified=%u error=%u\n",
     svc==DSD?"DSD":"WDS",accepted,verified,accepted?0:S->last_qmi_error);
 return verified;
}
static bool ims_wds_disconnected(const struct ims_access_clients *clients,bool after_dsd){
 if(!ims_access_current(clients) || !voice_idle_now())return false;
 uint64_t status=0;
 bool idle=request(WDS,0x22,NULL,0,false) && exact(S->reply,S->reply_length,1,1,&status) && status==1;
 log_line("voice-net: WDS %s disconnected=%u status=%u error=%u\n",
     after_dsd?"after DSD bind":"before client bind",idle,(unsigned)status,S->last_qmi_error);
 return idle && ims_access_current(clients) && voice_idle_now();
}
static bool ims_select_primary(const struct ims_access_clients *clients,bool allow_bind){
 /* Inspect both before modifying either. Allow only the DSD 0 / WDS ANY
  * values observed on this modem, or PRIMARY. Preserve WDS DEFAULT too. */
 uint64_t dsd=ims_client_binding(DSD);
 if(!ims_access_current(clients))return false;
 uint64_t wds=ims_client_binding(WDS);
 if(!ims_access_current(clients) || (dsd!=0 && dsd!=1) ||
    (wds!=1 && wds!=255))return false;
 if(dsd==1 && wds==1)return true;
 if(!allow_bind || !ims_wds_disconnected(clients,false))return false;
 if(dsd!=1){
  if(!ims_bind_primary(clients,DSD))return false;
  if(wds!=1 && !ims_wds_disconnected(clients,true))return false;
 }
 /* The control client only needs a subscription. On Polaris an early
  * BIND_MUX_DATA_PORT fails before DPM OPEN and prevents PRIMARY setup.
  * The dedicated IMS client owns mux 2 after transport verification. */
 return wds==1 || ims_bind_primary(clients,WDS);
}
/* The carrier APN can be advertised during search, as on the stock radio
 * stack. Only bind our own clients and fill an absent mapping. Leave bearer
 * activation and IMS enablement to their own registered-state checks. */
static void ims_access_search(void){
 const struct ims_access_clients clients=ims_access_snapshot(true);
 if(!clients.dsd || !clients.wds || !ims_access_current(&clients))return;
 log_line("voice-net: DSD initial search mapping check\n");
 if(!ims_select_primary(&clients,true) || !ims_access_current(&clients))return;
 ims_access_probe(&clients);
 if(ims_access_current(&clients))ims_access_update_mapping(&clients,true);
 if(ims_access_current(&clients))ims_systems_read(&clients);
}
static void ims_access_sync(void){
 static unsigned passes;
 static uint64_t next_read;
 static struct ims_access_clients last;
 const struct ims_access_clients clients=ims_access_snapshot(false);
 if(!clients.dsd || !clients.wds || !ims_access_current(&clients) || !voice_idle_now())return;
 if(!passes || last.epoch!=clients.epoch || last.home!=clients.home ||
    last.config!=clients.config || last.card!=clients.card){
  passes=0;last=clients;
 }
 /* A lost readback may leave the binding or mapping in place. Allow two
  * spaced GET-only passes. Never repeat a bind, subscription or APN SET. */
 if(passes>=3 || (passes && now_ms()<next_read))return;
 bool recheck=passes!=0;
 ++passes;next_read=now_ms()+10000;
 bool snapshot=false;
 if(recheck)log_line("voice-net: IMS access read-only recheck=%u\n",passes-1);
 if(ims_select_primary(&clients,!recheck) && ims_access_current(&clients)){
  snapshot=recheck?ims_systems_read(&clients):ims_access_probe(&clients);
  if(!ims_access_current(&clients))return;
  ims_access_update_mapping(&clients,!recheck);
  if(!ims_access_observe(&clients))snapshot=false;
 }
 if(!ims_access_current(&clients))return;
 if(!request(WDS,0x85,NULL,0,false)){
  log_line("voice-net: WDS LTE attach read error=%u\n",S->last_qmi_error);return;
 }
 size_t n=0;const uint8_t *apn=tlv(S->reply,S->reply_length,0x10,&n);
 uint64_t ip=255,ota=255;
 (void)exact(S->reply,S->reply_length,0x11,1,&ip);
 (void)exact(S->reply,S->reply_length,0x12,1,&ota);
 log_line("voice-net: WDS LTE attach apn_present=%u ims=%u ip_support=%u ota=%u\n",
     apn && n,ims_apn_matches(apn,n),(unsigned)ip,(unsigned)ota);
 if(snapshot && ims_mapping_current())passes=3;
}
