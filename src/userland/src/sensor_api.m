/* SPDX-License-Identifier: MIT
 * Polaris SSC samples -> public CoreMotion and CoreLocation heading APIs.
 * Independent sensor adapter; uses SSC factory-calibrated magnetic samples.
 */
#import <Foundation/Foundation.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreLocation/CoreLocation.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include <errno.h>
#include "sensor_math.h"

static void sensor_log(const char *format,...){char line[640];va_list ap;va_start(ap,format);int n=vsnprintf(line,sizeof(line),format,ap);va_end(ap);if(n<=0)return;int fd=open("/dev/console",O_WRONLY|O_NOCTTY|O_CLOEXEC);if(fd>=0){write(fd,line,(size_t)n<sizeof(line)?(size_t)n:sizeof(line)-1);close(fd);}}
static BOOL backend_exists(void){struct slpi_samples_v1 s={0};size_t n=sizeof(s);int error=sysctlbyname("kern.hakios.slpi_samples",&s,&n,NULL,0);static unsigned failures;if(error||n!=sizeof(s)||s.version!=1){if(failures++<3)sensor_log("sensors-api: waiting process=%s uid=%u error=%d errno=%d bytes=%lu version=%u\n",getprogname(),geteuid(),error,errno,(unsigned long)n,s.version);return NO;}return YES;}

static pthread_mutex_t sample_lock=PTHREAD_MUTEX_INITIALIZER;
static uint64_t seen[3];static double observed[3],clock_offset;static BOOL clock_set;
static struct hs_filter orientation_filter;
static uint64_t filtered_count,filtered_ticks,trace_ticks;
struct hs_pose {hs_matrix matrix;double heading;BOOL heading_valid;double accuracy;};
static BOOL read_samples(struct slpi_samples_v1 *,double [3],struct hs_pose *);
static BOOL install(Class,const char *,IMP,const char *,IMP *);

static BOOL read_samples(struct slpi_samples_v1 *out,double stamps[3],struct hs_pose *pose){
 size_t n=sizeof(*out);int stage=0;size_t z=sizeof(stage);
 if(sysctlbyname("kern.hakios.slpi_stage",&stage,&z,NULL,0)||stage!=6||
    sysctlbyname("kern.hakios.slpi_samples",out,&n,NULL,0)||n!=sizeof(*out)||out->version!=1)return NO;
 const struct slpi_vector_v1 *v[]={&out->gyro,&out->mag,&out->accel};
 double now=NSProcessInfo.processInfo.systemUptime;BOOL fresh=YES;
 pthread_mutex_lock(&sample_lock);
 for(unsigned k=0;k<3;k++){
  hs_vec a=hs_values(v[k]);
  if(!(out->valid&(1u<<k))||!v[k]->count||!v[k]->ticks||!isfinite(a.x)||!isfinite(a.y)||!isfinite(a.z)){fresh=NO;continue;}
  if(!clock_set){clock_offset=now-(double)v[k]->ticks/19200000.0;clock_set=YES;}
  if(seen[k]!=v[k]->count){seen[k]=v[k]->count;observed[k]=now;}
  if(now-observed[k]>1.0)fresh=NO;
  stamps[k]=(double)v[k]->ticks/19200000.0+clock_offset;
 }
 if(fresh&&filtered_count!=out->gyro.count){
  BOOL calibrated=orientation_filter.calibrated;
  double dt=filtered_ticks&&out->gyro.ticks>filtered_ticks?(out->gyro.ticks-filtered_ticks)/19200000.0:0;
  hs_vec magnetic=hs_values(&out->mag);
  if(!hs_filter_update(&orientation_filter,hs_values(&out->gyro),hs_values(&out->accel),magnetic,dt))fresh=NO;
  else{filtered_count=out->gyro.count;filtered_ticks=out->gyro.ticks;
   if(!calibrated&&orientation_filter.calibrated)sensor_log("sensors-api: quiet bias calibrated process=%s bias=%.6f/%.6f/%.6f\n",getprogname(),orientation_filter.bias.x,orientation_filter.bias.y,orientation_filter.bias.z);
   if(filtered_ticks-trace_ticks>=19200000){trace_ticks=filtered_ticks;sensor_log("sensors-api: fusion process=%s count=%llu heading=%.3f calibrated=%d hold=%d rate=%.5f/%.5f/%.5f\n",getprogname(),filtered_count,orientation_filter.heading,orientation_filter.calibrated,orientation_filter.holding,orientation_filter.corrected.x,orientation_filter.corrected.y,orientation_filter.corrected.z);}
  }
 }
 if(fresh){
  hs_vec g=orientation_filter.corrected;float corrected[3]={(float)g.x,(float)g.y,(float)g.z};memcpy(out->gyro.axis,corrected,sizeof(corrected));
  /* No application-level magnetic fitting or saved correction. Keep native
   * magnetic samples and avoid claiming a measured angular uncertainty. */
  if(pose)*pose=(struct hs_pose){orientation_filter.matrix,orientation_filter.heading,orientation_filter.heading_valid,out->mag.accuracy?180:-1};
 }
 pthread_mutex_unlock(&sample_lock);return fresh;
}

