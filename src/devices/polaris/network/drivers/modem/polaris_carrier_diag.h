/* SPDX-License-Identifier: MIT */
/* Home-PLMN and PDC inventory. Profile changes require an explicit build mode.
 * PDC variable-length arrays follow libqmi qmi-service-pdc.json. */
#include "polaris_carrier_policy.h"
static struct {
 unsigned count,next;bool requested;
 unsigned home_mcc,home_mnc;bool home_known,active_fresh;
 uint32_t operation,operation_token,operation_result;
 struct {uint8_t bytes,id[124];int verified;} profile[64];
} carrier_inventory;
static void carrier_indication(const uint8_t *p,size_t n){
 if(le16(p+3)==0x23 || le16(p+3)==0x27){
  uint64_t token=0,error=0;
  if(le16(p+3)==__atomic_load_n(&carrier_inventory.operation,__ATOMIC_ACQUIRE) &&
     exact(p,n,0x10,4,&token) && token==carrier_inventory.operation_token && exact(p,n,1,2,&error))
   __atomic_store_n(&carrier_inventory.operation_result,(uint32_t)error,__ATOMIC_RELEASE);
 }else if(le16(p+3)==0x24){
  uint64_t error=0;size_t bytes=0;
  const uint8_t *v=tlv(p,n,0x11,&bytes);
  if(!exact(p,n,1,2,&error) || error || !v || !bytes || v[0]>64)return;
  size_t at=1;
  /* Validate the entire list before publishing any IDs. */
  for(unsigned i=0;i<v[0];i++){
   if(bytes-at<5)return;
   unsigned len=v[at+4];
   if(le32(v+at)!=1 || !len || len>124 || (size_t)len>bytes-at-5)return;
   at+=5+len;
  }
  if(at!=bytes)return;
  at=1;
  for(unsigned i=0;i<v[0];i++){
   unsigned len=v[at+4];carrier_inventory.profile[i].bytes=(uint8_t)len;
   copy_bytes(carrier_inventory.profile[i].id,v+at+5,len);at+=5+len;
  }
  __atomic_store_n(&carrier_inventory.count,v[0],__ATOMIC_RELEASE);
  log_line("carrier: installed software profiles=%u\n",(unsigned)v[0]);
 }else if(le16(p+3)==0x28){
  uint64_t error=0,token=0,size=0,version=0;size_t bytes=0;
  const uint8_t *v=tlv(p,n,0x12,&bytes);
  if(!exact(p,n,1,2,&error) || error || !v || !bytes || (size_t)v[0]+1!=bytes || bytes>121)return;
  (void)exact(p,n,0x10,4,&token);(void)exact(p,n,0x11,4,&size);(void)exact(p,n,0x13,4,&version);
  char name[121];
  for(size_t i=1;i<bytes;i++)name[i-1]=v[i]>=32 && v[i]<127?v[i]:'?';
  name[bytes-1]=0;
  if(token>=0x9500 && token<0x9500+__atomic_load_n(&carrier_inventory.count,__ATOMIC_ACQUIRE)){
   unsigned i=(unsigned)token-0x9500;
   int k=carrier_profile_id(carrier_inventory.profile[i].id,carrier_inventory.profile[i].bytes);
   if(k>=0 && carrier_profiles[k].bytes==size && carrier_profiles[k].version==version &&
      !strcmp(carrier_profiles[k].name,name))
    __atomic_store_n(&carrier_inventory.profile[i].verified,k+1,__ATOMIC_RELEASE);
  }
  log_line("carrier: profile token=%x bytes=%u version=%x name=%s\n",(unsigned)token,(unsigned)size,(unsigned)version,name);
 }
}
static bool carrier_refresh_active(void){
 unsigned before=__atomic_load_n(&ims_active_profile_sequence,__ATOMIC_ACQUIRE);
 const uint8_t query[]={1,4,0,1,0,0,0,0x10,4,0,1,0x92,0,0};
 if(!request(PDC,0x22,query,sizeof(query),false))return false;
 for(unsigned ms=0;ms<1500 && before==__atomic_load_n(&ims_active_profile_sequence,__ATOMIC_ACQUIRE);ms+=100)sleep_ms(100);
 return before!=__atomic_load_n(&ims_active_profile_sequence,__ATOMIC_ACQUIRE);
}
static bool carrier_voice_profile_matches(unsigned mcc,unsigned mnc){
 if(!carrier_inventory.active_fresh)return false;
 unsigned bytes=__atomic_load_n(&ims_active_profile_bytes,__ATOMIC_ACQUIRE);
 int kind=carrier_profile_id(ims_active_profile,bytes);
 if(kind<0 || !carrier_profile_home((unsigned)kind,mcc,mnc))return false;
 unsigned count=__atomic_load_n(&carrier_inventory.count,__ATOMIC_ACQUIRE);
 for(unsigned i=0;i<count;i++)
  if(__atomic_load_n(&carrier_inventory.profile[i].verified,__ATOMIC_ACQUIRE)==kind+1)return true;
 return false;
}
static bool carrier_voice_profile_ready(void){
 return carrier_inventory.home_known &&
        carrier_voice_profile_matches(carrier_inventory.home_mcc,carrier_inventory.home_mnc);
}
static void carrier_home_read(void){
 if(!carrier_inventory.home_known && S->sim_ready && request(NAS,0x25,NULL,0,false)){
  size_t n;const uint8_t *v=tlv(S->reply,S->reply_length,1,&n);
  if(v && n>=4 && le16(v)<=999 && le16(v+2)<=999){
   carrier_inventory.home_mcc=le16(v);carrier_inventory.home_mnc=le16(v+2);carrier_inventory.home_known=true;
   log_line("carrier: home MCC=%u MNC=%u\n",(unsigned)le16(v),(unsigned)le16(v+2));
  }
 }
}
static void carrier_diagnostic(void){
 static bool backup_logged;
 carrier_home_read();
 carrier_inventory.active_fresh=carrier_refresh_active();
 unsigned len=__atomic_load_n(&ims_active_profile_bytes,__ATOMIC_ACQUIRE);
 if(len && len<=124 && !backup_logged){
  char hex[249];const char digits[]="0123456789abcdef";
  for(unsigned i=0;i<len;i++){hex[2*i]=digits[ims_active_profile[i]>>4];hex[2*i+1]=digits[ims_active_profile[i]&15];}
  hex[2*len]=0;backup_logged=true;
  log_line("carrier: original active software id hex=%s\n",hex);
 }
 if(!carrier_inventory.requested && LOAD(&S->address[PDC])){
  const uint8_t query[]={0x10,4,0,0,0x94,0,0,0x11,4,0,1,0,0,0};
  carrier_inventory.requested=request(PDC,0x24,query,sizeof(query),false);
 }
 unsigned count=__atomic_load_n(&carrier_inventory.count,__ATOMIC_ACQUIRE);
 /* Bound diagnostics to four profile queries per maintenance pass. */
 for(unsigned k=0;k<4 && carrier_inventory.next<count;k++){
  unsigned i=carrier_inventory.next++,bytes=carrier_inventory.profile[i].bytes;
  uint8_t query[140]={1,0,0,1,0,0,0};put16(query+1,bytes+5);query[7]=(uint8_t)bytes;
  copy_bytes(query+8,carrier_inventory.profile[i].id,bytes);
  unsigned at=bytes+8;query[at]=0x10;put16(query+at+1,4);
  uint32_t token=0x9500+i;for(unsigned j=0;j<4;j++)query[at+3+j]=(uint8_t)(token>>(8*j));
  (void)request(PDC,0x28,query,at+7,false);
 }
}
#ifdef POLARIS_CARRIER_PROFILE
/* Use only already-installed, byte-identified original commercial profiles.
 * Do not load, delete, retarget, patch or bypass validation of any MCFG file. */
