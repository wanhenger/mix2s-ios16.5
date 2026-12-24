/* SPDX-License-Identifier: MIT -- real SSC samples into the native event system.
 * backboardd only. Motion availability is independent for each physical sensor.
 * CoreMotion orientation callbacks retain the system's rotation-lock policy.
 */
#import <Foundation/Foundation.h>
#import <CoreMotion/CoreMotion.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdarg.h>
#include "sensor_orientation.h"
static void hid_log(const char *format,...){
 char line[320];va_list ap;va_start(ap,format);int n=vsnprintf(line,sizeof(line),format,ap);va_end(ap);
 if(n<=0)return;int fd=open("/dev/console",O_WRONLY|O_CLOEXEC);if(fd>=0){write(fd,line,(size_t)n<sizeof(line)?(size_t)n:sizeof(line)-1);close(fd);}
}
typedef CFTypeRef HIDEvent;
typedef CFTypeRef HIDClient;
typedef CFTypeRef HIDService;
struct sensor_callbacks {
 uint64_t version;
 void (*notification)(void *,void *,HIDService,uint32_t,CFDictionaryRef);
 Boolean (*setProperty)(void *,void *,HIDService,CFStringRef,CFTypeRef);
 CFTypeRef (*copyProperty)(void *,void *,HIDService,CFStringRef);
 HIDEvent (*copyEvent)(void *,void *,HIDService,uint32_t,HIDEvent,uint32_t);
 int (*setOutputEvent)(void *,void *,HIDService,HIDEvent);
 HIDEvent (*copyMatchingEvent)(void *,void *,HIDService,CFDictionaryRef);
};
extern HIDClient IOHIDEventSystemClientCreateWithType(CFAllocatorRef,int,CFDictionaryRef);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(HIDClient,dispatch_queue_t);
extern HIDService IOHIDVirtualServiceClientCreateWithCallbacks(HIDClient,CFDictionaryRef,const struct sensor_callbacks *,void *,void *);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(HIDService,HIDEvent);
extern Boolean IOHIDVirtualServiceClientRemove(HIDService);
extern HIDEvent IOHIDEventCreateAccelerometerEvent(CFAllocatorRef,uint64_t,double,double,double,uint32_t);
extern HIDEvent IOHIDEventCreateGyroEvent(CFAllocatorRef,uint64_t,double,double,double,uint32_t);
extern HIDEvent IOHIDEventCreateCompassEvent(CFAllocatorRef,uint64_t,double,double,double,uint32_t);
/* Checked against the actual 20F66 IOHIDEvent constructor: integer lux. */
extern HIDEvent IOHIDEventCreateAmbientLightSensorEvent(CFAllocatorRef,uint64_t,uint32_t,uint32_t);
extern void IOHIDEventSetIntegerValue(HIDEvent,uint32_t,CFIndex);
struct sensor_service {CFDictionaryRef properties;HIDService service;HIDEvent latest;bool opened;uint64_t sent,reported;unsigned tries;double created;};
static struct sensor_service services[4];
static HIDClient hid_client;
static dispatch_queue_t sensor_queue;
static dispatch_source_t sensor_timer;
static struct hs_orientation_state device_orientation;
static unsigned orientation;
static uint64_t orientation_sample;
static double orientation_observed;
static Boolean sensor_set(void *target,void *refcon,HIDService service,CFStringRef key,CFTypeRef value){
 (void)target;(void)service;
 struct sensor_service *s=refcon;
 if(CFEqual(key,CFSTR("DeviceOpenedByEventSystem"))&&CFGetTypeID(value)==CFBooleanGetTypeID())s->opened=CFBooleanGetValue(value);
 if(s==&services[3]&&CFEqual(key,CFSTR("DeviceOpenedByEventSystem")))hid_log("sensor-hid: ALS opened=%d\n",s->opened);
 return true;
}
static CFTypeRef sensor_copy(void *target,void *refcon,HIDService service,CFStringRef key){
 (void)target;(void)service;struct sensor_service *s=refcon;
 if(s==&services[3]){
  static NSMutableSet *asked;if(!asked)asked=[NSMutableSet new];NSString *name=(__bridge NSString *)key;
  if(asked.count<32&&![asked containsObject:name]){[asked addObject:name];hid_log("sensor-hid: ALS property=%s\n",name.UTF8String);}
 }
 CFTypeRef v=CFDictionaryGetValue(s->properties,key);return v?CFRetain(v):NULL;
}
static HIDEvent sensor_event(void *target,void *refcon,HIDService service,uint32_t type,HIDEvent matching,uint32_t options){
 (void)target;(void)service;(void)type;(void)matching;(void)options;
 HIDEvent event=((struct sensor_service *)refcon)->latest;return event?CFRetain(event):NULL;
}
static const struct sensor_callbacks callbacks={.version=2,.setProperty=sensor_set,.copyProperty=sensor_copy,.copyEvent=sensor_event};
static bool sensor_open(unsigned k,double now){
 struct sensor_service *s=&services[k];
 if(s->service&&!s->opened&&now-s->created>3&&s->tries<10){IOHIDVirtualServiceClientRemove(s->service);CFRelease(s->service);s->service=NULL;}
 if(!s->service&&s->tries<10){
  if(!s->properties){
   unsigned usages[]={0x76,0x83,0x73,0x41};unsigned types[]={20,21,13,12};
   NSArray *names=@[@"MIX2S Gyroscope",@"MIX2S Magnetometer",@"MIX2S Accelerometer",@"MIX2S Ambient Light"];
   /* iOS CBABModuleiOS accepts Apple ALS ff00/4. Also retain the standard
    * Sensor page usage so generic sensor clients see the same real device. */
   NSNumber *page=k==3?@0xff00:@0x20,*usage=k==3?@4:@(usages[k]);
   NSMutableArray *pairs=[NSMutableArray arrayWithObject:@{@"DeviceUsagePage":page,@"DeviceUsage":usage}];
   if(k==3)[pairs addObject:@{@"DeviceUsagePage":@0x20,@"DeviceUsage":@0x41}];
   s->properties=CFBridgingRetain(@{@"PrimaryUsagePage":page,@"PrimaryUsage":usage,
    @"DeviceUsagePage":page,@"DeviceUsage":usage,@"DeviceUsagePairs":pairs,
    @"Built-In":@YES,@"Transport":@"Virtual",@"Manufacturer":@"HakiOS",@"Product":names[k],
    @"VendorID":@0,@"ProductID":@(0x8450+k),@"ReportInterval":@50000,@"EventType":@(types[k]),@"DisplayIntegrated":@YES});
  }
  s->created=now;s->tries++;
  s->service=IOHIDVirtualServiceClientCreateWithCallbacks(hid_client,s->properties,&callbacks,NULL,s);
  hid_log("sensor-hid: service=%u attempt=%u created=%d\n",k,s->tries,s->service!=NULL);
 }
 return s->service!=NULL;
}
static void sensor_send(unsigned k,HIDEvent event,uint64_t count){
 struct sensor_service *s=&services[k];if(!event)return;
 if(s->latest)CFRelease(s->latest);s->latest=event;
 if(IOHIDVirtualServiceClientDispatchEvent(s->service,event)){
  s->sent=count;if(++s->reported==1||!(s->reported%400))hid_log("sensor-hid: dispatched sensor=%u count=%llu opened=%d\n",k,count,s->opened);
 }
}
static void sensor_tick(void){@autoreleasepool{
 double now=NSProcessInfo.processInfo.systemUptime;uint64_t stamp=mach_absolute_time();
 if(!hid_client){
  static double attempt;static unsigned tries;if(now-attempt<1)return;attempt=now;
  hid_client=IOHIDEventSystemClientCreateWithType(NULL,4,NULL);
  if(!hid_client){if(++tries<=3)hid_log("sensor-hid: waiting for native event system\n");return;}
  IOHIDEventSystemClientScheduleWithDispatchQueue(hid_client,sensor_queue);
  hid_log("sensor-hid: native event client connected\n");
 }
 /* Announce hardware before CoreBrightness's startup ALS wait expires;
  * copyEvent stays NULL until the first actual SSC measurement arrives. */
 struct slpi_environment_v1 capability;size_t capability_size=sizeof(capability);
 if(!sysctlbyname("kern.hakios.slpi_environment",&capability,&capability_size,NULL,0)&&capability_size==sizeof(capability)&&capability.version==1)sensor_open(3,now);
 struct slpi_samples_v1 samples;size_t size=sizeof(samples);
 if(!sysctlbyname("kern.hakios.slpi_samples",&samples,&size,NULL,0)&&size==sizeof(samples)&&samples.version==1){
  const struct slpi_vector_v1 *vectors[]={&samples.gyro,&samples.mag,&samples.accel};
  for(unsigned k=0;k<3;k++){
   const struct slpi_vector_v1 *v=vectors[k];hs_vec a=hs_values(v);
   if(!(samples.valid&(1u<<k))||!v->count||!v->ticks||!isfinite(hs_dot(a,a))||v->count==services[k].sent)continue;
   if(k==2&&orientation_sample!=v->count){orientation_sample=v->count;orientation_observed=now;
    unsigned next=hs_device_orientation(&device_orientation,a,now);
    if(next!=orientation){orientation=next;hid_log("sensor-hid: device orientation=%u\n",orientation);}
   }
   if(!sensor_open(k,now))continue;
   HIDEvent event=NULL;
   if(k==0)event=IOHIDEventCreateGyroEvent(NULL,stamp,a.x,a.y,a.z,0);
   if(k==1)event=IOHIDEventCreateCompassEvent(NULL,stamp,a.x,a.y,a.z,0);
   if(k==2){a=hs_scale(a,-1/9.80665);event=IOHIDEventCreateAccelerometerEvent(NULL,stamp,a.x,a.y,a.z,0);}
   if(event)IOHIDEventSetIntegerValue(event,((k==0?20:k==1?21:13)<<16)+5,(uint32_t)v->count);
   sensor_send(k,event,v->count);
  }
 }
 struct slpi_environment_v1 environment;size=sizeof(environment);
 if(!sysctlbyname("kern.hakios.slpi_environment",&environment,&size,NULL,0)&&size==sizeof(environment)&&environment.version==1&&
  environment.valid==1&&environment.light.count&&environment.light.count!=services[3].sent){
  float lux;memcpy(&lux,&environment.light.lux,4);
  if(isfinite(lux)&&lux>=0&&lux<=1e6&&sensor_open(3,now))sensor_send(3,IOHIDEventCreateAmbientLightSensorEvent(NULL,stamp,(uint32_t)lroundf(lux),0),environment.light.count);
 }
}}
@interface HSOrientationStream : NSObject
@property(nonatomic,strong) dispatch_source_t timer;
@property(nonatomic,strong) NSOperationQueue *queue;
@property(nonatomic,copy) void (^handler)(id,NSError *);
@property(atomic) BOOL running,inFlight;
@property(nonatomic) unsigned last;
@end
@implementation HSOrientationStream
- (void)dealloc{if(_timer)dispatch_source_cancel(_timer);}
@end
static char orientation_key;
static id orientation_snapshot(void){
 if(!orientation||NSProcessInfo.processInfo.systemUptime-orientation_observed>1)return nil;
 Class cls=objc_getClass("CMDeviceOrientation");SEL sel=sel_registerName("initWithOrientation:andTimestamp:");
 return ((id(*)(id,SEL,int,double))objc_msgSend)([cls alloc],sel,(int)orientation,orientation_observed);
}
static void orientation_stop(id manager,SEL selector){
 (void)selector;HSOrientationStream *s=objc_getAssociatedObject(manager,&orientation_key);s.running=NO;
 if(s.timer)dispatch_source_cancel(s.timer);objc_setAssociatedObject(manager,&orientation_key,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void orientation_start(id manager,SEL selector,NSOperationQueue *queue,id handler){
 (void)selector;orientation_stop(manager,selector);if(!queue||!handler)return;
 HSOrientationStream *s=[HSOrientationStream new];s.running=YES;s.queue=queue;s.handler=handler;
 s.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,sensor_queue);
 objc_setAssociatedObject(manager,&orientation_key,s,OBJC_ASSOCIATION_RETAIN_NONATOMIC);__weak HSOrientationStream *weak=s;
 dispatch_source_set_timer(s.timer,DISPATCH_TIME_NOW,100*NSEC_PER_MSEC,5*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(s.timer,^{HSOrientationStream *live=weak;if(!live.running||live.inFlight||live.last==orientation)return;
  id snapshot=orientation_snapshot();if(!snapshot)return;live.last=orientation;live.inFlight=YES;
  [live.queue addOperationWithBlock:^{HSOrientationStream *current=weak;@try{if(current.running)current.handler(snapshot,nil);}@finally{current.inFlight=NO;}}];
 });dispatch_resume(s.timer);hid_log("sensor-hid: native orientation callback subscribed\n");
}
static BOOL orientation_available(id manager,SEL selector){(void)manager;(void)selector;struct slpi_samples_v1 s;size_t n=sizeof(s);return !sysctlbyname("kern.hakios.slpi_samples",&s,&n,NULL,0)&&n==sizeof(s)&&s.version==1&&(s.valid&4);}
static BOOL orientation_active(id manager,SEL selector){(void)selector;return ((HSOrientationStream *)objc_getAssociatedObject(manager,&orientation_key)).running;}
static id orientation_latest(id manager,SEL selector){(void)manager;(void)selector;__block id snapshot;dispatch_sync(sensor_queue,^{snapshot=orientation_snapshot();});return snapshot;}
static bool orientation_hook(Class cls,const char *name,IMP imp,const char *encoding){Method m=class_getInstanceMethod(cls,sel_registerName(name));if(!m||strcmp(method_getTypeEncoding(m),encoding))return false;class_replaceMethod(cls,sel_registerName(name),imp,encoding);return true;}
#include "sensor_als_diagnostic.h"
__attribute__((constructor)) static void sensor_hid_start(void){
 if(strcmp(getprogname(),"backboardd"))return;
 sensor_queue=dispatch_queue_create("com.hakios.sensors",DISPATCH_QUEUE_SERIAL);
 als_diagnostic_install();
 Class cls=objc_getClass("CMDeviceOrientationManager");unsigned installed=0;
 installed+=orientation_hook(cls,"startDeviceOrientationUpdatesToQueue:withHandler:",(IMP)orientation_start,"v32@0:8@16@?24");
 installed+=orientation_hook(cls,"startDeviceOrientationUpdatesPrivateToQueue:withHandler:",(IMP)orientation_start,"v32@0:8@16@?24");
 installed+=orientation_hook(cls,"stopDeviceOrientationUpdates",(IMP)orientation_stop,"v16@0:8");
 installed+=orientation_hook(cls,"stopDeviceOrientationUpdatesPrivate",(IMP)orientation_stop,"v16@0:8");
 installed+=orientation_hook(cls,"isDeviceOrientationAvailable",(IMP)orientation_available,"B16@0:8");
 installed+=orientation_hook(cls,"isDeviceOrientationActive",(IMP)orientation_active,"B16@0:8");
 installed+=orientation_hook(cls,"deviceOrientationBlocking",(IMP)orientation_latest,"@16@0:8");
 sensor_timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,sensor_queue);
 dispatch_source_set_timer(sensor_timer,DISPATCH_TIME_NOW,50*NSEC_PER_MSEC,2*NSEC_PER_MSEC);
 dispatch_source_set_event_handler(sensor_timer,^{sensor_tick();});dispatch_resume(sensor_timer);
 hid_log("sensor-hid: SSC bridge started orientation-hooks=%u rotation-lock=native\n",installed);
}
