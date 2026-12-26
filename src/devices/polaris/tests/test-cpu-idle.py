"""Exercise the actual native CPU hotplug controller and GIC route migration."""
from pathlib import Path
import subprocess
import tempfile

R = Path(__file__).resolve().parents[3] / 'xnu/files'


def function(source, signature):
    start = source.index(signature + '\n{')
    return source[start:source.index('\n}', start) + 2]


def run(code):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test'
        subprocess.run(['c++', '-std=c++17', '-x', 'c++', '-O1', '-Wall', '-Werror',
                        '-fsanitize=address,undefined', '-pthread', '-', '-o', exe], input=code, text=True, check=True)
        subprocess.run([exe], check=True)


cpu = (R / 'iokit/Kernel/PolarisCPUIdle.h').read_text()
code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define MAX_CPUS 7
#define KERN_SUCCESS 0
#define THREAD_CONTINUE_NULL 0
#define NSEC_PER_MSEC 1
using kern_return_t=int;
struct Processor { unsigned id; };
using processor_t=Processor*;
constexpr int kIOCPUStateRunning=1,kIOCPUStateStopped=2;
struct IOCPU {Processor p; int state; int getCPUState(){return state;} Processor*getMachProcessor(){return &p;}};
static IOCPU objects[7];
static unsigned processor_avail_count=7, limit=6;
static int master_cpu=0;
static processor_t binding;
static int executing=3,failCPU=-1,failFirmware=-1,failStart=-1,offCalls,onCalls;
static uint64_t now;
static int firmware[7];
static bool routes,wake;
static bool PE_parse_boot_argn(const char*key,void*out,unsigned){
    *(uint32_t*)out=!strcmp(key,"native_idle_park")?1:limit;return true;
}
static processor_t thread_bind(processor_t p){auto old=binding;binding=p;return old;}
static void thread_block(int){executing=binding?binding->id:0;}
static int cpu_number(){return executing;}
static void clock_interval_to_deadline(unsigned n,unsigned,uint64_t*out){*out=now+n;}
static uint64_t mach_absolute_time(){return now;}
static void delay_for_interval(unsigned n,unsigned){now+=n;}
static void hakios_tl(const char*,...){}
struct Topology {struct {uint32_t phys_id;}cpus[7];}topology;
static Topology*ml_get_topology_info(){return &topology;}
static bool gic_v3_idle_routes_begin(uint32_t){assert(!routes);routes=true;return true;}
static void gic_v3_idle_routes_end(){assert(routes);routes=false;}
static bool hakios_native_idle_wake_changed(unsigned){return wake;}
static int64_t psci_smp_affinity_state(int cpu){return cpu==failFirmware&&objects[cpu].state==kIOCPUStateStopped?2:firmware[cpu];}
static bool gic_v3_cpu_is_ready(int cpu){return objects[cpu].state==kIOCPUStateRunning;}
static kern_return_t processor_exit(processor_t p){
    assert(executing==0&&p->id!=0&&routes);++offCalls;
    if((int)p->id==failCPU)return 5;
    assert(objects[p->id].state==kIOCPUStateRunning);
    objects[p->id].state=kIOCPUStateStopped;firmware[p->id]=1;--processor_avail_count;return 0;
}
static kern_return_t processor_start(processor_t p){
    assert(executing==0&&p->id!=0&&routes);++onCalls;
    assert(objects[p->id].state==kIOCPUStateStopped);
    if((int)p->id==failStart)return 5;
    objects[p->id].state=kIOCPUStateRunning;firmware[p->id]=0;++processor_avail_count;return 0;
}
static IOCPU *gNativeCPUs[MAX_CPUS];
static uint64_t gNativeCPUParked;
static processor_t gNativeCPUPreviousBinding;
static bool gNativeCPUBound,gNativeCPURoutes,gNativeCPUFailed;
static unsigned gNativeCPUOnlineBefore;
'''
code += '\n'.join(function(cpu, sig) for sig in (
    'static bool\npolarisCPUWaitState(int cpu, int64_t wanted)',
    'static void\npolarisCPURestore(void)',
    'static bool\npolarisCPUQuiesce(unsigned generation)'))
code += r'''
static void reset(){
    assert(processor_avail_count==7&&!routes&&!gNativeCPUParked&&!gNativeCPUBound);
    gNativeCPUFailed=false;failCPU=failFirmware=-1;wake=false;binding=&objects[3].p;executing=3;
}
int main(){
    for(unsigned i=0;i<7;i++){objects[i]={{i},kIOCPUStateRunning};gNativeCPUs[i]=&objects[i];}
    reset();
    for(unsigned cycle=0;cycle<3;cycle++){
        assert(hakios_native_cpus_park(0));
        assert(processor_avail_count==1&&gNativeCPUParked==0x7e&&routes);
        for(unsigned i=1;i<7;i++)assert(firmware[i]==1);
        hakios_native_cpus_resume();
        assert(processor_avail_count==7&&binding==&objects[3].p&&!routes&&!gNativeCPUBound);
    }
    reset();limit=1;assert(hakios_native_cpus_park(0));assert(processor_avail_count==6&&gNativeCPUParked==2);
    hakios_native_cpus_resume();assert(processor_avail_count==7);
    reset();limit=6;failCPU=3;
    assert(!hakios_native_cpus_park(0));assert(processor_avail_count==7&&!routes&&!gNativeCPUParked&&gNativeCPUFailed);
    reset();failFirmware=2;
    assert(!hakios_native_cpus_park(0));assert(processor_avail_count==7&&!routes&&!gNativeCPUParked);
    reset();wake=true;int before=offCalls;
    assert(hakios_native_cpus_park(0));assert(before==offCalls&&processor_avail_count==7&&!routes);
    assert(offCalls>18&&onCalls>=18);
    reset();assert(hakios_native_cpus_park(0));failStart=4;
    hakios_native_cpus_resume();
    assert(processor_avail_count==6&&gNativeCPUParked==(1ULL<<4)&&routes&&gNativeCPUBound&&gNativeCPUFailed);
    failStart=-1;hakios_native_cpus_resume();
    assert(processor_avail_count==7&&!routes&&!gNativeCPUParked&&!gNativeCPUBound);
    puts("PASS CPU native hotplug: 7->1->7 cycles, one-core trial, partial failure, firmware timeout and wake cancellation");
}
'''
code = code.replace('hakios_native_cpus_resume()', 'polarisCPURestore()').replace('hakios_native_cpus_park(', 'polarisCPUQuiesce(')
run(code)

worker = cpu[cpu.index('static IOLock *gNativeCPURequestLock;'):cpu.index('extern "C" void\nhakios_native_cpus_display(')]
run(r'''
#include <cassert>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>
using namespace std::chrono_literals;
using wait_result_t=int;
constexpr int THREAD_UNINT=0;
struct Stop {};
struct IOLock {std::mutex mutex;std::condition_variable cv;bool stopped=false;};
static void IOLockLock(IOLock*l){l->mutex.lock();}
static void IOLockUnlock(IOLock*l){l->mutex.unlock();}
static void IOLockSleep(IOLock*l,void*,int){
    std::unique_lock<std::mutex> lock(l->mutex,std::adopt_lock);
    l->cv.wait(lock);
    bool stopped=l->stopped;lock.release();
    if(stopped){l->mutex.unlock();throw Stop{};}
}
static void IOLockWakeup(IOLock*l,void*,bool){l->cv.notify_all();}
static bool gNativeCPUBound,gNativeCPUFailed;
static std::atomic<bool> displayAsleep{true};
static bool hakios_polaris_display_suspended(){return displayAsleep.load();}
static std::atomic<unsigned> parks,resumes;
static std::atomic<bool> pausePark,enteredPark;
static std::thread::id owner;
static bool polarisCPUQuiesce(unsigned){
    assert(owner==std::this_thread::get_id());
    ++parks;enteredPark=true;
    while(pausePark.load())std::this_thread::yield();
    gNativeCPUBound=true;return true;
}
static void polarisCPURestore(){assert(owner==std::this_thread::get_id());++resumes;gNativeCPUBound=false;}
''' + worker + r'''
int main(){
    IOLock lock;gNativeCPURequestLock=&lock;gNativeCPUWorkerReady=true;
    std::thread worker([]{owner=std::this_thread::get_id();try{polarisCPUWorker(nullptr,0);}catch(Stop&) {}});
    assert(polarisCPURequest(true,0,true));assert(parks==1);
    assert(polarisCPURequest(true,0,true));assert(parks==1); // native system sleep joins display hotplug
    assert(polarisCPURequest(false,1,true));assert(resumes==1);
    pausePark=true;enteredPark=false;
    assert(polarisCPURequest(true,1,false));
    while(!enteredPark.load())std::this_thread::yield();
    assert(polarisCPURequest(false,2,false)); // bright edge while CPU_OFF is in flight
    auto completion=std::async(std::launch::async,[]{return polarisCPURequest(false,2,true);});
    assert(completion.wait_for(10ms)==std::future_status::timeout);
    // A spurious notification cannot acknowledge a transition still in progress.
    lock.cv.notify_all();assert(completion.wait_for(10ms)==std::future_status::timeout);
    pausePark=false;assert(completion.get());assert(resumes==2);
    assert(polarisCPURequest(true,2,true));assert(parks==3);
    assert(polarisCPURequest(false,3,true));assert(resumes==3);
    // A stale initial dark snapshot must not offline CPUs after a bright edge.
    displayAsleep=false;assert(polarisCPURequest(true,3,true,true));assert(parks==3);
    displayAsleep=true;assert(polarisCPURequest(true,3,true,true));assert(parks==4);
    assert(polarisCPURequest(false,4,true));assert(resumes>=4);
    IOLockLock(&lock);assert(gNativeCPUCompleted==gNativeCPURequest&&!gNativeCPUBound);
    lock.stopped=true;lock.cv.notify_all();IOLockUnlock(&lock);worker.join();
    puts("PASS native display/system CPU worker: shared transitions, single owner, rapid reversal and spurious wake");
}
''')

common = (R / 'osfmk/arm/cpu_common.c').read_text()
run(r'''
#include <cassert>
#include <cstdio>
#define __unused
#define GENERIC_PSCI_SMP 1
#define HAS_CLUSTER 0
#define USE_APPLEARMSMP 0
using processor_reason_t=int;
constexpr int REASON_SYSTEM=0,REASON_USER=1;
struct Data {} BootCpuData,other;
struct Entry {Data*cpu_data_vaddr;} CpuDataEntries[2]={{&BootCpuData},{&other}};
static bool quiescing;
static bool ml_is_quiescing(){return quiescing;}
''' + function(common, 'bool\nml_cpu_can_exit(__unused int cpu_id, processor_reason_t reason)') + r'''
int main(){
    assert(!ml_cpu_can_exit(0,REASON_SYSTEM));
    assert(ml_cpu_can_exit(1,REASON_SYSTEM));
    assert(!ml_cpu_can_exit(1,REASON_USER));
    quiescing=true;assert(ml_cpu_can_exit(0,REASON_SYSTEM));
    puts("PASS generic CPU policy: only native system secondary hotplug enabled; boot/user guards retained");
}
''')

gic = (R / 'osfmk/arm64/gic_v3_irq.c').read_text()
routes = '\n'.join(function(gic, sig) for sig in (
    'bool\ngic_v3_idle_routes_begin(uint32_t keeper)', 'void\ngic_v3_idle_routes_end(void)',
    'void\ngic_v3_irq_cpu_shutdown(void)', 'void\ngic_v3_irq_cpu_init(void)',
    'bool\ngic_v3_cpu_is_ready(int cpu)'))
routes = routes.replace('__builtin_arm_dsb(DSB_SY);', '(void)0;')
routes = routes.replace('__builtin_arm_isb(ISB_SY);', '(void)0;')
routes = routes.replace('__builtin_arm_wsr64("ICC_EOIR1_EL1", gic_active_iar[cpu] & ~GIC_IAR_TAKEN);', '++eois;')
routes = routes.replace('__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 0);', '++localOff;')
routes = routes.replace('__builtin_arm_wsr64', 'setRegister').replace('__builtin_arm_rsr64', 'readRegister')
routes = routes.replace('uint64_t const *reg = reg_prop;', 'uint64_t const *reg = static_cast<const uint64_t *>(reg_prop);')
run(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define GIC_SPI_MOST 4
#define MAX_CPUS 7
#define GIC_INTID_VTIMER_DEFAULT 27
#define GIC_INTID_PPI_MIN 16
#define GIC_INTID_SPI_MIN 32
#define GICD_CTLR 0
#define GICD_CTLR_ENABLE_G1NS 2
#define GICD_CTLR_ARE_NS 16
#define GICD_CTLR_RWP (1u<<31)
#define GICD_IROUTER(n) (0x6000+8*(n))
#define GICR_WAKER 0x14
#define GICR_WAKER_PROCSLEEP 2
#define GICR_WAKER_CHILDASLEEP 4
#define GICR_ICENABLER0 0x10180
#define GICR_ICPENDR0 0x10280
#define GICR_ICACTIVER0 0x10380
#define GICR_ISENABLER0 0x10100
#define GICR_IGROUPR0 0x10080
#define GICR_IGRPMODR0 0x10d00
#define GICR_IPRIORITYR(n) (0x10400+(n))
#define GIC_SGI_SIGNAL 0
#define GIC_SGI_STOP 1
#define GIC_PRIORITY_DEFAULT 0xa0
#define LCK_GRP_NULL 0
#define GIC_IAR_TAKEN (1ULL<<63)
using vm_offset_t=uintptr_t;
using vm_size_t=uintptr_t;
alignas(8) static uint8_t dist[0x8000],redist[0x20000];
static vm_offset_t gicd_base=(vm_offset_t)dist,gicr_cpu_base[7]={(vm_offset_t)redist};
static vm_offset_t gicr_base;
static vm_size_t gicr_size;
static uint32_t gic_vtimer_intid=27;
static uint64_t gic_active_iar[7]={GIC_IAR_TAKEN|31};
static unsigned eois,localOff;
static int gic_spi_lock;
static bool locked,gic_idle_routes_active;
static uint64_t gic_idle_keeper;
static struct {uint32_t intid,generation;}gic_spi[4]={{32,1},{40,2},{50,3},{0,0}};
static struct {uint32_t intid,generation;uint64_t route;}gic_idle_routes[4];
static void simple_lock(int*,int){assert(!locked);locked=true;}
static void simple_unlock(int*){assert(locked);locked=false;}
static void simple_lock_init(int*,int){}
static int cpu_number(){return 0;}
static void gic_write32(vm_offset_t addr,uint32_t v){assert(addr>=(vm_offset_t)redist&&addr+4<=(vm_offset_t)redist+sizeof(redist));*(uint32_t*)addr=v;}
static uint32_t gic_read32(vm_offset_t addr){return *(uint32_t*)addr;}
static uint64_t readRegister(const char*){return 0;}
static unsigned handlerInstalled;
static uint64_t groupEnabled;
static void setRegister(const char*name,uint64_t value){if(!strcmp(name,"ICC_IGRPEN1_EL1"))groupEnabled=value;}
static unsigned ml_get_cpu_count(){return 7;}
static vm_offset_t gic_find_redistributor(){return (vm_offset_t)redist;}
static void gic_irq_handler(){}
static void ml_install_interrupt_handler(void*,int,void*,void(*)(),void*){++handlerInstalled;}
static void kprintf(const char*,...){}
using DTEntry=void*;
constexpr int kSuccess=0;
static int SecureDTLookupEntry(void*,const char*,DTEntry*){assert(false);return 1;}
static int SecureDTGetProperty(DTEntry,const char*,const void**,unsigned*){assert(false);return 1;}
static vm_offset_t pe_arm_get_soc_base_phys(){return 0;}
static vm_offset_t ml_io_map(vm_offset_t,uint64_t){assert(false);return 0;}
static void panic(const char*,...){assert(false);}
''' + routes + r'''
int main(){
    auto route=[](unsigned id)->uint64_t&{return *(uint64_t*)(dist+GICD_IROUTER(id));};
    route(32)=1;route(40)=2;route(50)=3;
    assert(gic_v3_idle_routes_begin(7));assert(!gic_v3_idle_routes_begin(7));
    assert(route(32)==7&&route(40)==7&&route(50)==7);
    // A detached/re-attached handler must not inherit the old owner's affinity.
    ++gic_spi[1].generation;route(40)=6;
    gic_v3_irq_cpu_shutdown();assert(eois==1&&localOff==1&&!gic_active_iar[0]);
    assert(!gicr_cpu_base[0]);
    assert(route(32)==7&&route(50)==7); // CPU shutdown leaves shared IRQs alone
    *(uint32_t*)dist=GICD_CTLR_ENABLE_G1NS|GICD_CTLR_ARE_NS;
    gic_v3_irq_cpu_init();
    assert(gicr_cpu_base[0] && handlerInstalled==1 && groupEnabled==1);
    assert(gic_v3_cpu_is_ready(0));
    assert(*(uint32_t*)(redist+GICR_ISENABLER0)==((1u<<27)|3u));
    gic_v3_idle_routes_end();assert(!locked&&!gic_idle_routes_active);
    assert(route(32)==1&&route(40)==6&&route(50)==3);
    puts("PASS GIC native offline/warm-on: private timer and SGI restoration, shared IRQ preservation and reused handler generation");
}
''')