static bool carrier_operation(unsigned command,const uint8_t *id,unsigned bytes){
 uint8_t query[148]={1,4,0,1,0,0,0};unsigned at=7;
 if(id){put16(query+1,bytes+5);query[7]=(uint8_t)bytes;copy_bytes(query+8,id,bytes);at=bytes+8;}
 uint32_t token=command==0x23?0x9600:0x9700;
 query[at]=0x10;put16(query+at+1,4);
 for(unsigned j=0;j<4;j++)query[at+3+j]=(uint8_t)(token>>(8*j));
 carrier_inventory.operation_token=token;
 __atomic_store_n(&carrier_inventory.operation_result,0xffffffffu,__ATOMIC_RELEASE);
 __atomic_store_n(&carrier_inventory.operation,command,__ATOMIC_RELEASE);
 bool accepted=request(PDC,command,query,at+7,false);
 for(unsigned waited=0;accepted && waited<3000 && __atomic_load_n(&carrier_inventory.operation_result,__ATOMIC_ACQUIRE)==0xffffffffu;waited+=100)sleep_ms(100);
 uint32_t result=__atomic_load_n(&carrier_inventory.operation_result,__ATOMIC_ACQUIRE);
 __atomic_store_n(&carrier_inventory.operation,0,__ATOMIC_RELEASE);
 log_line("carrier: operation=%x accepted=%u indication=%u\n",command,accepted,result);
 return accepted && result==0;
}
static void carrier_profile_poll(void){
 static bool attempted;
 unsigned bytes=__atomic_load_n(&ims_active_profile_bytes,__ATOMIC_ACQUIRE);
 if(attempted || !bytes || bytes>124 || !carrier_inventory.active_fresh || !LOAD(&S->address[PDC]))return;
#ifndef POLARIS_CARRIER_RESTORE_ROW
 if(!carrier_inventory.home_known || __atomic_load_n(&ims_registration,__ATOMIC_ACQUIRE)!=0)return;
#endif
 unsigned count=__atomic_load_n(&carrier_inventory.count,__ATOMIC_ACQUIRE);
 for(unsigned i=0;i<count;i++){
  int k=__atomic_load_n(&carrier_inventory.profile[i].verified,__ATOMIC_ACQUIRE)-1;
  if(k<0)continue;
#ifdef POLARIS_CARRIER_RESTORE_ROW
  if(strcmp(carrier_profiles[k].name,"ROW_Commercial"))continue;
#else
  if(!carrier_profile_home((unsigned)k,carrier_inventory.home_mcc,carrier_inventory.home_mnc))continue;
#endif
  const struct carrier_profile *profile=&carrier_profiles[k];
  attempted=true;
  if(bytes==20 && carrier_bytes_equal(ims_active_profile,profile->id,20)){
   log_line("carrier: matching commercial profile already active name=%s\n",profile->name);return;
  }
  log_line("carrier: selecting verified installed commercial profile name=%s\n",profile->name);
  if(!carrier_operation(0x23,profile->id,20))return;
  bool activated=carrier_operation(0x27,NULL,0);
  bool refreshed=carrier_refresh_active();
  bool verified=refreshed && __atomic_load_n(&ims_active_profile_bytes,__ATOMIC_ACQUIRE)==20 &&
   carrier_bytes_equal(ims_active_profile,profile->id,20);
  /* RMTFS changes last for this boot only. Observe the actual active ID in
   * the same run; an AP reboot would reload the original modem partitions. */
  log_line("carrier: runtime activation confirmed=%u active_verified=%u\n",activated,verified);
  return;
 }
}
#endif