/* Use the native classes' public NSCoding initializers so their internal
 * storage, copying, formatting and equality methods are all initialized.
 * Keys were checked against the exact 20F66 framework encode/decode methods. */
@interface HSValueCoder : NSCoder
@property(nonatomic,strong) NSDictionary<NSString *,NSNumber *> *values;
@end
@implementation HSValueCoder
- (BOOL)allowsKeyedCoding{return YES;}
- (BOOL)requiresSecureCoding{return YES;}
- (BOOL)containsValueForKey:(NSString *)key{return self.values[key]!=nil;}
- (double)decodeDoubleForKey:(NSString *)key{return self.values[key].doubleValue;}
- (float)decodeFloatForKey:(NSString *)key{return self.values[key].floatValue;}
- (int)decodeIntForKey:(NSString *)key{return self.values[key].intValue;}
- (int32_t)decodeInt32ForKey:(NSString *)key{return self.values[key].intValue;}
- (int64_t)decodeInt64ForKey:(NSString *)key{return self.values[key].longLongValue;}
- (NSInteger)decodeIntegerForKey:(NSString *)key{return self.values[key].integerValue;}
- (BOOL)decodeBoolForKey:(NSString *)key{return self.values[key].boolValue;}
- (id)decodeObjectForKey:(NSString *)key{return self.values[key];}
- (id)decodeObjectOfClass:(Class)type forKey:(NSString *)key{id value=self.values[key];return[value isKindOfClass:type]?value:nil;}
- (id)decodeObjectOfClasses:(NSSet<Class> *)types forKey:(NSString *)key{for(Class type in types){id value=[self decodeObjectOfClass:type forKey:key];if(value)return value;}return nil;}
@end
static id native_object(Class type,NSDictionary *values){@try{HSValueCoder *coder=[HSValueCoder new];coder.values=values;return[[type alloc] initWithCoder:coder];}@catch(NSException *error){sensor_log("sensors-api: native object failed class=%s exception=%s\n",class_getName(type),error.reason.UTF8String);return nil;}}
static id native_vector(unsigned kind,const struct slpi_vector_v1 *sample,double stamp){
 hs_vec v=hs_values(sample);if(kind==2)v=hs_scale(v,-1/9.80665);
 NSArray *prefixes=@[@"kCMRotationRateCodingKey",@"kCMMagneticFieldCodingKey",@"kCMAccelerationCodingKey"];
 Class types[]={CMGyroData.class,CMMagnetometerData.class,CMAccelerometerData.class};NSString *prefix=prefixes[kind];
 return native_object(types[kind],@{@"kCMLogItemCodingKeyTimestamp":@(stamp),[prefix stringByAppendingString:@"X"]:@(v.x),[prefix stringByAppendingString:@"Y"]:@(v.y),[prefix stringByAppendingString:@"Z"]:@(v.z)});
}
static CMDeviceMotion *native_motion(hs_matrix matrix,hs_vec rotation,hs_vec acceleration,hs_vec magnetic,unsigned quality,double stamp,double heading,double heading_accuracy){
 hs_vec up={matrix.v[6],matrix.v[7],matrix.v[8]};hs_vec user=hs_sub(hs_scale(acceleration,-1/9.80665),hs_scale(up,-1));hs_quaternion q=hs_rotation(matrix);
 int accuracy=quality?(int)fmin(2,quality-1):-1;
 return native_object(CMDeviceMotion.class,@{
  @"kCMLogItemCodingKeyTimestamp":@(stamp),@"kCMDeviceMotionCodingKeyQuaternionX":@(q.x),@"kCMDeviceMotionCodingKeyQuaternionY":@(q.y),@"kCMDeviceMotionCodingKeyQuaternionZ":@(q.z),@"kCMDeviceMotionCodingKeyQuaternionW":@(q.w),
  @"kCMDeviceMotionCodingKeyUserAccelerationX":@(user.x),@"kCMDeviceMotionCodingKeyUserAccelerationY":@(user.y),@"kCMDeviceMotionCodingKeyUserAccelerationZ":@(user.z),
  @"kCMDeviceMotionCodingKeyRotationRateX":@(rotation.x),@"kCMDeviceMotionCodingKeyRotationRateY":@(rotation.y),@"kCMDeviceMotionCodingKeyRotationRateZ":@(rotation.z),
  @"kCMDeviceMotionCodingKeyMagneticFieldX":@(magnetic.x),@"kCMDeviceMotionCodingKeyMagneticFieldY":@(magnetic.y),@"kCMDeviceMotionCodingKeyMagneticFieldZ":@(magnetic.z),
  @"kCMDeviceMotionCodingKeyMagneticFieldCalibrationLevel":@(accuracy),@"kCMDeviceMotionCodingKeyHeading":@(heading),@"kCMDeviceMotionCodingKeyHeadingAccuracy":@(heading_accuracy)});
}

