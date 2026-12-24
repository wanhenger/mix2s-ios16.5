/* Native Settings presentation for Polaris; preserve the platform setters. */
#import <Foundation/Foundation.h>
#include <objc/runtime.h>
#include <objc/message.h>
#include <fcntl.h>
#include <unistd.h>
static IMP device_specifiers;
static BOOL device_display_installed,device_about_installed;
static void device_note(NSString *text){
 int fd=open("/dev/console",O_WRONLY|O_CLOEXEC);
 if(fd>=0){dprintf(fd,"settings-device: %s\n",text.UTF8String);close(fd);}
}
static id device_model(id object,SEL selector){(void)object;(void)selector;device_note(@"model getter returned MIX2 S");return @"MIX2 S";}
static id device_model_number(id object,SEL selector){(void)object;(void)selector;device_note(@"model number getter returned By_zkken");return @"By_zkken";}
static id device_display(id object,SEL selector){
 NSArray *original=((id(*)(id,SEL))device_specifiers)(object,selector);
 if(![original isKindOfClass:NSArray.class])return original;
 SEL identifier=sel_registerName("identifier");
 for(id spec in original)if([spec respondsToSelector:identifier]&&
  [((id(*)(id,SEL))objc_msgSend)(spec,identifier) isEqual:@"AUTO_BRIGHTNESS"]){device_note(@"native AUTO_BRIGHTNESS present");return original;}
 Class cls=objc_getClass("PSSpecifier");
 SEL make=sel_registerName("preferenceSpecifierNamed:target:set:get:detail:cell:edit:");
 if(![cls respondsToSelector:make])return original;
 NSBundle *bundle=[NSBundle bundleForClass:[object class]];
 NSString *label=[bundle localizedStringForKey:@"AUTO_BRIGHTNESS" value:@"自动亮度调节" table:@"DisplayFilterSettings"];
 id spec=((id(*)(id,SEL,id,id,SEL,SEL,Class,NSInteger,Class))objc_msgSend)(cls,make,label,object,
  sel_registerName("setAutoBrightnessEnabled:specifier:"),sel_registerName("autoBrightnessEnabled:"),Nil,6,Nil);
 if(!spec)return original;
 ((void(*)(id,SEL,id))objc_msgSend)(spec,sel_registerName("setIdentifier:"),@"AUTO_BRIGHTNESS");
 NSMutableArray *result=[original mutableCopy];
 id group=((id(*)(id,SEL))objc_msgSend)(cls,sel_registerName("emptyGroupSpecifier"));
 if(group)[result addObject:group];[result addObject:spec];
 /* PSListController's table also reads its cached array directly. */
 if(class_getInstanceVariable([object class],"_specifiers"))
  [object setValue:result forKey:@"_specifiers"];
 device_note(@"restored AUTO_BRIGHTNESS with native getter/setter");return result;
}
void hs_settings_device_install(void){
 if(!device_about_installed){
  Class cls=objc_getClass("PSGAboutDataSource");SEL sel=sel_registerName("_modelNameString");Method m=class_getInstanceMethod(cls,sel);
  if(m&&!strcmp(method_getTypeEncoding(m),"@16@0:8")){
   class_replaceMethod(cls,sel,(IMP)device_model,method_getTypeEncoding(m));
   for(NSString *name in @[@"_modelRegionString",@"_regulatoryModelNumberString"]){
    SEL number=NSSelectorFromString(name);Method method=class_getInstanceMethod(cls,number);
    if(method&&!strcmp(method_getTypeEncoding(method),"@16@0:8"))
     class_replaceMethod(cls,number,(IMP)device_model_number,method_getTypeEncoding(method));
   }
   device_about_installed=YES;device_note(@"About model=MIX2 S number=By_zkken");
  }
 }
 if(!device_display_installed){
  Class cls=objc_getClass("AXDisplayController");SEL sel=sel_registerName("specifiers");Method m=class_getInstanceMethod(cls,sel);
  if(m&&!strcmp(method_getTypeEncoding(m),"@16@0:8")&&
   class_getInstanceMethod(cls,sel_registerName("setAutoBrightnessEnabled:specifier:"))&&
   class_getInstanceMethod(cls,sel_registerName("autoBrightnessEnabled:"))){
   device_specifiers=method_getImplementation(m);class_replaceMethod(cls,sel,(IMP)device_display,method_getTypeEncoding(m));
   device_display_installed=YES;device_note(@"native display specifier guard installed");
#ifdef SETTINGS_DEVICE_PROBE
   dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_main_queue(),^{
    id controller=[[cls alloc] init];
    NSArray *specs=((id(*)(id,SEL))objc_msgSend)(controller,sel);
    id found=nil;unsigned count=0;
    for(id item in specs)if([((id(*)(id,SEL))objc_msgSend)(item,sel_registerName("identifier")) isEqual:@"AUTO_BRIGHTNESS"]){found=item;count++;}
    device_note([NSString stringWithFormat:@"PROBE switch-count=%u",count]);
    if(count!=1)return;
    SEL get=sel_registerName("autoBrightnessEnabled:"),set=sel_registerName("setAutoBrightnessEnabled:specifier:");
    NSNumber *prior=((id(*)(id,SEL,id))objc_msgSend)(controller,get,found);
    ((void(*)(id,SEL,id,id))objc_msgSend)(controller,set,@NO,found);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
     id off=((id(*)(id,SEL,id))objc_msgSend)(controller,get,found);device_note([NSString stringWithFormat:@"PROBE off=%@",off]);
     ((void(*)(id,SEL,id,id))objc_msgSend)(controller,set,@YES,found);
     dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
      id on=((id(*)(id,SEL,id))objc_msgSend)(controller,get,found);device_note([NSString stringWithFormat:@"PROBE on=%@ restore=%@",on,prior]);
      ((void(*)(id,SEL,id,id))objc_msgSend)(controller,set,prior,found);
     });
    });
   });
#endif
  }
 }
}
