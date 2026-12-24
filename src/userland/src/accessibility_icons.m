/* SPDX-License-Identifier: MIT -- preserve native Accessibility icon pixels.
 * Normalize bundled icons returned by imageForKey: to CPU BGRA pixels.
 */
#import <UIKit/UIKit.h>
#include <CoreGraphics/CoreGraphics.h>
#include <objc/runtime.h>
#include <fcntl.h>
#include <unistd.h>
static IMP original_icon_for_key;
static bool icons_installed;
static IMP original_bundle_load,original_bundle_load_error,original_bundle_principal;
static __thread unsigned bundle_load_depth;
extern void hs_settings_device_install(void);
static void icon_log(NSString *text){
 int fd=open("/dev/console",O_WRONLY|O_CLOEXEC);if(fd>=0){dprintf(fd,"accessibility-icons: %s\n",text.UTF8String);close(fd);}
}
static UIImage *normalized_icon(UIViewController *controller,SEL selector,NSString *name){
 UIImage *source=((id(*)(id,SEL,id))original_icon_for_key)(controller,selector,name);
 if(![@[@"VoiceOver",@"Zoom",@"Speech",@"SwitchControl",@"Guided Access"] containsObject:name])return source;
 CGImageRef image=source.CGImage;
 if(image&&source.imageOrientation==UIImageOrientationUp){
  CGFloat scale=UIScreen.mainScreen.scale;if(scale<1||scale>4)scale=3;
  size_t side=(size_t)ceil(29*scale);CGColorSpaceRef color=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context=CGBitmapContextCreate(NULL,side,side,8,side*4,color,kCGBitmapByteOrder32Little|kCGImageAlphaPremultipliedFirst);
  CGColorSpaceRelease(color);
  if(context){
   CGRect rect=CGRectMake(0,0,side,side);CGPathRef clip=CGPathCreateWithRoundedRect(rect,6.4*scale,6.4*scale,NULL);
   CGContextAddPath(context,clip);CGContextClip(context);CGPathRelease(clip);
   CGContextSetInterpolationQuality(context,kCGInterpolationHigh);CGContextDrawImage(context,rect,image);
   CGImageRef normalized=CGBitmapContextCreateImage(context);
   if(normalized){
    UIImage *result=[[UIImage imageWithCGImage:normalized scale:scale orientation:UIImageOrientationUp] imageWithRenderingMode:UIImageRenderingModeAlwaysOriginal];
    static unsigned reports;if(reports++<12){
     const unsigned char *p=CGBitmapContextGetData(context);size_t at=(side/2*side+side/6)*4;
     icon_log([NSString stringWithFormat:@"asset=%@ source-bpp=%zu alpha=%u normalized=%zux%zu RGB=%u/%u/%u",name,CGImageGetBitsPerPixel(image),(unsigned)CGImageGetAlphaInfo(image),side,side,p[at+2],p[at+1],p[at]]);
    }
    CGImageRelease(normalized);CGContextRelease(context);return result;
   }
   CGContextRelease(context);
  }
 }
 return source;
}
static void icons_try_install(const char *trigger){
 hs_settings_device_install();
 if(icons_installed)return;Class cls=objc_getClass("AccessibilitySettingsController");SEL selector=sel_registerName("imageForKey:");
 Method method=class_getInstanceMethod(cls,selector);
 if(!method||strcmp(method_getTypeEncoding(method),"@24@0:8@16"))return;
 original_icon_for_key=method_getImplementation(method);class_replaceMethod(cls,selector,(IMP)normalized_icon,method_getTypeEncoding(method));
 icons_installed=true;icon_log([NSString stringWithFormat:@"five native imageForKey icons normalized synchronously trigger=%s",trigger]);
}
static void icons_bundle_return(NSBundle *bundle,const char *trigger){
 (void)bundle;icons_try_install(trigger);
}
static BOOL icons_bundle_load(NSBundle *bundle,SEL selector){
 BOOL loaded=NO;bundle_load_depth++;
 @try{loaded=((BOOL(*)(id,SEL))original_bundle_load)(bundle,selector);}
 @finally{bundle_load_depth--;}
 if(loaded&&!bundle_load_depth)icons_bundle_return(bundle,"NSBundle.load return");return loaded;
}
static BOOL icons_bundle_load_error(NSBundle *bundle,SEL selector,NSError **error){
 BOOL loaded=NO;bundle_load_depth++;
 @try{loaded=((BOOL(*)(id,SEL,NSError **))original_bundle_load_error)(bundle,selector,error);}
 @finally{bundle_load_depth--;}
 if(loaded&&!bundle_load_depth)icons_bundle_return(bundle,"NSBundle.loadAndReturnError return");return loaded;
}
static Class icons_bundle_principal(NSBundle *bundle,SEL selector){
 Class result=((Class(*)(id,SEL))original_bundle_principal)(bundle,selector);
 /* Preferences asks for the bundle's principal class before instantiating
  * its list controller. Install here before that first specifier generation,
  * including when CFBundle loaded the executable without NSBundle.load. */
 icons_bundle_return(bundle,"NSBundle.principalClass return");return result;
}
static BOOL icons_bundle_hook(const char *name,IMP replacement,const char *encoding,IMP *original){
 Class cls=NSBundle.class;SEL selector=sel_registerName(name);Method method=class_getInstanceMethod(cls,selector);
 if(!method||strcmp(method_getTypeEncoding(method),encoding))return NO;
 *original=method_getImplementation(method);class_replaceMethod(cls,selector,replacement,method_getTypeEncoding(method));return YES;
}
__attribute__((constructor)) static void accessibility_icons_start(void){
 if(strcmp(getprogname(),"Preferences"))return;icons_try_install("constructor");
 unsigned hooks=0;
 hooks+=icons_bundle_hook("load",(IMP)icons_bundle_load,"B16@0:8",&original_bundle_load);
 hooks+=icons_bundle_hook("loadAndReturnError:",(IMP)icons_bundle_load_error,"B24@0:8^@16",&original_bundle_load_error);
 hooks+=icons_bundle_hook("principalClass",(IMP)icons_bundle_principal,"#16@0:8",&original_bundle_principal);
 icon_log([NSString stringWithFormat:@"first-load hooks=%u; waiting for native Accessibility bundle",hooks]);
}