@interface HSStream : NSObject
@property(atomic) BOOL running,inFlight;
@property(nonatomic) unsigned kind;
@property(nonatomic) CMAttitudeReferenceFrame frame;
@property(nonatomic) BOOL referenceSet;
@property(nonatomic) double referenceYaw;
@property(nonatomic) uint64_t lastCount;
@property(nonatomic,strong) NSOperationQueue *queue;
@property(nonatomic,copy) void (^handler)(id,NSError *);
@property(nonatomic,strong) dispatch_source_t timer;
@end
@implementation HSStream
- (void)dealloc{if(_timer)dispatch_source_cancel(_timer);}
@end
@interface HSMotionState : NSObject { @public HSStream *__strong streams[4];double intervals[4]; } @end
@implementation HSMotionState
- (instancetype)init{self=[super init];if(self)for(unsigned k=0;k<4;k++)intervals[k]=0.02;return self;}
@end
static char motion_key,heading_key;
static NSUncaughtExceptionHandler *previous_exception;
static void sensor_exception(NSException *exception){
 @try{fprintf(stderr,"sensor-app-fault: exception process=%s name=%s reason=%s\n",getprogname(),exception.name.UTF8String,exception.reason.UTF8String);
  for(NSNumber *address in exception.callStackReturnAddresses)fprintf(stderr,"sensor-app-fault: exception-frame 0x%llx\n",address.unsignedLongLongValue);fflush(stderr);
 }@catch(__unused NSException *logging_error){}
 if(previous_exception)previous_exception(exception);
}
static HSMotionState *motion_state(id manager){@synchronized(manager){HSMotionState *s=objc_getAssociatedObject(manager,&motion_key);if(!s){s=[HSMotionState new];objc_setAssociatedObject(manager,&motion_key,s,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}return s;}}
static unsigned method_kind(SEL sel){const char *name=sel_getName(sel);return strstr(name,"Gyro")||strstr(name,"gyro")?0:strstr(name,"Magnetometer")||strstr(name,"magnetometer")?1:strstr(name,"Accelerometer")||strstr(name,"accelerometer")?2:3;}
static HSStream *motion_stream(id manager,unsigned kind){HSMotionState *s=motion_state(manager);@synchronized(s){return s->streams[kind];}}
static id stream_data(HSStream *stream,uint64_t *count){
 if(!stream.running)return nil;
 if(stream.kind<3){
  struct slpi_samples_v1 raw;size_t n=sizeof(raw);
  if(sysctlbyname("kern.hakios.slpi_samples",&raw,&n,NULL,0)||n!=sizeof(raw)||raw.version!=1||!(raw.valid&(1u<<stream.kind)))return nil;
  const struct slpi_vector_v1 *v=stream.kind==0?&raw.gyro:stream.kind==1?&raw.mag:&raw.accel;
  hs_vec a=hs_values(v);if(!v->count||!v->ticks||!isfinite(hs_dot(a,a)))return nil;
  pthread_mutex_lock(&sample_lock);double now=NSProcessInfo.processInfo.systemUptime;
  if(seen[stream.kind]!=v->count){seen[stream.kind]=v->count;observed[stream.kind]=now;}
  BOOL fresh=now-observed[stream.kind]<=1;
  if(!clock_set){clock_offset=now-v->ticks/19200000.0;clock_set=YES;}
  double stamp=v->ticks/19200000.0+clock_offset;pthread_mutex_unlock(&sample_lock);
  if(!fresh)return nil;*count=v->count;return native_vector(stream.kind,v,stamp);
 }
 struct slpi_samples_v1 s;struct hs_pose pose;double stamps[3]={0};if(!read_samples(&s,stamps,&pose))return nil;
 unsigned kind=stream.kind;*count=kind==0?s.gyro.count:kind==1?s.mag.count:s.accel.count;
 if(kind<3){const struct slpi_vector_v1 *samples[]={&s.gyro,&s.mag,&s.accel};return native_vector(kind,samples[kind],stamps[kind]);}
 hs_vec a=hs_values(&s.accel),b=hs_values(&s.mag);hs_matrix matrix=pose.matrix;double heading=pose.heading_valid?pose.heading:-1;
 @synchronized(stream){
  if(stream.frame!=CMAttitudeReferenceFrameXMagneticNorthZVertical){
   if(!stream.referenceSet){stream.referenceYaw=atan2(matrix.v[3],matrix.v[0]);stream.referenceSet=YES;}
   matrix=hs_multiply(hs_yaw(-stream.referenceYaw),matrix);
  }
 }
 return native_motion(matrix,hs_values(&s.gyro),a,b,s.mag.accuracy,stamps[2],heading,pose.accuracy);
}
static void stream_interval(HSStream *stream,double seconds){
 if(!stream.timer)return;double bounded=isfinite(seconds)?fmin(1,fmax(0.02,seconds)):0.02;
 dispatch_source_set_timer(stream.timer,DISPATCH_TIME_NOW,(uint64_t)(bounded*NSEC_PER_SEC),NSEC_PER_MSEC);
}
static void motion_start(id manager,unsigned kind,NSOperationQueue *queue,id handler,CMAttitudeReferenceFrame frame){
 sensor_log("sensors-api: motion requested process=%s kind=%u frame=%lu push=%d\n",getprogname(),kind,(unsigned long)frame,handler!=nil);
 HSMotionState *state=motion_state(manager);HSStream *stream=[HSStream new];stream.kind=kind;stream.running=YES;stream.frame=frame;stream.queue=queue;stream.handler=handler;
 @synchronized(state){HSStream *old=state->streams[kind];old.running=NO;if(old.timer)dispatch_source_cancel(old.timer);state->streams[kind]=stream;
  if(handler&&queue){
   stream.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0));
   __weak HSStream *weak=stream;dispatch_source_set_event_handler(stream.timer,^{HSStream *current=weak;if(!current.running||current.inFlight)return;
    @autoreleasepool{uint64_t count=0;id data=stream_data(current,&count);if(!data||count==current.lastCount)return;
     current.lastCount=count;current.inFlight=YES;
     [current.queue addOperationWithBlock:^{HSStream *live=weak;@try{if(live.running&&live.handler)live.handler(data,nil);}@finally{live.inFlight=NO;}}];
    }});
   stream_interval(stream,state->intervals[kind]);dispatch_resume(stream.timer);
  }
 }
}
static void motion_stop(id manager,SEL selector){unsigned kind=method_kind(selector);HSMotionState *state=motion_state(manager);@synchronized(state){HSStream *s=state->streams[kind];s.running=NO;if(s.timer)dispatch_source_cancel(s.timer);state->streams[kind]=nil;}}
static void motion_pull(id manager,SEL selector){motion_start(manager,method_kind(selector),nil,nil,CMAttitudeReferenceFrameXArbitraryZVertical);}
static void motion_push(id manager,SEL selector,NSOperationQueue *queue,id handler){motion_start(manager,method_kind(selector),queue,handler,CMAttitudeReferenceFrameXArbitraryZVertical);}
static BOOL supported_frame(CMAttitudeReferenceFrame frame){return frame==CMAttitudeReferenceFrameXArbitraryZVertical||frame==CMAttitudeReferenceFrameXArbitraryCorrectedZVertical||frame==CMAttitudeReferenceFrameXMagneticNorthZVertical;}
static void motion_frame_pull(id manager,SEL selector,CMAttitudeReferenceFrame frame){(void)selector;if(supported_frame(frame))motion_start(manager,3,nil,nil,frame);}
static void motion_frame_push(id manager,SEL selector,CMAttitudeReferenceFrame frame,NSOperationQueue *queue,id handler){(void)selector;if(supported_frame(frame)){motion_start(manager,3,queue,handler,frame);return;}if(queue&&handler){void(^callback)(id,NSError *)=handler;[queue addOperationWithBlock:^{callback(nil,[NSError errorWithDomain:NSCocoaErrorDomain code:NSFeatureUnsupportedError userInfo:nil]);}];}}
static id motion_latest(id manager,SEL selector){uint64_t count;return stream_data(motion_stream(manager,method_kind(selector)),&count);}
static BOOL motion_available(id manager,SEL selector){
 (void)manager;struct slpi_samples_v1 raw;size_t n=sizeof(raw);unsigned kind=method_kind(selector);
 if(sysctlbyname("kern.hakios.slpi_samples",&raw,&n,NULL,0)||n!=sizeof(raw)||raw.version!=1)return NO;
 unsigned required=kind<3?1u<<kind:7;return(raw.valid&required)==required;
}
static BOOL motion_active(id manager,SEL selector){return motion_stream(manager,method_kind(selector)).running;}
static double motion_get_interval(id manager,SEL selector){HSMotionState *s=motion_state(manager);@synchronized(s){return s->intervals[method_kind(selector)];}}
static void motion_set_interval(id manager,SEL selector,double seconds){HSMotionState *s=motion_state(manager);unsigned kind=method_kind(selector);@synchronized(s){s->intervals[kind]=isfinite(seconds)?fmin(1,fmax(.02,seconds)):.02;stream_interval(s->streams[kind],s->intervals[kind]);}}
static CMAttitudeReferenceFrame motion_frames(id obj,SEL sel){if(!motion_available(obj,sel))return 0;return CMAttitudeReferenceFrameXArbitraryZVertical|CMAttitudeReferenceFrameXArbitraryCorrectedZVertical|CMAttitudeReferenceFrameXMagneticNorthZVertical;}

