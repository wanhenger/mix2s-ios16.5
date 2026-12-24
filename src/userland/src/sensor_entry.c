/* SPDX-License-Identifier: MIT -- keep existing camera/brightness images intact. */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
extern const char *getprogname(void);
#ifdef SENSOR_MG_CAPABILITY
#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#include "../../drivers/audio/hakios.slpi-samples.h"
extern Boolean MGGetBoolAnswer(CFStringRef key);
static Boolean sensor_capability(CFStringRef key){
 if(key&&CFEqual(key,CFSTR("ambient-light-sensor"))){
  /* Capability is stable while SLPI starts or temporarily has no samples. */
  int stage=0,brightness=0;size_t z=sizeof(stage),b=sizeof(brightness);
  if(!sysctlbyname("kern.hakios.slpi_stage",&stage,&z,NULL,0)&&
     !sysctlbyname("kern.mi8_brightness",&brightness,&b,NULL,0))return true;
 }
 return MGGetBoolAnswer(key);
}
__attribute__((used)) static const struct {const void *replacement,*original;}
sensor_capability_interpose[] __attribute__((section("__DATA,__interpose")))={
 {(const void *)sensor_capability,(const void *)MGGetBoolAnswer}
};
#endif
static void load(const char *path){
 if(!dlopen(path,RTLD_NOW|RTLD_GLOBAL))dprintf(2,"sensor-entry: failed %s: %s\n",path,dlerror());
}
__attribute__((constructor)) static void sensor_entry(void){
 const char *name=getprogname();if(!name)return;
 if(!strcmp(name,"backboardd")){load("/polaris/b");load("/polaris/sensor-hid.dylib");load("/polaris/sensor-auto.dylib");}
 else if(!strcmp(name,"Camera"))load("/polaris/v");
 else if(!strcmp(name,"Compass")||!strcmp(name,"sp"))load("/polaris/y");
#ifdef SENSOR_MG_CAPABILITY
 else {load("/polaris/j");if(!strcmp(name,"Preferences"))load("/polaris/accessibility-icons.dylib");}
#endif
}
