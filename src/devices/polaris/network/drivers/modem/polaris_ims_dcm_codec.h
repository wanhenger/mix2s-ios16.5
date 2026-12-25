/* SPDX-License-Identifier: MIT */
/* SDM845 IMSDCM v01. No QRTR, kernel state, locks or logging here. */
#ifndef POLARIS_IMS_DCM_CODEC_H
#define POLARIS_IMS_DCM_CODEC_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct ims_dcm_option {uint32_t value;bool present;};
struct ims_dcm_request {
 struct ims_dcm_option sequence,subscription,slot,instance;
 const uint8_t *apn; /* Borrowed from the request only until the callback returns. */
 uint8_t apn_bytes,local;
 uint32_t type,rat,family,profile;
 uint64_t rcs_mask;
 bool has_rcs;
};
struct ims_dcm_ids {
 uint8_t local;
 struct ims_dcm_option sequence,instance;
};

static inline uint16_t ims_wire_u16(const uint8_t *p){
 return (uint16_t)(p[0]|(uint16_t)p[1]<<8);
}
static inline uint32_t ims_wire_u32(const uint8_t *p){
 return ims_wire_u16(p)|((uint32_t)ims_wire_u16(p+2)<<16);
}
static inline bool ims_dcm_same(struct ims_dcm_option a,struct ims_dcm_option b){
 return a.present==b.present && a.value==b.value;
}
static inline bool ims_dcm_instance_valid(struct ims_dcm_option field){
 return !field.present || field.value<=2 || field.value==0xffffffffu;
}
struct ims_dcm_slice {const uint8_t *value;size_t size;};
static inline bool ims_dcm_read(struct ims_dcm_slice v,struct ims_dcm_option *field){
 if(v.value && v.size!=4)return false;
 *field=(struct ims_dcm_option){v.value?ims_wire_u32(v.value):0,v.value!=NULL};
 return true;
}

/* The common QMI envelope validator owns frame kind, transaction and
 * duplicate-tag checks. Decode only the body here. Never retain a modem
 * log, link address or port. A malformed option cannot select another SIM. */
static inline bool ims_dcm_decode(uint16_t msg,const uint8_t *body,size_t size,struct ims_dcm_request *out){
 struct ims_dcm_slice main={0},opt[4]={{0}};
 struct ims_dcm_request req={0};
 bool control=msg==0x2e || msg==0x31;
 if(!out || (!body && size) || size>65535)return false;
 for(size_t at=0;at<size;){
  if(size-at<3)return false;
  unsigned tag=body[at],len=ims_wire_u16(body+at+1);at+=3;
  if(len>size-at)return false;
  if(tag<0x10 && (control || (msg==0x23 && tag!=1)))return false;
  struct ims_dcm_slice *field=tag==1?&main:tag>=0x10 && tag<=0x13?&opt[tag-0x10]:NULL;
  if(field){
   if(field->value)return false;
   *field=(struct ims_dcm_slice){body+at,len};
  }
  at+=len;
 }
 const uint8_t *v=main.value;
 if(msg==0x20){
  if(!v || main.size<17 || v[0]>100 || main.size!=17u+v[0] ||
     !ims_dcm_read(opt[0],&req.sequence) || !ims_dcm_read(opt[1],&req.subscription) ||
     !ims_dcm_read(opt[2],&req.slot) || !ims_dcm_read(opt[3],&req.instance) ||
     !ims_dcm_instance_valid(req.instance))return false;
  req.apn=v+1;req.apn_bytes=v[0];
  v=req.apn+req.apn_bytes;
  req.type=ims_wire_u32(v);req.rat=ims_wire_u32(v+4);
  req.family=ims_wire_u32(v+8);req.profile=ims_wire_u32(v+12);
 }else if(msg==0x21 || msg==0x22){
  if(!v || main.size!=1 || !ims_dcm_read(opt[0],&req.instance) ||
     !ims_dcm_instance_valid(req.instance))return false;
  req.local=v[0];
 }else if(msg==0x23){
  /* LINK_ADDR packs port, family and a one-byte-counted address. */
  if(!v || main.size<7 || v[6]>40 || main.size!=7u+v[6] || ims_wire_u32(v+2)>1)return false;
  req.family=ims_wire_u32(v+2);
 }else if(control){
  if(!ims_dcm_read(opt[1],&req.instance) || !ims_dcm_instance_valid(req.instance))return false;
  v=opt[0].value;size_t n=opt[0].size;
  if(v && msg==0x2e && (n!=1 || v[0]>1))return false;
  if(v && msg==0x31 && (n<2 || n>1026 || ims_wire_u16(v)!=n-2))return false;
 }else if(msg==0x33){
  /* These two notifications are acknowledged even without diagnostics. */
  if(!ims_dcm_read(main,&req.instance) || !ims_dcm_instance_valid(req.instance))
   req.instance=(struct ims_dcm_option){0};
 }else if(msg==0x34 && v && main.size==8){
  req.has_rcs=true;req.rcs_mask=ims_wire_u32(v)|((uint64_t)ims_wire_u32(v+4)<<32);
 }
 *out=req;
 return true;
}