static CLHeading *native_heading(double degrees,hs_vec field,double stamp,double accuracy){
 double wall=NSDate.timeIntervalSinceReferenceDate+stamp-NSProcessInfo.processInfo.systemUptime;
 return native_object(CLHeading.class,@{@"kCLHeadingCodingKeyMagneticHeading":@(degrees),@"kCLHeadingCodingKeyTrueHeading":@(-1),@"kCLHeadingCodingKeyAccuracy":@(accuracy),@"kCLHeadingCodingKeyX":@(field.x),@"kCLHeadingCodingKeyY":@(field.y),@"kCLHeadingCodingKeyZ":@(field.z),@"kCLHeadingCodingKeyTimestamp":@(wall)});
}
/* Diagnostic entry point exercises native heading construction without
 * changing CLLocationManager's location authorization checks. */
CLHeading *HSSensorHeadingSnapshot(void){struct slpi_samples_v1 s;struct hs_pose pose;double stamps[3]={0};if(!read_samples(&s,stamps,&pose)||!pose.heading_valid)return nil;return native_heading(pose.heading,hs_values(&s.mag),stamps[1],pose.accuracy);}
@interface HSHeadingState : NSObject
@property(nonatomic,weak) CLLocationManager *manager;
@property(nonatomic,strong) dispatch_source_t timer;
@property(nonatomic,strong) CLHeading *latest;
@property(nonatomic) uint64_t lastCount;
@property(nonatomic) uint64_t callbacks;
@end
@implementation HSHeadingState
- (void)dealloc{if(_timer)dispatch_source_cancel(_timer);}
@end
static IMP heading_original_start;
static BOOL heading_authorized(CLLocationManager *manager){CLAuthorizationStatus s=manager.authorizationStatus;return s==kCLAuthorizationStatusAuthorizedAlways||s==kCLAuthorizationStatusAuthorizedWhenInUse;}
static id heading_latest(id manager,SEL selector){(void)selector;return((HSHeadingState *)objc_getAssociatedObject(manager,&heading_key)).latest;}
static void heading_stop(id manager,SEL selector){(void)selector;HSHeadingState *s=objc_getAssociatedObject(manager,&heading_key);if(s.timer)dispatch_source_cancel(s.timer);s.timer=nil;objc_setAssociatedObject(manager,&heading_key,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);}
static void heading_start(CLLocationManager *manager,SEL selector){
 sensor_log("sensors-api: heading requested process=%s uid=%u authorization=%d\n",getprogname(),geteuid(),manager.authorizationStatus);
 if(!heading_authorized(manager)){if(heading_original_start)((void(*)(id,SEL))heading_original_start)(manager,selector);return;}
 heading_stop(manager,selector);HSHeadingState *state=[HSHeadingState new];state.manager=manager;
 state.timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
 objc_setAssociatedObject(manager,&heading_key,state,OBJC_ASSOCIATION_RETAIN_NONATOMIC);__weak HSHeadingState *weak=state;
 dispatch_source_set_event_handler(state.timer,^{HSHeadingState *s=weak;CLLocationManager *m=s.manager;if(!m||!heading_authorized(m))return;
  struct slpi_samples_v1 raw;struct hs_pose pose;double stamps[3]={0};if(!read_samples(&raw,stamps,&pose)||!pose.heading_valid||s.lastCount==raw.gyro.count)return;
  double degrees=pose.heading;hs_vec field=hs_values(&raw.mag);
  CLDeviceOrientation orientation=m.headingOrientation;
  if(orientation==CLDeviceOrientationPortraitUpsideDown)degrees+=180;
  if(orientation==CLDeviceOrientationLandscapeLeft)degrees+=90;
  if(orientation==CLDeviceOrientationLandscapeRight)degrees+=270;
  degrees=fmod(degrees+360,360);s.lastCount=raw.gyro.count;
  if(s.latest&&m.headingFilter>0){double delta=fabs(degrees-s.latest.magneticHeading);if(fmin(delta,360-delta)<m.headingFilter)return;}
  CLHeading *heading=native_heading(degrees,field,stamps[1],pose.accuracy);if(!heading)return;s.latest=heading;
  id<CLLocationManagerDelegate> delegate=m.delegate;if([delegate respondsToSelector:@selector(locationManager:didUpdateHeading:)]){
   s.callbacks++;if(s.callbacks<=2||!(s.callbacks%25))sensor_log("sensors-api: heading callback process=%s count=%llu degrees=%.3f\n",getprogname(),s.callbacks,degrees);
   [delegate locationManager:m didUpdateHeading:heading];
  }
 });
 dispatch_source_set_timer(state.timer,DISPATCH_TIME_NOW,100*NSEC_PER_MSEC,5*NSEC_PER_MSEC);dispatch_resume(state.timer);
}

