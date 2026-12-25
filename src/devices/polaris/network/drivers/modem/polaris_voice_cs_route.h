/* SPDX-License-Identifier: MIT */
/* Only the serial worker owns the samples. Each starts before a distinct
 * Serving System GET. A second GET of System Info cannot reuse a sample. */
struct voice_cs_sample {
 uint64_t at,peer;
 uint32_t revision,nas,home,card;
 unsigned rat;
};
static struct voice_cs_sample voice_cs_pending,voice_cs_last;
/* The dial ioctl reads only atomic publication fields, never worker state. */
static uint32_t voice_direct_revision,voice_direct_nas,voice_direct_home,voice_direct_card;
static uint64_t voice_direct_peer;
static bool voice_route_current(void){
 uint64_t at=LOAD(&voice_direct_at),now=now_ms();
 return at && now>=at && now-at<10000 && voice_nas_live(LOAD(&voice_direct_peer)) &&
        LOAD(&ims_voice_service)<=0 && LOAD(&voice_direct_card)==LOAD(&ims_card_epoch) &&
        LOAD(&voice_direct_home)==LOAD(&ims_home_epoch) && LOAD(&voice_direct_nas)==LOAD(&voice_nas_epoch) &&
        LOAD(&voice_direct_revision)==LOAD(&voice_route_revision) && at==LOAD(&voice_direct_at);
}
static void voice_cs_cancel(void){
 STORE(&voice_direct_at,0);
 voice_cs_pending.at=voice_cs_last.at=0;
}
static void voice_cs_begin_sample(void){
 voice_cs_pending=(struct voice_cs_sample){
  .at=now_ms(),.revision=LOAD(&voice_route_revision),.peer=LOAD(&S->address[NAS]),
  .nas=LOAD(&voice_nas_epoch),.home=LOAD(&ims_home_epoch),.card=LOAD(&ims_card_epoch)
 };
}
static void voice_cs_record_serving(const uint8_t *p,size_t n){
 /* Capture before read_signal() replaces the shared reply. LTE, roaming,
  * limited service and ambiguous radio lists immediately revoke the hint. */
 unsigned rat=voice_cs_serving(p,n);
 if(!rat){voice_cs_cancel();return;}
 if(voice_cs_last.rat!=rat){voice_cs_last.at=0;STORE(&voice_direct_at,0);}
 voice_cs_pending.rat=rat;
}
static bool voice_cs_fresh(const struct voice_cs_sample *s){
 uint64_t now=now_ms();
 return s->at && s->rat && now>=s->at && now-s->at<5000 &&
        s->revision==LOAD(&voice_route_revision) && s->nas==LOAD(&voice_nas_epoch) &&
        s->home==LOAD(&ims_home_epoch) && s->card==LOAD(&ims_card_epoch) &&
        voice_nas_live(s->peer) && !airplane_offline && S->mode==0 && S->registered &&
        !S->nas_status_error && ims_config_card_known && ims_config_card_epoch==s->home &&
        ims_config_primary() && LOAD(&ims_voice_service)<=0;
}
/* Preference and System Info reads are local to this decision. Never modify
 * the modem's selection or reuse the IMS worker's cached LTE information. */
static bool voice_cs_confirm(const struct voice_cs_sample *s){
 uint64_t emergency,selection,domain;
 if(!voice_cs_fresh(s) || !request(NAS,0x34,NULL,0,false) || !voice_cs_fresh(s) ||
    !voice_cs_reply(S->reply,S->reply_length,0x34) ||
    !exact(S->reply,S->reply_length,0x10,1,&emergency) || emergency ||
    !exact(S->reply,S->reply_length,0x16,1,&selection) || selection ||
    !exact(S->reply,S->reply_length,0x18,4,&domain) || (domain!=0 && domain!=2))return false;
 return request(NAS,0x4d,NULL,0,false) && voice_cs_system(S->reply,S->reply_length,s->rat) &&
        voice_cs_fresh(s);
}
static void voice_cs_poll(void){
 struct voice_cs_sample s=voice_cs_pending;
 if(!s.at)return;
 voice_cs_pending.at=0;
 if(!voice_cs_confirm(&s)){voice_cs_cancel();return;}
 const struct voice_cs_sample *last=&voice_cs_last;
 bool stable=last->at && s.at>last->at && s.at-last->at<10000 && s.rat==last->rat &&
             s.revision==last->revision && s.nas==last->nas && s.peer==last->peer &&
             s.home==last->home && s.card==last->card;
 voice_cs_last=s;
 if(!stable){STORE(&voice_direct_at,0);return;}
 bool first=!voice_route_current();
 STORE(&voice_direct_revision,s.revision);STORE(&voice_direct_nas,s.nas);
 STORE(&voice_direct_home,s.home);STORE(&voice_direct_card,s.card);STORE(&voice_direct_peer,s.peer);
 STORE(&voice_direct_at,s.at);
 if(first && voice_route_current())log_line("voice-net: home CS service confirmed radio=%u\n",s.rat);
}
