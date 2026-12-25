/* SPDX-License-Identifier: MIT */
/* The VOICE client owns these transactions under hr_lock. Publish only the
 * timestamp of a confirmed, recent, empty GetAllCallInfo to the NAS worker. */
static uint64_t voice_idle_sample,voice_dial_guard,voice_query_time;
static uint16_t voice_query_tx;
static void voice_invalidate_idle(void){
 voice_query_tx=0;
 STORE(&voice_idle_sample,0);
}
static void voice_note_request(const uint8_t *p){
 unsigned msg=le16(p+3);
 if(msg==0x2f){
  voice_query_tx=le16(p+1);voice_query_time=now_ms();
 }else if(msg==0x20 || msg==0x21 || msg==0x22 || msg==0x31 || msg==0x44 || msg==0x4e){
  voice_invalidate_idle();
  if(msg==0x20)STORE(&voice_dial_guard,now_ms()+30000);
 }
}
static void voice_note_status(const uint8_t *p,size_t n){
 if(p[0]==4 && le16(p+3)==0x2e){voice_invalidate_idle();return;}
 if(p[0]!=2 || le16(p+3)!=0x2f)return;
 uint64_t result,count,now=now_ms();
 bool idle=voice_query_tx && le16(p+1)==voice_query_tx && now>=voice_query_time &&
     now-voice_query_time<3000 && exact(p,n,2,4,&result) && !result &&
     exact(p,n,0x10,1,&count) && !count;
 voice_query_tx=0;
 STORE(&voice_idle_sample,idle?voice_query_time:0);
}
static bool voice_idle_now(void){
 uint64_t sample=LOAD(&voice_idle_sample),now=now_ms();
 return sample && sample<=now && now-sample<5000 && sample>=LOAD(&voice_dial_guard);
}
/* Receive callbacks can revoke an in-flight pair without touching the
 * serial worker's NAS buffers or observations. */
static uint32_t voice_route_revision;
static uint64_t voice_direct_at;
static void voice_route_changed(void){
 __atomic_add_fetch(&voice_route_revision,1,__ATOMIC_ACQ_REL);
 STORE(&voice_direct_at,0);
}
/* Read only non-identifying NAS fields. Unknown is distinct from a reported 0. */
static void voice_system_access(const uint8_t *p,size_t n){
 uint64_t support=255,access=0xffffffffu,sim=255;
 (void)exact(p,n,0x21,1,&support);
 (void)exact(p,n,0x44,4,&access);
 (void)exact(p,n,0x27,4,&sim);
 size_t bytes;const uint8_t *v=tlv(p,n,0x19,&bytes);
 unsigned domain=255,capability=255,forbidden=255,reject_domain=255,reject_cause=255;
 if(v && bytes==29){
  if(v[0]==1)domain=v[1];
  if(v[2]==1)capability=v[3];
  if(v[6]==1)forbidden=v[7];
  if(v[16]==1){reject_domain=v[17];reject_cause=v[18];}
 }
 log_line("voice-net: LTE voice_support=%u cell_access=%u sim=%u domain=%u capability=%u forbidden=%u reject_domain=%u cause=%u\n",
   (unsigned)support,(unsigned)access,(unsigned)sim,domain,capability,forbidden,reject_domain,reject_cause);
}
/* A re-announced NAS service may reuse its address. An old subscription
 * acknowledgement must not survive a restart. */
static uint32_t voice_nas_epoch;
static uint64_t voice_nas_last_gsm;
static void voice_nas_peer_changed(void){
 STORE(&voice_nas_last_gsm,0);
 __atomic_add_fetch(&voice_nas_epoch,1,__ATOMIC_RELEASE);
}
static bool voice_nas_live(uint64_t peer){
 return peer && peer==LOAD(&S->address[NAS]) && !LOAD(&bb_cellular_airplane) &&
        !LOAD(&S->stop) && !LOAD(&S->panic);
}
/* Only the serial worker sends requests. Leave all other indications alone
 * and keep System Info enabled even when just the reject cause changes. */
