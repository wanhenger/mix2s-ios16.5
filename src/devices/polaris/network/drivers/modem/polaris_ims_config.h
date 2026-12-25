/* SPDX-License-Identifier: MIT */
/* SDM845 IMSS GET 0x90 / SET 0x8f. QCRIL sets IMS and VoLTE bits 0 and 1.
 * Only repair an explicit zero mask when both local switches are already on.
 * Leave every nonzero mask and the mobile data preference untouched. */
static bool ims_config_verified,ims_config_submitted,ims_config_subscribed,ims_search_read;
static uint64_t ims_config_verified_at,ims_config_inactive;
static uint32_t ims_config_revision,ims_config_subscription;
/* The receive callback only invalidates evidence. The worker alone can
 * consume the boot's policy sequence and publish a complete GET. */
static bool ims_config_sealed,ims_config_card_known;
static uint32_t ims_config_card_epoch;
static uint64_t ims_config_expected_mask,ims_config_expected_data;
static void ims_config_forget(void){
 STORE(&ims_config_verified,false);STORE(&ims_config_verified_at,0);
}
static void ims_config_changed(void){
 __atomic_add_fetch(&ims_config_revision,1,__ATOMIC_RELEASE);
 ims_config_forget();
}
static bool ims_config_primary(void){
 return S->sim_ready && S->sim.present_cards==1 && S->sim.candidates==1 && S->sim.state==7 &&
        S->sim.slot>=1 && S->sim.slot<=8 && S->sim.aid_length && S->sim.aid_length<=sizeof(S->sim.aid) &&
        S->sim.primary_gw==(((S->sim.slot-1u)<<8)|S->sim.application);
}
/* Only a fresh UIM response can associate a primary app with this peer. */
static void ims_config_card(uint32_t epoch,bool parsed){
 static struct polaris_uim_choice previous;
 bool valid=parsed && epoch==LOAD(&ims_home_epoch) && ims_config_primary();
 if(!valid || !ims_config_card_known || epoch!=ims_config_card_epoch ||
    previous.primary_gw!=S->sim.primary_gw || previous.aid_length!=S->sim.aid_length ||
    !carrier_bytes_equal(previous.aid,S->sim.aid,S->sim.aid_length)){
  if(valid || ims_config_card_known)__atomic_add_fetch(&ims_card_epoch,1,__ATOMIC_RELEASE);
  ims_config_changed();
  carrier_inventory.home_known=false;ims_search_home.valid=false;
 }
 ims_config_card_known=valid;ims_config_card_epoch=epoch;
 if(valid)previous=S->sim;
}
static void ims_config_publish(uint32_t revision){
 if(!LOAD(&ims_config_verified))STORE(&ims_config_verified_at,now_ms());
 STORE(&ims_config_verified,true);
 if(revision!=LOAD(&ims_config_revision))ims_config_forget();
}
/* SDM845 IMSS: the service-enable subscription is a client-local switch.
 * 0x91 is a sparse change report. Never substitute it for GET readback. */
static void ims_config_subscribe(uint64_t address,uint32_t epoch){
 static uint64_t peer,next;
 static uint32_t generation;
 static unsigned attempts;
 if(peer!=address || generation!=epoch){
  peer=address;generation=epoch;ims_config_subscribed=false;attempts=0;next=0;
 }
 if(ims_config_subscribed || attempts>=3 || now_ms()<next || !address ||
    address!=LOAD(&S->address[IMSCFG]) || epoch!=LOAD(&ims_config_epoch) ||
    LOAD(&bb_cellular_airplane) || LOAD(&S->stop) || LOAD(&S->panic))return;
 /* Register only this client's indication filter. A failed notification
  * subscription cannot trigger a repeat of the policy SET sequence. */
 attempts++;next=now_ms()+5000;
 const uint8_t events[]={0x2d,1,0,1};
 bool ok=request(IMSCFG,0x2a,events,sizeof(events),false);
 ims_config_subscribed=ok && address==LOAD(&S->address[IMSCFG]) && epoch==LOAD(&ims_config_epoch);
 log_line("voice-net: IMS service-enable notifications accepted=%u error=%u attempt=%u\n",
          ims_config_subscribed,S->last_qmi_error,attempts);
}
static void ims_config_indication(const uint8_t *p,size_t n){
 if(le16(p+3)==0x99){
  uint64_t active;
  if(exact(p,n,1,1,&active) && active<=1){
   STORE(&ims_config_inactive,active?0:(uint64_t)LOAD(&ims_config_epoch)+1);
   log_line("voice-net: IMS bound subscription active=%u\n",(unsigned)active);
  }
  __atomic_add_fetch(&ims_config_subscription,1,__ATOMIC_RELEASE);
  ims_config_changed();
  return;
 }
 if(le16(p+3)!=0x91)return;
 ims_config_changed();
 uint64_t voice=255,registration=255,mask=0;
 (void)exact(p,n,0x10,1,&voice);
 (void)exact(p,n,0x18,1,&registration);
 bool present=exact(p,n,0x13,8,&mask);
 log_line("voice-net: IMS policy change voice=%u registration=%u mask_present=%u network_mask=%llx\n",
          (unsigned)voice,(unsigned)registration,present,mask);
}
/* The client binding must describe the same subscription and access all
 * the way through each SET and its GET readback. */
