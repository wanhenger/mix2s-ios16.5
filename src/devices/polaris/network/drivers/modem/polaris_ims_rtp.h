/* SPDX-License-Identifier: MIT */
/* SDM845 IMSRTP 1.36. Registration owns an application context, not a
 * media session. Session open (0x22) and media controls remain unsupported.
 * See MIUI lib-rtpsl qvp_rtp_sl_initialize_req and lib-rtpcore
 * qvp_rtp_register_cmd. The two application IDs are zero based. */
extern int mi8_glink_qrtr_on_disconnect(struct qrtr_port *,void (*)(void *,uint32_t,uint32_t));
static struct qrtr_port *ims_rtp_host;
enum { IMS_RTP_APPS=2 };
struct ims_rtp_client {
 uint32_t node,port,profile,subscription,cookie;
 uint16_t transaction;
};
struct ims_rtp_application {
 struct ims_rtp_client client;
 uint64_t generation;
 bool ready;
};
static struct ims_rtp_application ims_rtp_apps[IMS_RTP_APPS];
static uint64_t ims_rtp_generation;
static uint16_t ims_rtp_ind_tx;

/* The port serializes receive and disconnect, but send can recursively
 * dispatch either one. Never use a slot across send without its generation. */
static void ims_rtp_disconnect(void *ctx,uint32_t node,uint32_t port){
 (void)ctx;
 for(unsigned i=0;i<IMS_RTP_APPS;i++){
  struct ims_rtp_application *a=&ims_rtp_apps[i];
  if(a->generation && (node==0xffffffffu || node==a->client.node) &&
     (!port || port==a->client.port))*a=(struct ims_rtp_application){0};
 }
}
static bool ims_rtp_client_read(const uint8_t *p,size_t n,struct ims_rtp_client *c){
 uint64_t value;
 if(!exact(p,n,1,4,&value))return false;
 c->profile=(uint32_t)value;
 c->subscription=c->cookie=0xdeadbeefu;
 for(size_t at=7;at<n;at+=7){
  unsigned tag=p[at];
  if(le16(p+at+1)!=4 || (tag!=1 && (tag<0x10 || tag>0x12)))return false;
  /* MIUI ignores 0x10. 0x11 and 0x12 are opaque, not phone numbers. */
  if(tag==0x11)c->subscription=le32(p+at+3);
  if(tag==0x12)c->cookie=le32(p+at+3);
 }
 return true;
}
static unsigned ims_rtp_reserve(const struct ims_rtp_client *c,bool *replay){
 unsigned available=IMS_RTP_APPS;
 for(unsigned i=0;i<IMS_RTP_APPS;i++){
  struct ims_rtp_application *a=&ims_rtp_apps[i];
  if(!a->generation){if(available==IMS_RTP_APPS)available=i;continue;}
  const struct ims_rtp_client *owner=&a->client;
  if(owner->node==c->node && owner->port==c->port && owner->transaction==c->transaction &&
     owner->profile==c->profile && owner->subscription==c->subscription && owner->cookie==c->cookie){
   *replay=true;return i;
  }
 }
 if(available<IMS_RTP_APPS){
  if(!++ims_rtp_generation)++ims_rtp_generation;
  ims_rtp_apps[available]=(struct ims_rtp_application){.client=*c,.generation=ims_rtp_generation};
 }
 return available;
}
static int ims_rtp_registered(struct qrtr_port *host,const struct ims_rtp_client *c,unsigned id){
 uint8_t ind[25]={4,0,0,0x20,0,0,0,1,4,0,0,0,0,0,0x10,1,0,0,0x11,4,0};
 size_t n=14;
 if(id>=IMS_RTP_APPS)ind[10]=3; /* No application resource. No ID. */
 else{
  ind[17]=(uint8_t)id;n=18;
  if(c->cookie!=0xdeadbeefu){
   for(unsigned i=0;i<4;i++)ind[21+i]=(uint8_t)(c->cookie>>(8*i));
   n=25;
  }
 }
 if(!++ims_rtp_ind_tx)++ims_rtp_ind_tx;
 put16(ind+1,ims_rtp_ind_tx);put16(ind+5,n-7);
 return S->ops->send(host,c->node,c->port,ind,n);
}

