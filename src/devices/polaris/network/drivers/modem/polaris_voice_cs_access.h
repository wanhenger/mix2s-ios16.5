/* SPDX-License-Identifier: MIT */
/* Stateless NAS evidence. Match two fresh GET responses from the same peer.
 * Neither the LTE CSFB flag nor a packet attachment proves legacy CS service. */
#ifndef POLARIS_VOICE_CS_ACCESS_H
#define POLARIS_VOICE_CS_ACCESS_H

static bool voice_cs_reply(const uint8_t *p,size_t n,unsigned msg){
 uint64_t result;
 return frame_ok(p,n) && p[0]==2 && le16(p+3)==msg &&
        exact(p,n,2,4,&result) && result==0;
}
static bool voice_cs_domain(unsigned domain){
 return domain==1 || domain==3; /* CS only or CS + PS */
}
static bool voice_cs_access_allowed(uint32_t access){
 /* NAS_CELL_ACCESS_NORMAL_ONLY and NAS_CELL_ACCESS_ALL_CALLS. */
 return access==0 || access==3;
}
static bool voice_cs_barring(const uint8_t *p,size_t n,unsigned tag){
 size_t bytes;
 const uint8_t *v=tlv(p,n,tag,&bytes);
 /* Optional pair of signed 32-bit access enums. Only CS is relevant. */
 return !v || (bytes==8 && voice_cs_access_allowed(le32(v)));
}
static unsigned voice_cs_serving(const uint8_t *p,size_t n){
 uint64_t roaming;
 if(!voice_cs_reply(p,n,0x24) || !exact(p,n,0x10,1,&roaming) || roaming!=1)return 0;
 size_t bytes;
 const uint8_t *v=tlv(p,n,1,&bytes);
 /* Registered, CS attached, 3GPP, one unambiguous radio. PS may be detached. */
 if(!v || bytes!=6 || v[0]!=1 || v[1]!=1 || v[2]>2 || v[3]!=2 || v[4]!=1)return 0;
 unsigned rat=v[5];
 if(rat!=4 && rat!=5 && rat!=9)return 0;
 v=tlv(p,n,0x21,&bytes);
 if(v && (bytes!=5 || v[0]!=2 || !voice_cs_domain(v[1]) || v[4]!=0))return 0;
 return voice_cs_barring(p,n,0x25)?rat:0;
}
static bool voice_cs_system(const uint8_t *p,size_t n,unsigned rat){
 if(!voice_cs_reply(p,n,0x4d))return false;
 unsigned status,info,width;
 switch(rat){
  case 4:status=0x12;info=0x17;width=30;break;
  case 5:status=0x13;info=0x18;width=33;break;
  case 9:status=0x24;info=0x25;width=50;break;
  default:return false;
 }
 size_t bytes;
 const uint8_t *v=tlv(p,n,status,&bytes);
 /* Require both advertised and true service, not limited or just camped. */
 if(!v || bytes!=3 || v[0]!=2 || v[1]!=2 || v[2]>1)return false;
 v=tlv(p,n,info,&bytes);
 if(!v || bytes!=width || v[0]!=1 || !voice_cs_domain(v[1]))return false;
 /* The common 3GPP prefix uses SYS_ROAM_STATUS_OFF=0. Serving System
  * above uses ROAMING_IND_OFF=1 and already requires explicit home service.
  * Ignore values behind a cleared validity flag, never a contradictory one. */
 if(v[2]>1 || (v[2] && !voice_cs_domain(v[3])) ||
    v[4]>1 || (v[4] && v[5]!=0) || v[6]>1 || (v[6] && v[7]!=0) ||
    v[16]>1 || (v[16] && v[17]!=2))return false; /* PS-only reject is independent. */
 if(rat==9){
  if(v[38]>1 || (v[38] && !voice_cs_access_allowed(le32(v+39))))return false;
 }else if(!voice_cs_barring(p,n,rat==4?0x1f:0x20))return false;
 v=tlv(p,n,0x27,&bytes);
 if(v && (bytes!=4 || (le32(v)!=1 && le32(v)!=3)))return false; /* SIM available or PS-only invalid */
 v=tlv(p,n,0x2f,&bytes);
 return !v || (bytes==4 && le32(v)==0); /* unrestricted registration */
}
#endif
