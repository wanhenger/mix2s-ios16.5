/* Permit legacy File Provider libraries on the port's HFSX home volume. */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <sys/mount.h>
#include <stdlib.h>
#include <string.h>
static BOOL(*originalEligible)(id,SEL,const struct statfs *);
static BOOL eligibleHome(id self,SEL cmd,const struct statfs *volume){
 struct statfs home;
 if(volume&&!strcmp(volume->f_fstypename,"hfs")&&statfs("/private/var/mobile",&home)==0&&
    !memcmp(&volume->f_fsid,&home.f_fsid,sizeof(fsid_t))&&
    (!strcmp(volume->f_mntonname,"/private/var")||!strcmp(volume->f_mntonname,"/var"))){
  return YES;
 }
 return originalEligible(self,cmd,volume);
}

__attribute__((constructor)) static void install(void){
    if(!strcmp(getprogname(),"fileproviderd")){
        Method method=class_getInstanceMethod(objc_getClass("FPDVolume"),sel_registerName("isEligibleForFPFS:"));
        if(method)originalEligible=(void *)method_setImplementation(method,(IMP)eligibleHome);
    }
}
