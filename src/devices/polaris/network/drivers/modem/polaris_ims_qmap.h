/* SPDX-License-Identifier: MIT */
#ifndef POLARIS_IMS_QMAP_H
#define POLARIS_IMS_QMAP_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Structural observations only. No checksum verdict, command handling or
 * packet delivery. Only data on the IMS mux contributes to the IP totals. */
struct ims_qmap_stats {
 size_t frames,commands,other_mux,ipv4,ipv6,ip_bytes;
};
static inline uint16_t ims_qmap_be16(const uint8_t *p){
 return (uint16_t)(((uint16_t)p[0]<<8)|p[1]);
}

/* version is the negotiated MAP version (1 or 4), not a WDA protocol ID.
 * Polaris rmnet_map_deaggregate includes the v4 DL trailer on every frame,
 * including commands. pkt_len includes pad bytes but excludes that trailer.
 * Its contents are opaque here, even if the hardware marks a checksum valid. */
static inline bool ims_qmap_parse(const uint8_t *p,size_t n,unsigned version,struct ims_qmap_stats *out){
 struct ims_qmap_stats stats={0};
 if(!out)return false;
 *out=stats;
 if(!p || !n || (version!=1 && version!=4))return false;
 const size_t overhead=4+(version==4?8:0);
 while(n){
  if(n<overhead || (p[0]&0x40))return false;
  size_t wire=ims_qmap_be16(p+2),pad=p[0]&0x3f;
  if(wire>n-overhead || wire<=pad)return false;
  size_t len=wire-pad;
  const uint8_t *body=p+4;
  if(p[0]&0x80){
   /* Fixed command header, plus flow-control fields for disable/enable. */
   if(len<8 || ((body[0]==1 || body[0]==2) && len<16))return false;
   stats.commands++;
  }else if(p[1]!=2){
   stats.other_mux++;
  }else{
   switch(body[0]>>4){
    case 4:{
     size_t ihl=(body[0]&15)*4;
     if(ihl<20 || ihl>len || ims_qmap_be16(body+2)!=len)return false;
     stats.ipv4++;
     break;
    }
    case 6:
     if(len<40 || ims_qmap_be16(body+4)!=len-40)return false;
     stats.ipv6++;
     break;
    default:return false;
   }
   stats.ip_bytes+=len;
  }
  stats.frames++;
  p+=overhead+wire;
  n-=overhead+wire;
 }
 /* A bad final frame must invalidate the entire aggregate. */
 *out=stats;
 return true;
}
#endif