static void ims_rtp_rx(void *ctx,uint32_t node,uint32_t port,const void *data,size_t size){
 (void)ctx;
 struct qrtr_port *host=LOAD(&ims_rtp_host);
 const uint8_t *p=data;
 if(!host || node || !port || port>=0xfffffffeu || LOAD(&S->stop) || LOAD(&S->panic) || !envelope_ok(p,size) ||
    p[0]!=0 || !le16(p+1))return;

 unsigned msg=le16(p+3),error=0;
 uint8_t reply[28]={2};
 size_t used=14;
 struct ims_rtp_client client={.node=node,.port=port,.transaction=le16(p+1)};
 unsigned id=IMS_RTP_APPS;
 bool replay=false;
 uint64_t generation=0;
 if(msg==0x1e){
  if(size!=7)error=1;
  else{
   /* common_v01: u16 byte count, message ID is the bit index. */
   static const uint8_t messages[]={0x10,7,0,5,0,0,0,0,0xc0,3};
   copy_bytes(reply+used,messages,sizeof(messages));used+=sizeof(messages);
  }
 }else if(msg==0x1f){
  uint64_t target;
  if(size!=12 || !exact(p,size,1,2,&target))error=1;
  else if(target<0x1e || target>0x21)error=94;
  else{
   const uint8_t masks[]={target==0x20?7:0,target==0x1e?1:target==0x1f?7:0,target==0x20?3:0};
   for(unsigned i=0;i<3;i++){
    reply[used++]=(uint8_t)(0x10+i);reply[used++]=masks[i]?2:1;reply[used++]=0;
    reply[used++]=masks[i]?1:0;if(masks[i])reply[used++]=masks[i];
   }
  }
 }else if(msg==0x20){
  if(!ims_rtp_client_read(p,size,&client))error=1;
  else{
   id=ims_rtp_reserve(&client,&replay);
   if(id<IMS_RTP_APPS){
    generation=ims_rtp_apps[id].generation;
    if(replay && !ims_rtp_apps[id].ready)error=19;
   }
  }
 }else if(msg==0x21){
  uint64_t target;
  if(size!=11 || !exact(p,size,1,1,&target) || target>=IMS_RTP_APPS)error=1;
  else if(!ims_rtp_apps[target].ready ||
          ims_rtp_apps[target].client.node!=node || ims_rtp_apps[target].client.port!=port)error=9;
  else{
   id=(unsigned)target;
   ims_rtp_apps[id]=(struct ims_rtp_application){0};
  }
 }else error=94;

 put16(reply+1,le16(p+1));put16(reply+3,msg);put16(reply+5,used-7);
 reply[7]=2;put16(reply+8,4);put16(reply+10,error?1:0);put16(reply+12,error);
 int sent=S->ops->send(host,node,port,reply,used);
 if(msg==0x20 && !error){
  struct ims_rtp_application *app=id<IMS_RTP_APPS?&ims_rtp_apps[id]:NULL;
  if(app && generation!=app->generation)return;
  if(sent || LOAD(&ims_rtp_host)!=host || LOAD(&S->stop) || LOAD(&S->panic)){
   if(app && !replay)*app=(struct ims_rtp_application){0};
  }else{
   if(app)app->ready=true;
   int indicated=ims_rtp_registered(host,&client,id);
   if(indicated && app && generation==app->generation && !replay)*app=(struct ims_rtp_application){0};
   static unsigned completions;
   if(++completions<=12)
    log_line("ims-rtp: application id=%u status=%u replay=%u sub_present=%u data_present=%u ind_error=%u\n",
      id,app?0u:3u,(unsigned)replay,(unsigned)(client.subscription!=0xdeadbeefu),
      (unsigned)(client.cookie!=0xdeadbeefu),(unsigned)indicated);
  }
 }
 /* Keep a distinct sample for initialization even after a query flood. */
 static unsigned reports[4];
 unsigned kind=sent?3:msg==0x20?2:error?1:0;
 if(__atomic_fetch_add(&reports[kind],1,__ATOMIC_RELAXED)<4)
  log_line("ims-rtp: msg=%04x bytes=%u error=%u send_error=%u\n",
           msg,(unsigned)size,error,(unsigned)sent);
}

/* The baseband worker owns open and close. GLINK serializes callbacks
 * with close and may deliver a request as soon as we publish the port. */
static void ims_rtp_stop(void){
 struct qrtr_port *host=__atomic_exchange_n(&ims_rtp_host,NULL,__ATOMIC_ACQ_REL);
 if(host)S->ops->close(host);
 ims_rtp_disconnect(NULL,0xffffffffu,0);
}
static void ims_rtp_init(void){
 void *gl=LOAD(&modem_gl);
 if(!gl || !S->ops || LOAD(&ims_rtp_host) || LOAD(&S->stop) || LOAD(&S->panic))return;
 struct qrtr_port *host=S->ops->open(ims_rtp_rx,NULL,NULL);
 if(!host){log_line("ims-rtp: port unavailable\n");return;}
 STORE(&ims_rtp_host,host);
 int error=mi8_glink_qrtr_on_disconnect(host,ims_rtp_disconnect);
 if(!error)error=mi8_glink_qrtr_publish(gl,host,40,1,0);
 if(error)ims_rtp_stop();
 log_line("ims-rtp: application endpoint publish error=%u\n",(unsigned)error);
}