static BOOL install(Class cls,const char *name,IMP replacement,const char *signature,IMP *original){
 SEL selector=sel_registerName(name);Method method=class_getInstanceMethod(cls,selector);
 if(!method||strcmp(method_getTypeEncoding(method),signature)){printf("sensors-api: unsupported signature %s %s\n",class_getName(cls),name);return NO;}
 if(original)*original=method_getImplementation(method);class_replaceMethod(cls,selector,replacement,method_getTypeEncoding(method));return YES;
}
#include "sensor_compass_readout.h"
static IMP private_starts[4];
static void private_start_trace(id manager,SEL selector,NSOperationQueue *queue,id handler){unsigned kind=method_kind(selector);sensor_log("sensors-api: private request process=%s method=%s\n",getprogname(),sel_getName(selector));if(private_starts[kind])((void(*)(id,SEL,id,id))private_starts[kind])(manager,selector,queue,handler);}
static unsigned install_attempts,api_installed;
static void sensor_api_try(void){@autoreleasepool{
 if(__atomic_load_n(&api_installed,__ATOMIC_ACQUIRE))return;
 if(!backend_exists()){if(++install_attempts<60)dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{sensor_api_try();});return;}
 if(__atomic_exchange_n(&api_installed,1,__ATOMIC_ACQ_REL))return;
 Class motion=CMMotionManager.class;unsigned installed=0;
 const char *words[]={"Gyro","Magnetometer","Accelerometer","DeviceMotion"};
 for(unsigned k=0;k<4;k++){
  char name[100];const char *word=words[k];
  snprintf(name,sizeof(name),"is%sAvailable",word);installed+=install(motion,name,(IMP)motion_available,"B16@0:8",NULL);
  snprintf(name,sizeof(name),"is%sActive",word);installed+=install(motion,name,(IMP)motion_active,"B16@0:8",NULL);
  snprintf(name,sizeof(name),"start%sUpdates",word);installed+=install(motion,name,(IMP)motion_pull,"v16@0:8",NULL);
  snprintf(name,sizeof(name),"stop%sUpdates",word);installed+=install(motion,name,(IMP)motion_stop,"v16@0:8",NULL);
  snprintf(name,sizeof(name),"start%sUpdatesToQueue:withHandler:",word);installed+=install(motion,name,(IMP)motion_push,"v32@0:8@16@?24",NULL);
  char lower[40];snprintf(lower,sizeof(lower),"%s",word);lower[0]=(char)(lower[0]+('a'-'A'));
  snprintf(name,sizeof(name),"%sUpdateInterval",lower);installed+=install(motion,name,(IMP)motion_get_interval,"d16@0:8",NULL);
  snprintf(name,sizeof(name),"set%sUpdateInterval:",word);installed+=install(motion,name,(IMP)motion_set_interval,"v24@0:8d16",NULL);
  snprintf(name,sizeof(name),"%s%s",lower,k==3?"":"Data");installed+=install(motion,name,(IMP)motion_latest,"@16@0:8",NULL);
  snprintf(name,sizeof(name),"start%sUpdatesPrivateToQueue:withHandler:",word);
  Method private_method=class_getInstanceMethod(motion,sel_registerName(name));
  if(private_method&&!strcmp(method_getTypeEncoding(private_method),"v32@0:8@16@?24"))installed+=install(motion,name,(IMP)private_start_trace,"v32@0:8@16@?24",&private_starts[k]);
 }
 installed+=install(object_getClass(motion),"availableAttitudeReferenceFrames",(IMP)motion_frames,"Q16@0:8",NULL);
 installed+=install(motion,"startDeviceMotionUpdatesUsingReferenceFrame:",(IMP)motion_frame_pull,"v24@0:8Q16",NULL);
 installed+=install(motion,"startDeviceMotionUpdatesUsingReferenceFrame:toQueue:withHandler:",(IMP)motion_frame_push,"v40@0:8Q16@24@?32",NULL);
 Class location=CLLocationManager.class;
 installed+=install(object_getClass(location),"headingAvailable",(IMP)motion_available,"B16@0:8",NULL);
 installed+=install(location,"startUpdatingHeading",(IMP)heading_start,"v16@0:8",&heading_original_start);
 installed+=install(location,"stopUpdatingHeading",(IMP)heading_stop,"v16@0:8",NULL);
 installed+=install(location,"heading",(IMP)heading_latest,"@16@0:8",NULL);
 if(!strcmp(getprogname(),"Compass"))installed+=compass_readout_install();
 sensor_log("sensors-api: installed=%u process=%s uid=%u backend=SSC-v1\n",installed,getprogname(),geteuid());
}}

__attribute__((constructor)) static void standalone_sensor_start(void){previous_exception=NSGetUncaughtExceptionHandler();NSSetUncaughtExceptionHandler(sensor_exception);sensor_api_try();}
