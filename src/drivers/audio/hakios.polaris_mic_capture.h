/* WCD9340 ADC3 -> DEC7 -> SLIM TX7 / shared channel 135 capture.
 * The handset's vendor static overlay selects analog ADC3/ADC1 and overrides
 * the generic mixer's DMIC configuration. The format
 * and message layouts are from WCD934x, SLIMbus and Q6 ASM/ADM interfaces. */
#include <kern/locks.h>
extern lck_mtx_t hakios_rsc_lock;
static struct {
 struct mi8_pcm_memory memory;
 uint32_t handle,copp,ready,sizes[8],offsets[8],errors,done;
 bool listening,shared,voted,port,stream,mapped,adm,mem;
 uint32_t old_clock;uint64_t frames,squares,unchanged;unsigned peak;
 uint64_t started;bool unmuted,settled;
} pc;
static bool pm_dma_unsafe;
static bool pm_capture_event(const void *data,size_t length)
{
 const uint8_t *p=data;if(length<20)return false;
 uint32_t token=read32(p+12),op=read32(p+16);unsigned slot=token&7;
 if(!pc.listening || (token&0xfffffff8u)!=0x40000000u || p[4]!=7 || pm_u16(p+10)!=0x201)return false;
 unsigned hl=(p[0]>>4)*4;
 if((p[0]&15)!=1 || hl<20 || hl>length || pm_u16(p+2)!=length || p[5]!=4 || p[9]!=5 || pm_u16(p+6)!=0x201)return false;
 if(op==0x10d9a && length>=hl+24){
  pc.sizes[slot]=read32(p+hl+16);pc.offsets[slot]=read32(p+hl+20);
  uint64_t address=read32(p+hl+4)|((uint64_t)read32(p+hl+8)<<32);
  if(read32(p+hl) || address!=pc.memory.address+slot*4096 || read32(p+hl+12)!=pc.handle ||
     pc.sizes[slot]>1920 || pc.offsets[slot]>4096-pc.sizes[slot])pc.errors++;
  pc.done++;pc.ready|=1u<<slot;return true;
 }
 if(op==BASIC_REPLY){pc.errors++;pc.ready|=1u<<slot;return true;}
 return false;
}
static bool pm_codec_write(unsigned reg,uint8_t value)
{
 uint8_t back=0;bool ok=pm_codec_page(reg) && pm_reg_write_raw(pm.pgd,0x800|(reg&255),value) && pm_codec_read(reg,&back) && back==value;
 if(!ok)TELL((*pm.session),"mic-polaris: codec write failed reg=%#x wanted=%#x read=%#x\n",reg,value,back);
 return ok;
}
static bool pm_bits(unsigned reg,unsigned mask,unsigned value)
{uint8_t old;return pm_codec_read(reg,&old) && pm_codec_write(reg,(uint8_t)((old&~mask)|(value&mask)));}
static bool pm_ifd_write(unsigned reg,uint8_t value)
{
 uint8_t back=0;
 bool ok=reg<0x400 && pm_reg_write_raw(pm.ifd,0x800,0) && pm_reg_write_raw(pm.ifd,0x800+reg,value) &&
  pm_reg_read_raw(pm.ifd,0x800+reg,&back) && back==value;
 if(!ok)TELL((*pm.session),"mic-polaris: IFD write failed reg=%#x wanted=%#x back=%#x\n",reg,value,back);
 return ok;
}
static uint32_t pm_clock_address;
static vm_offset_t pm_rsc;
extern bool polaris_dsp_mic_maps(vm_offset_t *,vm_offset_t *);
static uint32_t pm_rr(vm_offset_t at){return *(volatile uint32_t *)at;}
static void pm_rw(vm_offset_t at,uint32_t v){*(volatile uint32_t *)at=v;__asm__ volatile("dsb sy":::"memory");}
static bool pm_clock_command(bool write,uint32_t *value)
{
 if(!pm_clock_address){
  struct slave {uint16_t id,header,data,count,version,reserved[3];};
  struct db {uint32_t version;uint8_t magic[4];struct slave slave[8];uint32_t checksum,reserved;uint8_t data[];};
  struct entry {char id[8];uint32_t priority[2],address;uint16_t length,offset;};
  vm_offset_t database=0;if(!polaris_dsp_mic_maps(&database,&pm_rsc))return false;
  const volatile struct db *db=(const volatile void *)database;
  if(!db || db->magic[0]!=0xdb || db->magic[1]!=0x30 || db->magic[2]!=3 || db->magic[3]!=12)return false;
  for(unsigned s=0;s<8;s++){
   unsigned count=db->slave[s].count,offset=db->slave[s].header;
   if(!db->slave[s].id || count>512 || (offset&3) || sizeof(*db)+offset+count*sizeof(struct entry)>0x20000)continue;
   const volatile struct entry *e=(const volatile void *)(db->data+offset);
   for(unsigned j=0;j<count;j++){
    bool match=true;for(unsigned k=0;k<8;k++)if(e[j].id[k]!="lnbclka2"[k])match=false;
    if(match)pm_clock_address=e[j].address+4;
   }
  }
  if(!pm_clock_address)return false;
  TELL((*pm.session),"mic-polaris: LN_BB_CLK2 enable address=%#x\n",pm_clock_address);
 }
 if(!pm_rsc || *value>1)return false;
 vm_offset_t t=pm_rsc+0xd00+672;
 lck_mtx_lock(&hakios_rsc_lock);
 if(pm_rr(t+0x18)!=1 || pm_rr(t+0x14) || pm_rr(t+0x1c) || (pm_rr(pm_rsc+0xd04)&2)){lck_mtx_unlock(&hakios_rsc_lock);return false;}
 uint32_t msg=pm_rr(t+0x30),addr=pm_rr(t+0x34),old=pm_rr(t+0x38),wait=pm_rr(t+0x10);
 pm_rw(t+0x30,write?0x10108:0x108);pm_rw(t+0x34,pm_clock_address);pm_rw(t+0x38,write?*value:0);
 pm_rw(t+0x10,1);pm_rw(t+0x1c,1);pm_rw(t+0x14,1u<<16);(void)pm_rr(t+0x14);pm_rw(t+0x14,(1u<<16)|(1u<<24));
 uint64_t end=time_us(pm.session)+5000;bool idle=false;
 do{idle=(pm_rr(t+0x18)&1)!=0;}while(!idle && time_us(pm.session)<end);
 uint32_t status=pm_rr(t+0x3c),response=idle?pm_rr(t+0x40):0;
 bool ok=idle && (status&0x10100)==0x10100;
 if(ok && !write)*value=response&1;
 if(idle){
  pm_rw(t+0x14,1u<<16);(void)pm_rr(t+0x14);pm_rw(t+0x14,0);(void)pm_rr(t+0x14);pm_rw(t+0x1c,0);pm_rw(pm_rsc+0xd08,2);
  pm_rw(t+0x10,wait);pm_rw(t+0x30,msg);pm_rw(t+0x34,addr);pm_rw(t+0x38,old);
 }
 lck_mtx_unlock(&hakios_rsc_lock);
 TELL((*pm.session),"mic-polaris: MCLK write=%u value=%u status=%#x ok=%u\n",write,*value,status,ok);
 return ok;
}
/* Shared capture gain for every /dev/hakios-mic client (HAL and Camera).
 * WCD9340 DEC7 is a signed 1 dB register: 0x0c is +12 dB, not the
 * ALSA control's offset value (84 represents 0 dB in mixer XML).
 * Keep ADC3/bias/startup sequencing unchanged; register writes are read back. */
