/* Darwin input endpoint. Only the APR owner touches hardware and DSP queues;
 * open/close request transitions, and the HAL reads a bounded PCM ring. */
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/uio.h>
#include <sys/systm.h>
static LCK_GRP_DECLARE(pm_ring_group,"polaris-microphone");
static LCK_MTX_DECLARE(pm_ring_lock,&pm_ring_group);
#define PM_RING_FRAMES 16384u
static int16_t pm_ring[PM_RING_FRAMES];
static uint64_t pm_written,pm_read_at,pm_skipped;
static unsigned pm_wants,pm_input_error;
static bool pm_attempted,pm_primed;
static void pm_ring_put(const int16_t *samples,unsigned count)
{
 lck_mtx_lock(&pm_ring_lock);
 for(unsigned i=0;i<count;i++)pm_ring[(pm_written+i)%PM_RING_FRAMES]=samples[i];
 pm_written+=count;
 if(pm_written-pm_read_at>4800){pm_skipped+=pm_written-pm_read_at-1920;pm_read_at=pm_written-1920;}
 lck_mtx_unlock(&pm_ring_lock);
}
static int pm_dev_read(__unused dev_t dev,struct uio *uio,__unused int flags)
{
 if(__atomic_load_n(&pm_input_error,__ATOMIC_ACQUIRE))return EIO;
 int16_t copy[1024];unsigned n=0;
 lck_mtx_lock(&pm_ring_lock);
 uint64_t available=pm_written-pm_read_at;
 if(!pm_primed && available>=1920)pm_primed=true;
 if(pm_primed){
  uint64_t want=(uint64_t)uio_resid(uio)/2;if(want>1024)want=1024;if(want>available)want=available;
  n=(unsigned)want;for(unsigned i=0;i<n;i++)copy[i]=pm_ring[(pm_read_at+i)%PM_RING_FRAMES];pm_read_at+=n;
  if(!n)pm_primed=false;
 }
 lck_mtx_unlock(&pm_ring_lock);
 return n?uiomove((caddr_t)copy,(int)(n*2),uio):0;
}
static int pm_dev_open(__unused dev_t dev,__unused int flags,__unused int type,__unused struct proc *p)
{
 if(!pm.device)return ENXIO;
 unsigned expected=0;if(!__atomic_compare_exchange_n(&pm_wants,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return EBUSY;
 lck_mtx_lock(&pm_ring_lock);pm_written=pm_read_at=pm_skipped=0;pm_primed=false;lck_mtx_unlock(&pm_ring_lock);
 __atomic_store_n(&pm_input_error,0,__ATOMIC_RELEASE);return 0;
}
static int pm_dev_close(__unused dev_t dev,__unused int flags,__unused int type,__unused struct proc *p)
{__atomic_store_n(&pm_wants,0,__ATOMIC_RELEASE);return 0;}
static const struct cdevsw pm_cdevsw={.d_open=pm_dev_open,.d_close=pm_dev_close,.d_read=pm_dev_read,.d_write=eno_rdwrt,
 .d_ioctl=eno_ioctl,.d_stop=eno_stop,.d_reset=eno_reset,.d_select=eno_select,.d_mmap=eno_mmap,.d_strategy=eno_strat,.d_type=0};
static void pm_device_register(void)
{
 int major=cdevsw_add(-1,&pm_cdevsw);
 if(major>=0 && devfs_make_node(makedev(major,0),DEVFS_CHAR,UID_ROOT,GID_WHEEL,0666,"hakios-mic"))pm.device=true;
 TELL((*pm.session),"mic-polaris: Darwin /dev/hakios-mic registered=%u (S16 mono 48000 Hz, on demand)\n",pm.device);
}
static bool pm_hardware_start(void)
{
 if(!pm.ngd || !pm.reset || !pm.port || !pm_request(0x21,2,1))return false;
 pm.hw_on=true;
 pm_write(0x10,0xfe000000);pm_write(8,pm.ngd_rx|0x10000);pm_write(0,1);
 uint64_t end=time_us(pm.session)+100000;
 while(time_us(pm.session)<end){
  if(pm_receive() && (pm.received[0]>>5)==6 && pm.received[1]==0){const uint8_t sat[]={0xd9,0xc5,1,1};if(!pm_send(6,1,255,sat,4))return false;break;}
  pm.session->io->sleep_us(pm.session->io->ctx,1000);
 }
 pm_rw(pm.reset+4,0);pm_rw(pm.reset,0x2c1);pm.session->io->sleep_us(pm.session->io->ctx,20000);
 pm_rw(pm.reset+4,2);pm.session->io->sleep_us(pm.session->io->ctx,20000);
 pm.pgd=pm_address(1);pm.ifd=pm_address(0);pm.page_valid=false;
 return pm.pgd && pm.ifd;
}
static bool pm_hardware_stop(void)
{
 if(!pm.hw_on)return true;
 pm_rw(pm.reset+4,pm.reset_io&2);pm_rw(pm.reset,pm.reset_cfg);
 pm_write(0,pm.ngd_cfg);pm_write(8,pm.ngd_rx);pm_write(0x10,pm.ngd_irq);
 bool okay=pm_request(0x21,1,1);pm.hw_on=false;return okay;
}
static bool pm_device_stop(void)
{
 bool okay=true;
 if(pc.shared && (pc.listening || pc.mem)){pm_capture_report(true);okay=pm_capture_stop();}
 return pm_hardware_stop()&&okay&&!pm_dma_unsafe;
}
static bool pm_device_tick(void)
{
 if(!pm.device)return true;
 if(!__atomic_load_n(&pm_wants,__ATOMIC_ACQUIRE)){
  if(pm_attempted){bool okay=pm_device_stop();pm_attempted=false;return okay;}
  return true;
 }
 if(!pm_attempted){
  void *buffer;uint64_t address;if(!polaris_mic_dma_view(&buffer,&address))return true;
  pm_attempted=true;
  bool okay=pm_hardware_start() && pm_capture_start(true);
  TELL((*pm.session),"mic-polaris: Darwin recording started=%u\n",okay);
  if(!okay){__atomic_store_n(&pm_input_error,1,__ATOMIC_RELEASE);return pm_device_stop();}
 }
 if(pc.listening && !pm_capture_poll()){
  __atomic_store_n(&pm_input_error,1,__ATOMIC_RELEASE);return pm_device_stop();
 }
 return true;
}
