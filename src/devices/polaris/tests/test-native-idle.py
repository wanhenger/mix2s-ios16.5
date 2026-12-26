"""Run the platform's real native sleep waiter with injected wake events/time."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[3] /
          'xnu/files/iokit/Kernel/PolarisNativeIdle.h').read_text()


def function(signature):
    start = source.index(signature + '\n{')
    return source[start:source.index('\n}', start) + 2]


code = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
using IOReturn=int; using clock_sec_t=uint64_t; using clock_usec_t=unsigned;
constexpr int kIOReturnSuccess=0,kIOReturnBadArgument=1,THREAD_UNINT=0,kIOPMWakeEventSource=1;
constexpr uint64_t NSEC_PER_SEC=1000000000ULL;
#define kIOPMSettingDebugWakeRelativeKey "WakeRelativeToSleep"
#define kIOPMSettingAutoWakeCalendarKey "WakeByCalendarDate"
#define kIOPMSettingMaintenanceWakeCalendarKey "MaintenanceWakeCalendarDate"
#define kIOPMRootDomainWakeTypeKey "Wake Type"
struct IOPMCalendarStruct {uint32_t year; uint8_t month,day,hour,minute,second,selector;};
struct OSObject { virtual ~OSObject()=default; };
struct OSNumber:OSObject {unsigned n; OSNumber(unsigned v):n(v){} unsigned unsigned32BitValue(){return n;}};
struct OSData:OSObject { IOPMCalendarStruct c{}; unsigned getLength(){return sizeof(c);} const void*getBytesNoCopy(){return &c;} };
struct OSSymbol {const char*s; bool isEqualTo(const char*x)const{return !strcmp(s,x);}};
#define OSDynamicCast(T,x) dynamic_cast<T*>(x)
struct IOService {static struct IOPMrootDomain *getPMRootDomain();};
struct IOPMrootDomain {
    const char*type=nullptr,*reason=nullptr;
    unsigned stopped=0,started=0;
    void stop_watchdog_timer(){++stopped;}
    void start_watchdog_timer(){++started;}
    void setProperty(const char*,const char*v){type=v;}
    void claimSystemWakeEvent(IOService*,int,const char*s,void*){reason=s;}
} root;
IOPMrootDomain *IOService::getPMRootDomain(){return &root;}
static bool held, suspended=true, gNativeIdleEnabled=true, gNativeIdleActive;
static void *gNativeIdleLock;
static unsigned gNativeIdleGeneration,gNativeIdleReason,gNativeIdleRelative;
static uint64_t gNativeIdleAlarm[3],now;
static uint32_t gNativeIdleEntries,gNativeIdleWakes;
static unsigned waits,scenario;
static void IOLockLock(void*){assert(!held);held=true;}
static void IOLockUnlock(void*){assert(held);held=false;}
static void IOLockWakeup(void*,void*,bool){assert(held);}
static void hakios_tl(const char*,...){}
static bool hakios_native_cpus_park(unsigned){return true;}
static void hakios_native_cpus_resume(){}
static void hakios_native_cpus_display(unsigned){}
static bool hakios_polaris_display_suspended(){return suspended;}
static uint64_t mach_absolute_time(){return now;}
static void clock_interval_to_deadline(unsigned seconds,uint64_t unit,uint64_t*out){*out=now+seconds*unit;}
static void nanoseconds_to_absolutetime(uint64_t ns,uint64_t*out){*out=ns;}
static void clock_get_calendar_microtime(clock_sec_t*s,clock_usec_t*us){*s=1704067200+now/NSEC_PER_SEC;*us=(now%NSEC_PER_SEC)/1000;}
extern "C" void hakios_native_idle_wake(unsigned);
static void sleep_until(uint64_t deadline){
    assert(held && gNativeIdleActive); IOLockUnlock(nullptr); ++waits; assert(waits<12);
    if(scenario==1){if(waits==1)now+=1000;else hakios_native_idle_wake(1);}
    else if(scenario==2) hakios_native_idle_wake(2);
    else {assert(deadline>now);now=deadline;}
    IOLockLock(nullptr);
}
static void IOLockSleep(void*,void*,int){sleep_until(0);}
static void IOLockSleepDeadline(void*,void*,uint64_t deadline,int){sleep_until(deadline);}
'''
for signature in ('extern "C" void\nhakios_native_idle_wake(unsigned reason)',
                  'static uint64_t\npolarisCalendarSeconds(const IOPMCalendarStruct *c)',
                  'static IOReturn\npolarisNativeIdleSetting(OSObject *, const OSSymbol *type, OSObject *value, uintptr_t)',
                  'static void\npolarisNativeIdleSleep(IOService *provider)'):
    code += '\n' + function(signature)
code += r'''
int main(){
    IOService provider;
    suspended=false;polarisNativeIdleSleep(&provider);assert(!gNativeIdleEntries&&!held);
    suspended=true;scenario=1;polarisNativeIdleSleep(&provider);
    assert(waits==2 && gNativeIdleEntries==1 && gNativeIdleWakes==1 && !held);
    assert(!strcmp(root.reason,"PowerButton"));
    waits=0;scenario=2;polarisNativeIdleSleep(&provider);assert(waits==1&&!strcmp(root.reason,"Display"));
    OSSymbol relative{"WakeRelativeToSleep"};OSNumber ten(10);
    assert(!polarisNativeIdleSetting(nullptr,&relative,&ten,0));
    waits=0;scenario=0;uint64_t start=now;polarisNativeIdleSleep(&provider);
    assert(now-start==10*NSEC_PER_SEC&&waits==1&&!strcmp(root.reason,"RTC"));
    assert(!gNativeIdleRelative);
    OSSymbol alarm{"MaintenanceWakeCalendarDate"};OSData date;
    date.c={2024,1,1,0,0,30,0};
    assert(!polarisNativeIdleSetting(nullptr,&alarm,&date,0));
    waits=0;polarisNativeIdleSleep(&provider);
    assert(!strcmp(root.type,"Maintenance")&&!gNativeIdleAlarm[1]);
    date.c={2100,2,29,0,0,0,0};assert(polarisNativeIdleSetting(nullptr,&alarm,&date,0)==kIOReturnBadArgument);
    date.c={2000,2,29,0,0,0,0};assert(polarisCalendarSeconds(&date.c)==951782400ULL);
    date.c={2024,0,1,0,0,0,0};assert(!polarisCalendarSeconds(&date.c));
    date.c={};assert(!polarisNativeIdleSetting(nullptr,&alarm,&date,0));
    assert(!held&&!gNativeIdleActive&&gNativeIdleEntries==gNativeIdleWakes);
    assert(root.stopped==root.started&&root.stopped==gNativeIdleEntries);
    puts("PASS native IOPM waiter: display readiness, spurious wake, keys, relative/calendar alarms, cancellation and leap dates");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'native-idle'
    subprocess.run(['c++', '-std=c++17', '-x', 'c++', '-Wall', '-Werror', '-O1',
                    '-fsanitize=address,undefined', '-', '-o', exe], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