static bool ims_config_search_ready(void){
 return !S->registered && !S->ui_ever_registered && S->registration_raw==2 && !S->nas_status_error &&
        !LOAD(&bb_cellular_airplane) && !LOAD(&S->stop) && !LOAD(&S->panic) &&
        !S->mode && S->sim_ready && S->ipa_complete_sent && !S->ipa_path.failure &&
        ims_config_primary() &&
        LOAD(&S->address[NAS]) && LOAD(&S->address[UIM]) && LOAD(&S->address[PDC]) &&
        ims_config_subscribed && ims_subscribed_current() && voice_idle_now();
}
static bool ims_config_current(uint64_t address,uint32_t epoch,uint32_t nas_epoch){
 return address && address==LOAD(&S->address[IMSCFG]) && epoch==LOAD(&ims_config_epoch) &&
        LOAD(&ims_config_inactive)!=(uint64_t)epoch+1 && ims_config_card_known &&
        ims_config_card_epoch==LOAD(&ims_home_epoch) && ims_config_primary() &&
        LOAD(&S->address[UIM]) && LOAD(&S->address[PDC]) && !S->nas_status_error &&
        nas_epoch==LOAD(&voice_nas_epoch) && LOAD(&S->address[NAS]) &&
        !LOAD(&bb_cellular_airplane) && !LOAD(&S->stop) && !LOAD(&S->panic) &&
        !S->pref_error && (S->pref_present&8) && !S->pref_emergency &&
        !S->mode && S->sim_ready && S->ipa_complete_sent && !S->ipa_path.failure &&
        (S->registered ? (S->home_packet && S->system_lte==2 && !S->system_error && voice_idle_now() &&
                          ims_mapping_current()) : ims_config_search_ready()) && ims_home_matches();
}
struct ims_config_policy {uint64_t mobile,mask,voice,registration;};
static bool ims_config_decode(struct ims_config_policy *policy,bool readback){
 *policy=(struct ims_config_policy){255,0,255,255};
 (void)exact(S->reply,S->reply_length,0x13,1,&policy->mobile);
 (void)exact(S->reply,S->reply_length,0x11,1,&policy->voice);
 (void)exact(S->reply,S->reply_length,0x19,1,&policy->registration);
 bool has_mask=exact(S->reply,S->reply_length,0x14,8,&policy->mask);
 if(readback)
  log_line("voice-net: IMS policy readback voice=%u registration=%u data=%u mask_present=%u network_mask=%llx\n",
           (unsigned)policy->voice,(unsigned)policy->registration,(unsigned)policy->mobile,(unsigned)has_mask,policy->mask);
 else
  log_line("voice-net: IMS policy data=%u mask_present=%u network_mask=%llx voice=%u registration=%u\n",
           (unsigned)policy->mobile,(unsigned)has_mask,policy->mask,(unsigned)policy->voice,(unsigned)policy->registration);
 return has_mask && policy->mobile<=1 && policy->voice<=1 && policy->registration<=1;
}
static bool ims_config_enable(uint64_t address,uint32_t epoch,uint32_t nas_epoch,
                              struct ims_config_policy *policy,const uint8_t *change,size_t bytes,uint32_t *revision){
 uint64_t expected_mask=policy->mask|3,initial_data=policy->mobile;
 bool require_registration=policy->registration || change[0]==0x18;
 uint32_t subscription=LOAD(&ims_config_subscription);
 if(!S->registered || !ims_config_current(address,epoch,nas_epoch) || *revision!=LOAD(&ims_config_revision))return false;
 /* A timeout can hide a completed write. Never replay the sequence. */
 ims_config_submitted=true;
 bool accepted=request(IMSCFG,0x8f,change,bytes,false);
 /* A normal 0x91 can arrive synchronously inside SET. Anchor evidence to
  * the following GET, but never continue a sequence across a 0x99. */
 *revision=LOAD(&ims_config_revision);
 bool verified=accepted && subscription==LOAD(&ims_config_subscription) && S->registered && ims_config_current(address,epoch,nas_epoch) &&
     request(IMSCFG,0x90,NULL,0,false) && S->registered && ims_config_current(address,epoch,nas_epoch) &&
     ims_config_decode(policy,true) && policy->mask==expected_mask && policy->mobile==initial_data &&
     policy->voice==1 && (!require_registration || policy->registration==1) && *revision==LOAD(&ims_config_revision);
 log_line("voice-net: IMS policy enable tag=%x accepted=%u verified=%u\n",
          (unsigned)change[0],(unsigned)accepted,(unsigned)verified);
 return verified;
}
static void ims_config_diagnostic(uint64_t address,uint32_t epoch){
 static unsigned lte_reads;
 uint32_t nas_epoch=LOAD(&voice_nas_epoch);
 bool searching=!S->registered;
 if(ims_config_submitted || ims_config_sealed || (searching ? ims_search_read : lte_reads>=2) ||
    !ims_config_current(address,epoch,nas_epoch))return;
 /* During initial search the modem can report registered without an access
  * technology and drop it on RAT selection. Never consume the LTE pass or
  * send an 0x8f from that transient state. Re-read all fields on LTE. */
 if(searching)ims_search_read=true;else ++lte_reads;
 log_line("voice-net: IMS policy phase=%s\n",searching?"search-read-only":"registered");
 uint32_t revision=LOAD(&ims_config_revision);
 if(!request(IMSCFG,0x90,NULL,0,false) || revision!=LOAD(&ims_config_revision) || !ims_config_current(address,epoch,nas_epoch) ||
    searching==!!S->registered){
  log_line("voice-net: modern IMS policy read failed; no policy change\n");return;
 }
 struct ims_config_policy policy;
 if(!ims_config_decode(&policy,false) || searching)return;
 ims_config_expected_mask=policy.mask|3;ims_config_expected_data=policy.mobile;
 if(!policy.mask){
  if(!policy.voice || !policy.registration)return;
  const uint8_t provisioning[]={0x13,8,0,3,0,0,0,0,0,0,0};
  if(!ims_config_enable(address,epoch,nas_epoch,&policy,provisioning,sizeof(provisioning),&revision))return;
 }else{
  if((policy.mask&3)!=3)return;
  const uint8_t voice[]={0x10,1,0,1},registration[]={0x18,1,0,1};
  if(!policy.voice && !ims_config_enable(address,epoch,nas_epoch,&policy,voice,sizeof(voice),&revision))return;
  /* Use the post-voice GET. The modem may have enabled registration too. */
  if(!policy.registration && !ims_config_enable(address,epoch,nas_epoch,&policy,registration,sizeof(registration),&revision))return;
 }
 ims_config_sealed=true;
 ims_config_publish(revision);
}
/* Reuse the worker's periodic 0x90. Even an ambiguous SET can only be
 * followed by observation, never a retry or a second enable sequence. */
static void ims_config_observe(uint64_t address,uint32_t epoch,bool bound){
 uint32_t revision=LOAD(&ims_config_revision),nas_epoch=LOAD(&voice_nas_epoch);
 bool eligible=bound && ims_config_subscribed && S->registered && ims_config_current(address,epoch,nas_epoch);
 bool ok=request(IMSCFG,0x90,NULL,0,false);
 if(ok){
  uint64_t voice=255,registration=255;
  (void)exact(S->reply,S->reply_length,0x11,1,&voice);
  (void)exact(S->reply,S->reply_length,0x19,1,&registration);
  log_line("voice-net: IMS config voice=%u registration=%u\n",(unsigned)voice,(unsigned)registration);
 }
 if(!ims_config_sealed && !ims_config_submitted)return;
 struct ims_config_policy policy;
 if(!ok || !eligible || !S->registered || !ims_config_current(address,epoch,nas_epoch) ||
    revision!=LOAD(&ims_config_revision) || !ims_config_decode(&policy,true) || policy.voice!=1 ||
    policy.registration!=1 || policy.mask!=ims_config_expected_mask || policy.mobile!=ims_config_expected_data){
  ims_config_forget();return;
 }
 ims_config_publish(revision);
}
