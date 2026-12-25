/* SPDX-License-Identifier: MIT */
/* Read-only WDS profile discovery. Never create or change a profile. */
static bool ims_existing_profile(unsigned *index,unsigned *ip_family,unsigned *profile_flags,
                                 bool (*current)(const void *),const void *context){
 if(!current || !current(context) || !LOAD(&S->address[WDS]))return false;
 const uint8_t list_request[]={0x10,1,0,0};
 if(!request(WDS,0x2a,list_request,sizeof(list_request),false) || !current(context))return false;
 size_t bytes;const uint8_t *list=tlv(S->reply,S->reply_length,1,&bytes);
 uint8_t indices[32];unsigned count=0;
 if(!list || !bytes || list[0]>32)return false;
 size_t at=1;
 for(unsigned i=0;i<list[0];i++){
  if(bytes-at<3 || list[at]!=0 || list[at+2]>bytes-at-3)return false;
  for(unsigned j=0;j<count;j++)if(indices[j]==list[at+1])return false;
  indices[count++]=list[at+1];at+=3+list[at+2];
 }
 if(at!=bytes)return false;
 unsigned selected=256,family=0,selected_flags=0;
 for(unsigned i=0;i<count;i++){
  const uint8_t query[]={1,2,0,0,indices[i]};
  if(!current(context))return false;
  bool ok=request(WDS,0x2b,query,sizeof(query),false);
  if(!current(context))return false;
  if(!ok)continue;
  size_t len;const uint8_t *apn=tlv(S->reply,S->reply_length,0x14,&len);
  if(!apn || len!=3 || (apn[0]!='i' && apn[0]!='I') ||
     (apn[1]!='m' && apn[1]!='M') || (apn[2]!='s' && apn[2]!='S'))continue;
  size_t disabled_bytes;const uint8_t *disabled=tlv(S->reply,S->reply_length,0x2f,&disabled_bytes);
  bool enabled=!disabled || (disabled_bytes==1 && !*disabled);
  uint64_t pdp=255,mask=0;
  bool valid_ip=exact(S->reply,S->reply_length,0x11,1,&pdp) && (pdp==0 || pdp==2 || pdp==3);
  /* WDS 0xdd is a little-endian 64-bit type mask. Observe the IMS bit
   * independently of the existing selection policy. 255 means unknown. */
  bool valid_mask=exact(S->reply,S->reply_length,0xdd,8,&mask);
  log_line("voice-net: WDS IMS candidate=%u disabled=%u pdp=%u mask_valid=%u mask=%llx ims_type=%u\n",
           (unsigned)indices[i],disabled && disabled_bytes==1?(unsigned)*disabled:255u,
           (unsigned)pdp,(unsigned)valid_mask,(unsigned long long)mask,valid_mask?(unsigned)((mask>>1)&1):255u);
  /* WDS GetProfileSettings: 0x1f is P-CSCF via PCO, 0x21 is P-CSCF via
   * DHCP and 0x22 is the IM CN flag. 0x20 is the PDP access-control flag
   * and 0x23 is an aggregate TFT, not IMS profile switches. */
  uint64_t pco=255,dhcp=255,imcn=255;
  (void)exact(S->reply,S->reply_length,0x1f,1,&pco);
  (void)exact(S->reply,S->reply_length,0x21,1,&dhcp);
  (void)exact(S->reply,S->reply_length,0x22,1,&imcn);
  log_line("voice-net: WDS IMS pcscf_pco=%u pcscf_dhcp=%u imcn=%u\n",
           (unsigned)pco,(unsigned)dhcp,(unsigned)imcn);
  if(!enabled || !valid_ip)continue;
  unsigned candidate_family=pdp==0?0:1;
  if(selected==256 || candidate_family>family){
   selected=indices[i];family=candidate_family;
   /* Bit 0: P-CSCF via PCO is enabled. Bit 1: IM CN flag is set.
    * Missing optional fields mean the flag is not set on this profile. */
   selected_flags=(pco==1?1u:0u)|(imcn==1?2u:0u);
  }
 }
 if(selected==256 || !current(context))return false;
 *index=selected;*ip_family=family;
 if(profile_flags)*profile_flags=selected_flags;
 return true;
}
#ifndef POLARIS_IMS_DISCOVER_ONLY
static bool ims_bootstrap_current(const void *context){
 const uint64_t *wds=context;
 if(*wds!=LOAD(&S->address[WDS]) || !carrier_voice_profile_ready())return false;
 lck_mtx_lock(&ims_data_lock);
 bool idle=!ims_data.pending && !ims_data.handle;
 lck_mtx_unlock(&ims_data_lock);
 return idle;
}
static bool ims_bootstrap_profile(void){
 static bool scanned;
 if(ims_data.bootstrap)return true;
 if(scanned || !carrier_voice_profile_ready() || !LOAD(&S->address[WDS]))return false;
 scanned=true;
 unsigned selected,family;
 uint64_t wds=LOAD(&S->address[WDS]);
 if(!ims_existing_profile(&selected,&family,NULL,ims_bootstrap_current,&wds))return false;
 lck_mtx_lock(&ims_data_lock);
 if(ims_data.pending || ims_data.handle){lck_mtx_unlock(&ims_data_lock);return false;}
 ims_data.bootstrap=true;ims_data.family=family;ims_data.profile=(uint16_t)selected;
 copy_bytes(ims_data.apn,"ims",4);
 lck_mtx_unlock(&ims_data_lock);
 log_line("ims-data: existing IMS profile=%u family=%u for OS data activation\n",selected,family);
 return true;
}
#endif
