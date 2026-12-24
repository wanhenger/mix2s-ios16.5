/* MIX 2S WCD9340/SLIMbus control bring-up. Included by the APR owner so
 * IPCRTR and APR share one GLINK FIFO and one gate. Protocol definitions:
 * Linux qcom-ngd-ctrl.c, slim-msm-ngd.c and the handset's recovery DT.
 * mic_polaris=1 runs a bounded capture diagnostic. mic_polaris=2 publishes
 * the input device and powers the analog path only while Darwin records. */
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
static struct {
 struct audio_session *session;
 const struct hakios_qrtr_ops *ops;
 struct hakios_qrtr_port *port;
 uint32_t node,server,sequence,tx,message,result;
 bool reply;
 vm_offset_t ngd;
 uint8_t received[40];unsigned received_bytes;
 uint8_t pgd,ifd,tid,page;bool page_valid;
 bool quiet;
 unsigned mode;bool identified,device,hw_on;
 vm_offset_t reset;uint32_t reset_cfg,reset_io,ngd_cfg,ngd_irq,ngd_rx;
} pm;
static uint16_t pm_u16(const uint8_t *p){return p[0]|(uint16_t)p[1]<<8;}
static void pm_rx(void *ctx,uint32_t node,uint32_t port,const void *data,size_t size)
{
 (void)ctx;const uint8_t *p=data;
 if(node!=pm.node || port!=pm.server || size<7 || p[0]!=2 ||
    pm_u16(p+1)!=pm.tx || pm_u16(p+3)!=pm.message || pm_u16(p+5)!=size-7)return;
 for(size_t at=7;size-at>=3;){
  unsigned n=pm_u16(p+at+1);if(n>size-at-3)return;
  if(p[at]==2 && n==4){pm.result=read32(p+at+3);pm.reply=true;return;}at+=3+n;
 }
}
static void pm_server(void *ctx,bool up,uint32_t svc,uint32_t ver,uint32_t inst,uint32_t node,uint32_t port)
{
 (void)ctx;if(svc!=769 || ver!=1 || inst)return;
 if(up){pm.node=node;pm.server=port;}else if(node==pm.node && port==pm.server)pm.server=0;
}
static bool pm_request(unsigned msg,unsigned value,unsigned optional)
{
 uint8_t p[21]={0};pm.tx=++pm.sequence;pm.message=msg;pm.reply=false;pm.result=UINT32_MAX;
 p[1]=(uint8_t)pm.tx;p[2]=(uint8_t)(pm.tx>>8);p[3]=msg;p[4]=msg>>8;p[5]=14;
 p[7]=1;p[8]=4;write32(p+10,value);p[14]=16;p[15]=4;write32(p+17,optional);
 int error=pm.ops->send(pm.port,pm.node,pm.server,p,sizeof(p));
 uint64_t end=time_us(pm.session)+2000000;
 while(!error && !pm.reply && time_us(pm.session)<end && still_alive(pm.session)){
  slpi_glink_poll_once(pm.session->router);pm.session->io->sleep_us(pm.session->io->ctx,1000);
 }
 TELL((*pm.session),"mic-polaris: QMI msg=%#x value=%u reply=%u result=%#x send=%d\n",msg,value,pm.reply,pm.result,error);
 return !error && pm.reply && !pm.result;
}
static uint32_t pm_read(unsigned reg){return *(volatile uint32_t *)(pm.ngd+reg);}
static void pm_write(unsigned reg,uint32_t value)
{*(volatile uint32_t *)(pm.ngd+reg)=value;__asm__ volatile("dsb sy":::"memory");}
static bool pm_receive(void)
{
 if(!(pm_read(0x14)&0x40000000))return false;
 uint32_t word=pm_read(0x70);unsigned len=word&31;
 pm.received_bytes=len;memcpy(pm.received,&word,4);
 if(len>3 && len<=31)for(unsigned i=4;i<len;i+=4){word=pm_read(0x70+i);memcpy(pm.received+i,&word,4);}
 pm_write(0x18,0x40000000);
 if(!pm.quiet)TELL((*pm.session),"mic-polaris: SLIM RX len=%u mt=%u mc=%#x bytes=%02x/%02x/%02x/%02x/%02x/%02x/%02x/%02x\n",len,pm.received[0]>>5,pm.received[1],pm.received[2],pm.received[3],pm.received[4],pm.received[5],pm.received[6],pm.received[7],pm.received[8],pm.received[9]);
 return len>=3 && len<=31;
}
static bool pm_send(unsigned mt,unsigned mc,unsigned la,const uint8_t *data,unsigned bytes)
{
 uint8_t p[40]={0};if(bytes>28)return false;
 p[0]=(uint8_t)(bytes+3)|(mt<<5);p[1]=mc;p[2]=la;memcpy(p+3,data,bytes);
 pm_write(0x18,0xbe000000);
 /* NGD's non-DMA register window consumes words in ascending order. */
 for(unsigned i=0;i<bytes+3;i+=4){uint32_t word;memcpy(&word,p+i,4);pm_write(0x30+i,word);}
 uint64_t end=time_us(pm.session)+100000;
 uint32_t status=0;
 while(time_us(pm.session)<end){status=pm_read(0x14);if(status&0xbe000000)break;pm.session->io->sleep_us(pm.session->io->ctx,50);}
 pm_write(0x18,status&0xbe000000);
 if(!pm.quiet || (status&0xbe000000)!=0x80000000)TELL((*pm.session),"mic-polaris: SLIM TX mt=%u mc=%#x len=%u status=%#x\n",mt,mc,bytes+3,status);
 return (status&0xbe000000)==0x80000000;
}
static bool pm_reply(unsigned mc,unsigned tid)
{
 uint64_t end=time_us(pm.session)+100000;
 while(time_us(pm.session)<end){
  if(pm_receive() && pm.received[1]==mc && pm.received_bytes>=4 && pm.received[3]==tid)return true;
  pm.session->io->sleep_us(pm.session->io->ctx,50);
 }
 return false;
}
static uint8_t pm_address(unsigned device)
{
 uint8_t q[]={++pm.tid,0,(uint8_t)device,0x50,2,0x17,2};
 if(!pm_send(2,13,255,q,sizeof(q)) || !pm_reply(14,pm.tid) || pm.received_bytes!=11)return 0;
 if(memcmp(pm.received+4,q+1,6))return 0;
 return pm.received[10];
}
static bool pm_reg_write_raw(uint8_t la,unsigned reg,uint8_t value)
{
 unsigned ec=(reg<<4)|8;
 const uint8_t q[]={(uint8_t)ec,(uint8_t)(ec>>8),value};
 return pm_send(0,0x68,la,q,sizeof(q));
}
static bool pm_reg_read_raw(uint8_t la,unsigned reg,uint8_t *value)
{
 unsigned ec=(reg<<4)|8;
 const uint8_t q[]={++pm.tid,(uint8_t)ec,(uint8_t)(ec>>8)};
 if(!pm_send(0,0x60,la,q,sizeof(q)) || !pm_reply(0x64,pm.tid) || pm.received_bytes!=5)return false;
 *value=pm.received[4];return true;
}
static bool pm_codec_page(unsigned reg)
{
 unsigned page=reg>>8;
 if(pm.page_valid && pm.page==page)return true;
 if(!pm_reg_write_raw(pm.pgd,0x800,(uint8_t)page))return false;
 pm.page=(uint8_t)page;pm.page_valid=true;return true;
}
static bool pm_codec_read(unsigned reg,uint8_t *value)
{return pm_codec_page(reg) && pm_reg_read_raw(pm.pgd,0x800|(reg&255),value);}
#include "hakios.polaris_mic_capture.h"
#include "hakios.polaris_mic_device.h"
static void polaris_mic_probe(struct audio_session *session)
{
 unsigned enabled=0;if(!PE_parse_boot_argn("mic_polaris",&enabled,sizeof(enabled)) || !enabled)return;
 memset(&pm,0,sizeof(pm));pm.mode=enabled;pm.session=session;pm.ops=slpi_glink_qrtr_ops(session->router);
 if(!pm.ops)return;
 pm.port=pm.ops->open(pm_rx,pm_server,NULL);if(!pm.port)return;
 pm.ops->lookup(pm.port,769,1,0);
 uint64_t end=time_us(session)+5000000;
 while(!pm.server && time_us(session)<end && still_alive(session)){
  slpi_glink_poll_once(session->router);session->io->sleep_us(session->io->ctx,1000);
 }
 TELL((*session),"mic-polaris: SLIMbus service node=%u port=%u\n",pm.node,pm.server);
 bool powered=false;
 if(pm.server && pm_request(0x20,0,2) && (powered=pm_request(0x21,2,1))){
  vm_offset_t base=ml_io_map(0x171c0000,0x3000);
  if(base){
   uint32_t ver=*(volatile uint32_t *)base;pm.ngd=base+((ver>>16)?0x1000:0x800);
   TELL((*session),"mic-polaris: NGD version=%#x cfg=%#x status=%#x irq=%#x\n",ver,pm_read(0),pm_read(4),pm_read(0x14));
   uint32_t cfg=pm_read(0),interrupts=pm_read(0x10),rx=pm_read(8);
   pm.ngd_cfg=cfg;pm.ngd_irq=interrupts;pm.ngd_rx=rx;
   pm_write(0x10,0xfe000000);pm_write(8,rx|0x10000);pm_write(0,1);
   end=time_us(session)+1000000;
   while(time_us(session)<end){
    if(pm_receive() && (pm.received[0]>>5)==6 && pm.received[1]==0){
     const uint8_t sat[]={0xd9,0xc5,1,1};pm_send(6,1,255,sat,sizeof(sat));break;
    }
    session->io->sleep_us(session->io->ctx,1000);
   }
   vm_offset_t reset=ml_io_map(0x03940000,0x1000);
   pm.reset=reset;
   if(reset){
    uint32_t saved_cfg=*(volatile uint32_t *)reset,saved_io=*(volatile uint32_t *)(reset+4);
    pm.reset_cfg=saved_cfg;pm.reset_io=saved_io;
    TELL((*session),"mic-polaris: codec reset64 cfg=%#x io=%#x\n",saved_cfg,saved_io);
    *(volatile uint32_t *)(reset+4)=0;*(volatile uint32_t *)reset=0x2c1;__asm__ volatile("dsb sy":::"memory");
    session->io->sleep_us(session->io->ctx,20000);
    *(volatile uint32_t *)(reset+4)=2;__asm__ volatile("dsb sy":::"memory");
    session->io->sleep_us(session->io->ctx,20000);
    for(unsigned i=0;i<5 && !pm.pgd;i++){pm.pgd=pm_address(1);if(!pm.pgd)session->io->sleep_us(session->io->ctx,20000);}
    pm.ifd=pm_address(0);
    TELL((*session),"mic-polaris: codec PGD=%#x IFD=%#x\n",pm.pgd,pm.ifd);
    if(pm.pgd){
     uint8_t id[4]={0};bool okay=true;
     for(unsigned i=0;i<4;i++)if(!pm_codec_read(0x21+i,id+i))okay=false;
     TELL((*session),"mic-polaris: WCD9340 ID read=%u bytes=%02x/%02x/%02x/%02x\n",okay,id[0],id[1],id[2],id[3]);
     pm.identified=okay && id[2]==8 && id[3]==1;
     if(pm.identified && enabled==1)pm_capture_diagnostic();
    }
    *(volatile uint32_t *)(reset+4)=saved_io&2;*(volatile uint32_t *)reset=saved_cfg;__asm__ volatile("dsb sy":::"memory");
   }
   TELL((*session),"mic-polaris: NGD final cfg=%#x status=%#x irq=%#x\n",pm_read(0),pm_read(4),pm_read(0x14));
   pm_write(0,cfg);pm_write(8,rx);pm_write(0x10,interrupts);
  }
 }
 if(powered)pm_request(0x21,1,1);
 if(enabled>=2 && pm.identified)pm_device_register();
 if(!pm.device){pm.ops->close(pm.port);pm.port=NULL;}
 TELL((*session),"mic-polaris: control probe ended; Darwin input=%u\n",pm.device);
}