#define PM_CAPTURE_GAIN_DB 12
_Static_assert(PM_CAPTURE_GAIN_DB >= 0 && PM_CAPTURE_GAIN_DB <= 12, "capture gain range");
static bool pm_codec_start(void)
{
 if(!pm_codec_write(9,1) || !pm_codec_write(0x71b,0x19) || !pm_codec_write(0x71c,0x15))return false;
 pm.session->io->sleep_us(pm.session->io->ctx,1000);
 if(!pm_codec_write(0x11,5) || !pm_codec_write(0x11,7) || !pm_codec_write(9,3) || !pm_codec_write(9,7) || !pm_codec_write(0x11,3) ||
    !pm_bits(3,7,5) || !pm_bits(0x601,0xc0,0xc0))return false;
 pm.session->io->sleep_us(pm.session->io->ctx,1000);
 if(!pm_bits(0x601,0x60,0) || !pm_bits(0x711,0xb3,0x91) || !pm_bits(0xd42,1,1) || !pm_bits(0xd41,1,1) ||
    !pm_bits(2,11,0) || !pm_bits(0x603,0x80,0x80) || !pm_bits(0x21b,0x80,0) || !pm_bits(0x803b,12,0) || !pm_bits(0xd82,3,3))return false;
 /* ADC3: handset overlay gain 5, MIC BIAS3 2700 mV from recovery DT.
  * Hold and mute during startup; the owner releases them at 200/300 ms. */
 if(!pm_bits(0xd29,0x3f,3) || !pm_bits(0xd25,0x0c,4) || !pm_bits(0xaa2,0xe0,0x40) ||
    !pm_bits(0xd3b,0xc0,0x80) || !pm_bits(0xaa3,1,0) || !pm_bits(0xaa1,0x3f,0x34) || !pm_codec_write(0xaa4,PM_CAPTURE_GAIN_DB) ||
    !pm_bits(0x625,0xff,0x62) || !pm_bits(0x611,0x40,0x40) || !pm_bits(0x610,0x9f,0x85))return false;
 uint8_t adc=0,bias=0;pm_codec_read(0x610,&adc);pm_codec_read(0x625,&bias);
 TELL((*pm.session),"mic-polaris: codec AMIC3 configured ADC3=%#x MIC_BIAS3=%#x gain=+%u dB\n",adc,bias,PM_CAPTURE_GAIN_DB);
 return pm_ifd_write(0x11c,0x80) && pm_ifd_write(0x11d,0) && pm_ifd_write(0x57,5);
}
static bool pm_ack(unsigned mc,uint8_t *p,unsigned n,unsigned tid)
{
 bool ok=pm_send(2,mc,255,p,n) && pm_reply(0x25,tid) && pm.received_bytes>=5 && (pm.received[4]&0x20);
 TELL((*pm.session),"mic-polaris: SLIM command=%#x ACK=%u value=%#x\n",mc,ok,pm.received[4]);return ok;
}
static bool pm_bus_start(void)
{
 uint8_t connect[]={pm.pgd,7,135,++pm.tid};if(!pm_ack(0x2c,connect,sizeof(connect),pm.tid))return false;
 uint8_t define[]={(uint8_t)(pm.pgd&31),0x24,0x20,0x83,++pm.tid,135};if(!pm_ack(0x21,define,sizeof(define),pm.tid))return false;
 uint8_t reconfig[]={++pm.tid,pm.pgd};return pm_ack(0x24,reconfig,sizeof(reconfig),pm.tid);
}
static bool pm_bus_stop(void)
{
 uint8_t remove[]={(uint8_t)((pm.pgd&31)|0x80),++pm.tid,135};bool ok=pm_ack(0x23,remove,sizeof(remove),pm.tid);
 uint8_t reconfig[]={++pm.tid,pm.pgd};ok=pm_ack(0x24,reconfig,sizeof(reconfig),pm.tid)&&ok;
 uint8_t disconnect[]={pm.pgd,7,++pm.tid};return pm_ack(0x2e,disconnect,sizeof(disconnect),pm.tid)&&ok;
}
static bool pm_apr(unsigned svc,unsigned local,unsigned remote,uint32_t op,const uint8_t *data,unsigned size,uint32_t rsp,unsigned min,unsigned max,struct mi8_apr_pending *answer)
{
 uint8_t packet[160];size_t bytes;bool sent=false;uint32_t token=++pm.session->token;
 if(mi8_apr_encode_service(svc,local,remote,token,op,data,size,packet,sizeof(packet),&bytes) ||
    mi8_apr_expect(answer,svc,local,remote,token,op,rsp,min,max))return false;
 int error=service_request(pm.session,packet,bytes,answer,false,&sent);
 bool ok=!error && answer->done && (rsp!=BASIC_REPLY || !answer->dsp_status);
 TELL((*pm.session),"mic-polaris: APR op=%#x ok=%u errno=%d dsp=%#x bytes=%u\n",op,ok,error,answer->dsp_status,(unsigned)answer->payload_length);
 return ok;
}
static bool pm_basic(unsigned svc,unsigned port,uint32_t op,const uint8_t *data,unsigned size)
{struct mi8_apr_pending answer;return pm_apr(svc,port,port,op,data,size,BASIC_REPLY,8,8,&answer);}
extern bool polaris_mic_dma_view(void **,uint64_t *);
extern void polaris_mic_dma_cache(size_t,size_t);
static void pm_ring_put(const int16_t *,unsigned);
static void pm_buffer_cache(size_t at,size_t size)
{if(pc.shared)polaris_mic_dma_cache(at,size);else pcm_cache(pm.session,at,size);}
static bool pm_read_queue(unsigned slot)
{
 uint8_t p[20]={0},packet[40];size_t bytes;
 memset((uint8_t *)pc.memory.buffer+slot*4096,0x5a,4096);pm_buffer_cache(slot*4096,4096);
 uint64_t address=pc.memory.address+slot*4096;write32(p,(uint32_t)address);write32(p+4,address>>32);write32(p+8,pc.handle);write32(p+12,1920);write32(p+16,pc.done);
 return !mi8_apr_encode_service(7,0x201,0x201,0x40000000u|slot,0x10dac,p,sizeof(p),packet,sizeof(packet),&bytes) && !slpi_glink_raw_send(pm.session->link,packet,bytes,100);
}
static bool pm_capture_start(bool shared)
{
 memset(&pc,0,sizeof(pc));pc.shared=shared;pm.quiet=true;
 uint32_t on=1;
 bool okay=pm_clock_command(false,&pc.old_clock) && (pc.voted=pm_clock_command(true,&on));
 if(okay)okay=pm_codec_start();
 if(okay)okay=pm_bus_start();
 uint8_t p[64]={0};struct mi8_apr_pending answer;
 if(okay){
  /* AFE SET_PARAM_V2: SLIMbus device 1, shared channel 135, S16 mono 48k. */
  p[0]=1;p[1]=0x40;p[2]=36;write32(p+16,0x1020c);write32(p+20,0x10212);p[24]=24;
  write32(p+28,1);p[34]=16;p[38]=1;p[40]=135;write32(p+48,48000);
  okay=pm_basic(4,0,0x100ef,p,52);
 }
 if(okay){uint8_t start[]={1,0x40,0,0};pc.port=okay=pm_basic(4,0,0x100e5,start,4);}
 if(okay)pc.mem=okay=(shared?polaris_mic_dma_view(&pc.memory.buffer,&pc.memory.address):pcm_begin(pm.session,&pc.memory));
 if(okay){
  memset(p,0,sizeof(p));p[0]=3;p[2]=1;write32(p+8,(uint32_t)pc.memory.address);write32(p+12,pc.memory.address>>32);write32(p+16,32768);
  pc.mapped=okay=pm_apr(7,0,0,0x10d92,p,20,0x10d93,4,4,&answer);if(pc.mapped)pc.handle=read32(answer.payload);
 }
 if(okay){memset(p,0,sizeof(p));write32(p+8,0x10c68);write32(p+12,0x10da5);p[16]=16;pc.stream=okay=pm_basic(7,0x201,0x10db4,p,20);}
 if(okay){
  memset(p,0,sizeof(p));write32(p,0x10da3);write32(p+4,28);write32(p+12,20);p[16]=1;p[18]=16;write32(p+20,48000);p[24]=1;p[28]=3;
  okay=pm_basic(7,0x201,0x10c10,p,36);
 }
 if(okay){
  memset(p,0,sizeof(p));p[2]=2;p[4]=1;p[5]=0x40;p[6]=p[7]=255;write32(p+8,0x10312);p[12]=1;p[14]=16;write32(p+16,48000);p[20]=3;
  pc.adm=okay=pm_apr(8,0x4001,0x4001,0x10326,p,28,0x10329,8,8,&answer);if(pc.adm){pc.copp=read32(answer.payload+4)&65535;okay=read32(answer.payload)==0;}
 }
 if(okay){memset(p,0,sizeof(p));write32(p,1);write32(p+4,1);p[8]=2;p[10]=1;p[12]=pc.copp;p[13]=pc.copp>>8;okay=pm_basic(8,0,0x10325,p,16);}
 if(okay){memset(p,0,12);okay=pm_basic(7,0x201,0x10daa,p,12);}
 if(okay){pc.listening=true;pc.started=time_us(pm.session);for(unsigned s=0;s<8;s++)if(!pm_read_queue(s))okay=false;}
 return okay;
}
static bool pm_capture_poll(void)
{
 if(!pc.listening)return false;
 uint64_t elapsed=time_us(pm.session)-pc.started;
 if(!pc.unmuted && elapsed>=200000){if(!pm_bits(0xaa1,0x10,0))return false;pc.unmuted=true;}
 if(!pc.settled && elapsed>=300000){
  if(!pm_bits(0x611,0x40,0) || !pm_bits(0xaa2,0x60,0) || !pm_bits(0xaa9,2,2))return false;
  pm.session->io->sleep_us(pm.session->io->ctx,1000);if(!pm_bits(0xaa9,2,0))return false;pc.settled=true;
 }
 slpi_glink_poll_once(pm.session->link);
 for(unsigned s=0;s<8;s++)if(pc.ready&(1u<<s)){
  pc.ready&=~(1u<<s);unsigned bytes=pc.sizes[s],offset=pc.offsets[s];
  if(bytes>1920 || offset>4096-bytes || pc.errors)return false;
  pm_buffer_cache(s*4096,4096);
  const int16_t *samples=(const int16_t *)((const uint8_t *)pc.memory.buffer+s*4096+offset);
  for(unsigned i=0;i<bytes/2;i++){int v=samples[i];unsigned a=v<0?(unsigned)-v:(unsigned)v;if(a>pc.peak)pc.peak=a;pc.squares+=(int64_t)v*v;pc.unchanged+=v==0x5a5a;}
  pc.frames+=bytes/2;if(pc.shared)pm_ring_put(samples,bytes/2);
  if(!pm_read_queue(s))return false;
 }
 return true;
}
static void pm_capture_report(bool okay)
{
 TELL((*pm.session),"mic-polaris: CAPTURE okay=%u frames=%llu completions=%u errors=%u peak=%u sum-squares=%llu unchanged=%llu\n",okay,pc.frames,pc.done,pc.errors,pc.peak,pc.squares,pc.unchanged);
}
static bool pm_capture_stop(void)
{
 bool clean=true;uint8_t p[4];struct mi8_apr_pending answer;
 if(pc.stream)clean=pm_basic(7,0x201,0x10bcd,NULL,0)&&clean;
 pc.listening=false;
 if(pc.adm)clean=pm_apr(8,0x4001,pc.copp,0x10327,NULL,0,BASIC_REPLY,8,8,&answer)&&clean;
 if(pc.port){const uint8_t stop[]={1,0x40,0,0};clean=pm_basic(4,0,0x100e6,stop,4)&&clean;}
 if(pc.mapped){write32(p,pc.handle);clean=pm_basic(7,0,0x10d94,p,4)&&clean;}
 if(pc.mem && !pc.shared)clean=pcm_end(pm.session,clean)&&clean;
 clean=pm_bus_stop()&&clean;
 (void)pm_bits(0xaa1,0x30,0x10);(void)pm_bits(0x610,0x80,0);(void)pm_bits(0x625,0xc0,0);(void)pm_ifd_write(0x57,0);
 if(pc.voted)clean=pm_clock_command(true,&pc.old_clock)&&clean;
 if(!clean && pc.shared)pm_dma_unsafe=true;
 pc.mem=pc.port=pc.stream=pc.mapped=pc.adm=pc.voted=false;pm.quiet=false;
 TELL((*pm.session),"mic-polaris: capture cleanup=%u\n",clean);
 return clean;
}
static void pm_capture_diagnostic(void)
{
 bool okay=pm_capture_start(false);uint64_t end=time_us(pm.session)+3000000;
 while(okay && time_us(pm.session)<end && still_alive(pm.session)){
  okay=pm_capture_poll();pm.session->io->sleep_us(pm.session->io->ctx,1000);
 }
 pm_capture_report(okay);(void)pm_capture_stop();
}