/* The same checked TLV writer also builds the host's WDS START payload.
 * A failed append poisons the writer, so no partial frame can be sent. */
struct ims_wire_writer {uint8_t *data;size_t capacity,used;};
static inline void ims_wire_put16(uint8_t *p,unsigned value){
 p[0]=(uint8_t)value;p[1]=(uint8_t)(value>>8);
}
static inline void ims_wire_put32(uint8_t *p,uint32_t value){
 ims_wire_put16(p,value);ims_wire_put16(p+2,value>>16);
}
static inline void ims_wire_field(struct ims_wire_writer *w,uint8_t tag,const void *data,size_t n){
 if(!w->data || (!data && n) || n>65535 || w->used>w->capacity || w->capacity-w->used<n+3){
  w->data=NULL;return;
 }
 uint8_t *p=w->data+w->used;
 p[0]=tag;ims_wire_put16(p+1,(unsigned)n);
 for(size_t i=0;i<n;i++)p[i+3]=((const uint8_t *)data)[i];
 w->used+=n+3;
}
static inline void ims_dcm_write(struct ims_wire_writer *w,uint8_t tag,struct ims_dcm_option field){
 if(!field.present)return;
 uint8_t v[4];ims_wire_put32(v,field.value);ims_wire_field(w,tag,v,sizeof(v));
}
static inline size_t ims_dcm_finish(struct ims_wire_writer w,uint8_t kind,uint16_t tx,uint16_t msg){
 if(!w.data || !tx || w.used<7 || w.used>w.capacity || w.used-7>65535)return 0;
 w.data[0]=kind;ims_wire_put16(w.data+1,tx);ims_wire_put16(w.data+3,msg);
 ims_wire_put16(w.data+5,(unsigned)(w.used-7));
 return w.used;
}
static inline void ims_dcm_result_field(struct ims_wire_writer *w,bool failed,uint16_t error){
 uint8_t result[4]={failed?1u:0u,0};
 ims_wire_put16(result+2,error);ims_wire_field(w,2,result,sizeof(result));
}
static inline size_t ims_dcm_reply(uint8_t *out,size_t capacity,uint16_t tx,uint16_t msg,
                                   uint16_t error,struct ims_dcm_ids ids){
 struct ims_wire_writer w={out,capacity,7};
 ims_dcm_result_field(&w,error!=0,error);
 if(!error && (msg==0x20 || msg==0x21 || msg==0x22)){
  /* Android uses 0xfa for the STOP reply regardless of the local PDP ID. */
  uint8_t id=msg==0x21?0xfa:ids.local;
  ims_wire_field(&w,0x10,&id,1);
  if(msg==0x20)ims_dcm_write(&w,0x11,ids.sequence);
  ims_dcm_write(&w,msg==0x20?0x12:0x11,ids.instance);
 }else if(!error && (msg==0x2e || msg==0x31))ims_dcm_write(&w,0x10,ids.instance);
 return ims_dcm_finish(w,2,tx,msg);
}
/* The caller supplies the independent indication transaction. A null
 * address denotes disconnect or failure. A STOP still names the real PDP. */
static inline size_t ims_dcm_indication(uint8_t *out,size_t capacity,uint16_t tx,uint16_t msg,
                                       struct ims_dcm_ids ids,uint16_t error,uint32_t family,
                                       const char *address,size_t bytes){
 bool query=msg==0x22,failed=msg==0x20 && !address && error;
 if((msg!=0x20 && msg!=0x21 && !query) || (!address && bytes) ||
    (address && (family>1 || !bytes || bytes>40)))return 0;
 struct ims_wire_writer w={out,capacity,7};
 if(!query)ims_dcm_result_field(&w,failed,error);
 uint8_t id=failed?0:ids.local;
 ims_wire_field(&w,1,&id,1);
 if(!query)ims_dcm_write(&w,0x10,ids.sequence);
 if(address){
  uint8_t addr[45];ims_wire_put32(addr,family);addr[4]=(uint8_t)bytes;
  for(size_t i=0;i<bytes;i++)addr[i+5]=(uint8_t)address[i];
  ims_wire_field(&w,query?0x10:0x11,addr,bytes+5);
 }
 ims_dcm_write(&w,query?0x11:0x12,ids.instance);
 return ims_dcm_finish(w,4,tx,query?0x22:0x20);
}
#endif
