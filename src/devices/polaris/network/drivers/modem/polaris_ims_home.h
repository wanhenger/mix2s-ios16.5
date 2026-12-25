/* SPDX-License-Identifier: MIT */
/* NAS 0x25 can return NOT_PROVISIONED throughout initial network search.
 * Read only the operator prefix for a primary USIM with a two-digit MNC.
 * Never request subscriber digits or copy the result into the PDC selector.
 * Wire layout: libqmi 1.36.0 UIM Read Transparent, qmicli-uim.c.
 * Byte positions: QCRIL qcril_uim_file.cpp, get_mcc_mnc_resp_ad / _imsi. */
static bool ims_config_search_ready(void);
static struct {
 uint32_t epoch;
 unsigned mcc,mnc;
 bool valid;
} ims_search_home;
static bool ims_home_session_current(uint32_t epoch){
 return epoch==LOAD(&ims_home_epoch) && ims_config_search_ready() &&
        S->sim.aid_length>=7 && S->sim.aid_length<=sizeof(S->sim.aid) &&
        carrier_bytes_equal(S->sim.aid,(const uint8_t[]){0xa0,0,0,0,0x87,0x10,2},7);
}
static bool ims_home_field(bool prefix,uint32_t epoch,uint8_t out[3]){
 /* Primary GW, no AID, MF/ADF USIM. EF_AD byte 4 or EF_IMSI bytes 2..4.
  * Zero read length would request the whole file and is never sent. */
 const uint8_t read[]={
  1,2,0,0,0, 2,7,0,prefix?7:0xad,0x6f,4,0,0x3f,0xff,0x7f,
  3,4,0,prefix?1:3,0,prefix?3:1,0};
 if(!ims_home_session_current(epoch) || !request(UIM,0x20,read,sizeof(read),false) ||
    !ims_home_session_current(epoch))return false;
 size_t n;const uint8_t *sw=tlv(S->reply,S->reply_length,0x10,&n);
 if(sw && (n!=2 || sw[0]!=0x90 || sw[1]!=0))return false;
 const uint8_t *v=tlv(S->reply,S->reply_length,0x11,&n);
 unsigned width=prefix?3u:1u;
 if(!v || n!=width+2 || le16(v)!=width)return false;
 copy_bytes(out,v+2,width);
 return true;
}
static bool ims_home_matches(void){
 if(carrier_inventory.home_known)return carrier_voice_profile_ready();
 return !S->registered && ims_search_home.valid && ims_home_session_current(ims_search_home.epoch) &&
        carrier_voice_profile_matches(ims_search_home.mcc,ims_search_home.mnc);
}
static void ims_home_probe(void){
 static bool attempted;
 uint32_t epoch=LOAD(&ims_home_epoch);
 if(attempted || carrier_inventory.home_known || !carrier_inventory.active_fresh ||
    !ims_home_session_current(epoch))return;
 attempted=true;
 uint8_t b[3]={0};
 if(!ims_home_field(false,epoch,b) || b[0]!=2){
  log_line("voice-net: IMS SIM operator length unconfirmed error=%u\n",S->last_qmi_error);return;
 }
 if(!ims_home_field(true,epoch,b)){
  log_line("voice-net: IMS SIM operator read failed error=%u\n",S->last_qmi_error);return;
 }
 unsigned a=b[0]>>4,c=b[1]&15,d=b[1]>>4,e=b[2]&15,f=b[2]>>4;
 if((b[0]&7)!=1 || a>9 || c>9 || d>9 || e>9 || f>9)return;
 unsigned mcc=100*a+10*c+d,mnc=10*e+f;
 if(!ims_home_session_current(epoch))return;
 ims_search_home.epoch=epoch;ims_search_home.mcc=mcc;ims_search_home.mnc=mnc;
 ims_search_home.valid=carrier_voice_profile_matches(mcc,mnc);
 log_line("voice-net: IMS SIM operator read=1 verified_profile=%u\n",(unsigned)ims_search_home.valid);
}