static void voice_nas_subscribe(void){
 static uint32_t epoch;
 static unsigned attempts;
 static bool subscribed;
 uint32_t current=LOAD(&voice_nas_epoch);
 uint64_t peer=LOAD(&S->address[NAS]);
 if(!voice_nas_live(peer))return;
 if(epoch!=current){epoch=current;attempts=0;subscribed=false;}
 if(subscribed || attempts>=3)return;
 const uint8_t events[]={0x18,1,0,1,0x21,2,0,1,0};
 bool ok=request(NAS,0x03,events,sizeof(events),false);
 if(current!=LOAD(&voice_nas_epoch) || !voice_nas_live(peer))return;
 subscribed=ok;attempts++;
 log_line("voice-net: NAS system/reject indications accepted=%u error=%u attempt=%u\n",
          (unsigned)ok,S->last_qmi_error,attempts);
}
/* Validated Get System Info response or System Info indication. Each report
 * stands alone. Never copy the location, cell or network ID portions of 0x17. */
static void voice_nas_gsm(const uint8_t *p,size_t n){
 unsigned status=255,actual=255,domain=255,capability=255,forbidden=255;
 unsigned reject=255,cause=255,cs=255,ps=255;
 size_t len;const uint8_t *v=tlv(p,n,0x12,&len);
 if(v && len==3){
  if(v[0]<=4)status=v[0];
  if(v[1]<=4)actual=v[1];
 }
 v=tlv(p,n,0x17,&len);
 if(v && len==30){
  if(v[0]==1 && v[1]<=4)domain=v[1];
  if(v[2]==1 && v[3]<=4)capability=v[3];
  if(v[6]==1 && v[7]<=1)forbidden=v[7];
  if(v[16]==1 && v[17]<=4){reject=v[17];cause=v[18];}
 }
 v=tlv(p,n,0x1f,&len);
 if(v && len==8){
  if(le32(v)<=3)cs=le32(v);
  if(le32(v+4)<=3)ps=le32(v+4);
 }
 if(status==255 && actual==255 && domain==255 && capability==255 &&
    forbidden==255 && reject==255 && cs==255 && ps==255)return;
 /* Three bits per enum (7 = unknown), plus the complete cause octet.
  * Do not suppress separate Network Reject events, even identical ones. */
 const unsigned fields[]={status,actual,domain,capability,forbidden,reject,cs,ps};
 uint64_t key=1;
 for(unsigned i=0;i<sizeof(fields)/sizeof(fields[0]);i++)key=(key<<3)|(fields[i]&7);
 key=(key<<8)|cause;
 if(__atomic_exchange_n(&voice_nas_last_gsm,key,__ATOMIC_ACQ_REL)==key)return;
 log_line("voice-net: GSM msg=%04x service=%u true_service=%u domain=%u capability=%u forbidden=%u reject_domain=%u cause=%u cs_access=%u ps_access=%u\n",
          (unsigned)le16(p+3),status,actual,domain,capability,forbidden,reject,cause,cs,ps);
}
/* receive() already validated the entire frame, including duplicate TLVs.
 * No requests, reply-buffer writes or voice-policy changes on this thread. */
static void voice_nas_indication(uint64_t peer,const uint8_t *p,size_t n){
 if(!voice_nas_live(peer) || p[0]!=4)return;
 unsigned msg=le16(p+3);
 if(msg==0x4e)voice_nas_gsm(p,n);
 if(msg!=0x68)return;
 uint64_t rat,domain,cause;
 /* 0x02 in this indication is the service domain, not a QMI result. */
 if(!exact(p,n,1,1,&rat) || !exact(p,n,2,1,&domain) || !exact(p,n,3,1,&cause) ||
    (rat!=4 && rat!=5 && rat!=8 && rat!=9) || domain>4)return;
 log_line("voice-net: NAS network reject rat=%u domain=%u cause=%u\n",
          (unsigned)rat,(unsigned)domain,(unsigned)cause);
}
