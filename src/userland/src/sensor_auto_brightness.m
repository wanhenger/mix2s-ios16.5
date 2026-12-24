/* SPDX-License-Identifier: MIT -- actual ALS through the existing WLED bridge.
 * Backboardd only. Uses the native BKEnableALS switch without changing it.
 * Leaves a functioning native automatic-brightness module in control.
 */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <stdarg.h>
#include "sensor_auto_brightness.h"
#include "../../drivers/audio/hakios.slpi-samples.h"
static NSObject *auto_lock;
static __weak id auto_system;
static BOOL auto_screen_on=YES,auto_preference;
static BOOL auto_have_light;
static double auto_lux;
static struct hs_auto_brightness auto_model;
static __thread BOOL auto_applying;
typedef BOOL (*HSBrightnessSet)(id,SEL,id,id);
typedef id (*HSBrightnessCopy)(id,SEL,id) __attribute__((ns_returns_retained));
static HSBrightnessSet auto_original_set;
static HSBrightnessCopy auto_original_copy;
static dispatch_source_t auto_timer;
static unsigned char (*native_auto_enabled)(void);
static NSString *const auto_domain=@"com.hakios.sensors";
static unsigned auto_save_generation;
static void auto_log(const char *format,...){
 char text[384];va_list ap;va_start(ap,format);int n=vsnprintf(text,sizeof(text),format,ap);va_end(ap);
 if(n<=0)return;int fd=open("/dev/console",O_WRONLY|O_CLOEXEC);if(fd>=0){write(fd,text,(size_t)n<sizeof(text)?(size_t)n:sizeof(text)-1);close(fd);}
}
static BOOL automatic_preference(void){
 if(native_auto_enabled)return native_auto_enabled()!=0;
 Boolean exists=false;Boolean enabled=CFPreferencesGetAppBooleanValue(CFSTR("BKEnableALS"),CFSTR("com.apple.backboardd"),&exists);
 return exists?enabled:YES;
}
static BOOL auto_set(id object,SEL selector,id value,id key){
 BOOL result=auto_original_set(object,selector,value,key);double now=NSProcessInfo.processInfo.systemUptime;
 double offset=0;BOOL save=NO;
 @synchronized(auto_lock){
  auto_system=object;
  if(([key isEqual:@"DisplayBrightnessFactor"]||[key isEqual:@"DisplayBrightnessFactorWithFade"])&&[value isKindOfClass:NSNumber.class])auto_screen_on=[value doubleValue]>0;
  if(!auto_applying&&result&&auto_preference&&auto_screen_on&&auto_have_light&&[key isEqual:@"DisplayBrightness"]){
   id number=[value isKindOfClass:NSDictionary.class]?value[@"Brightness"]:value;
   if([number isKindOfClass:NSNumber.class]&&[number doubleValue]>=0&&[number doubleValue]<=1){
    hs_auto_manual(&auto_model,[number doubleValue],auto_lux,now);offset=auto_model.offset;save=YES;
   }
  }
 }
 if(save){
  __block unsigned generation;@synchronized(auto_lock){generation=++auto_save_generation;}
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW,500*NSEC_PER_MSEC),dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{@autoreleasepool{
   @synchronized(auto_lock){if(generation!=auto_save_generation)return;}
   CFPreferencesSetAppValue(CFSTR("AutomaticBrightnessOffset"),(__bridge CFNumberRef)@(offset),(__bridge CFStringRef)auto_domain);
   CFPreferencesAppSynchronize((__bridge CFStringRef)auto_domain);auto_log("sensor-auto: manual adjustment saved offset=%.4f hold=4s\n",offset);
  }});
 }
 return result;
}
static id __attribute__((ns_returns_retained)) auto_copy(id object,SEL selector,id key){
 @synchronized(auto_lock){auto_system=object;}
 return auto_original_copy(object,selector,key);
}
static BOOL synchronize_brightness_ui(float value,double now,float *readback){
 static id controller;static BOOL checked;static double last_sync;
 if(!checked){
  checked=YES;Class cls=objc_getClass("BKDisplayBrightnessController");
  Method singleton=class_getClassMethod(cls,sel_registerName("sharedInstance"));
  Method setter=class_getInstanceMethod(cls,sel_registerName("setBrightnessLevel:reason:options:"));
  Method getter=class_getInstanceMethod(cls,sel_registerName("brightnessLevel"));
  if(singleton&&setter&&getter&&!strcmp(method_getTypeEncoding(singleton),"@16@0:8")&&
    !strcmp(method_getTypeEncoding(setter),"v36@0:8f16@20Q28")&&!strcmp(method_getTypeEncoding(getter),"f16@0:8"))
   controller=((id(*)(id,SEL))objc_msgSend)(cls,sel_registerName("sharedInstance"));
 }
 if(!controller)return NO;
 if(now-last_sync>=.1){
  last_sync=now;
  /* 20F66 option bit 2 publishes the native brightness value and Darwin
   * notification without requesting another hardware write (bit 1). */
  ((void(*)(id,SEL,float,id,NSUInteger))objc_msgSend)(controller,sel_registerName("setBrightnessLevel:reason:options:"),value,@"MIX2S ambient light",1u<<2);
 }
 *readback=((float(*)(id,SEL))objc_msgSend)(controller,sel_registerName("brightnessLevel"));return YES;
}
static void automatic_tick(void){@autoreleasepool{
 struct slpi_environment_v1 light;size_t n=sizeof(light);int stage=0,level=0;size_t z=sizeof(stage),b=sizeof(level);
 BOOL have=!sysctlbyname("kern.hakios.slpi_stage",&stage,&z,NULL,0)&&stage==6&&
  !sysctlbyname("kern.hakios.slpi_environment",&light,&n,NULL,0)&&n==sizeof(light)&&light.version==1&&
  light.valid==1&&light.light.count&&light.light.ticks&&light.light.accuracy>0&&
  !sysctlbyname("kern.mi8_brightness",&level,&b,NULL,0)&&b==sizeof(level)&&level>=16&&level<=4095;
 float lux=0;if(have)memcpy(&lux,&light.light.lux,4);
 have=have&&isfinite(lux)&&lux>=0&&lux<=1000000;
 BOOL enabled=automatic_preference();id system=nil;BOOL visible;
 @synchronized(auto_lock){auto_preference=enabled;auto_have_light=have;if(have)auto_lux=lux;system=auto_system;visible=auto_screen_on;}
 static int last_enabled=-1,last_visible=-1;static unsigned missing;
 if(last_enabled!=enabled||last_visible!=visible){auto_log("sensor-auto: native switch=%d display=%d\n",enabled,visible);last_enabled=enabled;last_visible=visible;}
 if(!system){if(missing++<3)auto_log("sensor-auto: waiting for native brightness controller\n");return;}
 if(!have){@synchronized(auto_lock){auto_model.initialized=false;}return;}
 static BOOL native_supported;static double native_check;
 double now=NSProcessInfo.processInfo.systemUptime;
 if(now-native_check>5){
  native_check=now;SEL selector=sel_registerName("isAlsSupported");Method method=class_getInstanceMethod([system class],selector);
  native_supported=method&&!strcmp(method_getTypeEncoding(method),"B16@0:8")?((BOOL(*)(id,SEL))objc_msgSend)(system,selector):NO;
 }
 double target=0;BOOL change;
 @synchronized(auto_lock){change=hs_auto_step(&auto_model,lux,(level-16)/4079.0,enabled&&!native_supported&&have,visible,now,&target);}
 if(!change)return;
 auto_applying=YES;BOOL result=NO;
 @try{result=((HSBrightnessSet)objc_msgSend)(system,sel_registerName("setProperty:forKey:"),@{@"Brightness":@(target),@"Commit":@YES},@"DisplayBrightness");}
 @finally{auto_applying=NO;}
 int actual=0;size_t bytes=sizeof(actual);int readback=sysctlbyname("kern.mi8_brightness",&actual,&bytes,NULL,0);
 float ui=0;BOOL synced=result&&!readback?synchronize_brightness_ui((actual-16)/4079.0,now,&ui):NO;
 static unsigned writes;
 if(++writes<=16||!(writes%60)||!result)auto_log("sensor-auto: lux=%.2f target=%.4f WLED=%d previous=%d setter=%d readback=%d UI=%.4f synced=%d\n",lux,target,actual,level,result,readback,ui,synced);
}}
__attribute__((constructor)) static void automatic_brightness_start(void){@autoreleasepool{
 if(strcmp(getprogname(),"backboardd"))return;
 Class cls=objc_getClass("BrightnessSystem");SEL set=sel_registerName("setProperty:forKey:"),copy=sel_registerName("copyPropertyForKey:");
 Method setter=class_getInstanceMethod(cls,set),getter=class_getInstanceMethod(cls,copy);
 if(!setter||!getter||strcmp(method_getTypeEncoding(setter),"B32@0:8@16@24")||strcmp(method_getTypeEncoding(getter),"@24@0:8@16"))return;
 auto_lock=[NSObject new];
 CFTypeRef saved=CFPreferencesCopyAppValue(CFSTR("AutomaticBrightnessOffset"),(__bridge CFStringRef)auto_domain);
 if(saved){double value=0;if(CFGetTypeID(saved)==CFNumberGetTypeID()&&CFNumberGetValue(saved,kCFNumberDoubleType,&value)&&isfinite(value)&&fabs(value)<=.5)auto_model.offset=value;CFRelease(saved);}
 void *accessibility=dlopen("/usr/lib/libAccessibility.dylib",RTLD_NOW|RTLD_LOCAL);
 if(accessibility)native_auto_enabled=dlsym(accessibility,"_AXSAutoBrightnessEnabled");
 auto_original_set=(HSBrightnessSet)method_getImplementation(setter);auto_original_copy=(HSBrightnessCopy)method_getImplementation(getter);
 class_replaceMethod(cls,set,(IMP)auto_set,method_getTypeEncoding(setter));class_replaceMethod(cls,copy,(IMP)auto_copy,method_getTypeEncoding(getter));
 auto_timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
 dispatch_source_set_timer(auto_timer,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),NSEC_PER_SEC/30,NSEC_PER_MSEC);
 dispatch_source_set_event_handler(auto_timer,^{automatic_tick();});dispatch_resume(auto_timer);
 auto_log("sensor-auto: ALS to WLED bridge installed; preference=BKEnableALS power=stock\n");
}}
