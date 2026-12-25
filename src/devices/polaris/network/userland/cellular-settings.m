/* Native Preferences on 20F66. The standalone status build has no setters.
 * The network target supplies the optional control rows and a second panel. */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include "cellular-sysctl.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
@interface NSObject (PVPreferences)
+(id)preferenceSpecifierNamed:(NSString *)name target:(id)target set:(SEL)set get:(SEL)get detail:(Class)detail cell:(NSInteger)cell edit:(Class)edit;
+(id)groupSpecifierWithName:(NSString *)name;
-(id)propertyForKey:(NSString *)key;
-(void)setProperty:(id)value forKey:(NSString *)key;
-(void)setIdentifier:(NSString *)identifier;
-(void)reloadSpecifiers;
-(UITableView *)table;
@end
static Class panelClass;
static char timerKey,snapshotKey;
static void cellNote(NSString *s){
 int fd=open("/dev/console",O_WRONLY|O_NOCTTY|O_CLOEXEC);
 if(fd>=0){dprintf(fd,"cellular-settings: %s\n",s.UTF8String);close(fd);}
}
static NSArray<NSString *> *statusValues(void){
 struct pv_cellular_snapshot s=pv_cellular_status();
 if(s.phase==PVCellAirplane)return @[@"—",@"飞行模式",@"无服务",@"—",@"—",@"—",@"—"];
 if(s.phase!=PVCellLive)return @[@"—",@"正在查询",@"—",@"—",@"—",@"—",@"—"];
 NSString *carrier=s.carrier[0]?[NSString stringWithUTF8String:s.carrier]:nil;
 if(!carrier)carrier=@"未知";
 NSString *network=s.radio==8?@"4G LTE":s.radio==5?@"3G UMTS":s.radio==4?@"2G GSM":@"未知";
 NSString *signal=s.dbm==PVCellUnknown?@"未知":[NSString stringWithFormat:@"%d dBm",s.dbm];
 NSString *ims=s.registration<0?@"未上报":@[@"未注册",@"正在注册",@"已注册",@"受限注册"][s.registration];
 NSString *bearer=s.pdp==PVCellHidden?@"—":s.pdp<0?@"未上报":@[@"未连接",@"已连接"][s.pdp];
 NSString *service=s.voice==PVCellHidden?@"—":s.voice<0?@"未上报":@[@"不可用",@"受限",@"可用"][s.voice];
 return @[carrier,@"已注册",network,signal,ims,bearer,service];
}
static NSString *readValue(id self,SEL sel,id spec){
 (void)sel;NSNumber *index=[spec propertyForKey:@"pvIndex"];
 NSArray *values=objc_getAssociatedObject(self,&snapshotKey);
 if(!index || index.unsignedIntegerValue>=values.count)return @"—";
 return values[index.unsignedIntegerValue];
}
static NSArray *panelSpecs(id self,SEL sel){
 (void)sel;
 // PSListController clears this ivar before reloadSpecifiers, then reads it
 // directly to compute its group indexes and number of rows in each section.
 NSArray *cached=[self valueForKey:@"_specifiers"];
 if(cached.count)return cached;
 if(!objc_getAssociatedObject(self,&snapshotKey))
  objc_setAssociatedObject(self,&snapshotKey,statusValues(),OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 Class spec=NSClassFromString(@"PSSpecifier");NSMutableArray *rows=[NSMutableArray array];
#ifdef POLARIS_MOBILE_NETWORK
 mobileRows(self,rows);
 if(mobileIsHotspot(self)){
  [self setValue:rows forKey:@"_specifiers"];
  return rows;
 }
#endif
 NSArray *names=@[@"运营商",@"网络注册",@"网络类型",@"信号强度",@"IMS 注册",@"IMS 数据连接",@"IMS 语音"];
 for(NSUInteger i=0;i<names.count;i++){
  if(i==0 || i==4){
   NSObject *group=[spec groupSpecifierWithName:i?@"通话服务":@"当前网络"];
   if(i)[group setProperty:@"以上状态由基带上报。通过 4G 通话还需要运营商提供 VoLTE 服务。" forKey:@"footerText"];
   [rows addObject:group];
  }
  NSObject *row=[spec preferenceSpecifierNamed:names[i] target:self set:NULL get:sel_registerName("pvCellularValue:") detail:Nil cell:4 edit:Nil];
  [row setIdentifier:[NSString stringWithFormat:@"PV_CELL_%lu",(unsigned long)i]];
  [row setProperty:@(i) forKey:@"pvIndex"];[rows addObject:row];
 }
 [self setValue:rows forKey:@"_specifiers"];
 return rows;
}
static void refreshPanel(id self){
#ifdef POLARIS_MOBILE_NETWORK
 mobileRead(self);
 if(mobileIsHotspot(self))return;
#endif
 NSArray *next=statusValues();
 if([next isEqual:objc_getAssociatedObject(self,&snapshotKey)])return;
 objc_setAssociatedObject(self,&snapshotKey,next,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
 [self reloadSpecifiers];
}
static void appear(id self,SEL sel,BOOL animated){
 struct objc_super parent={self,class_getSuperclass(panelClass)};
 ((void(*)(struct objc_super *,SEL,BOOL))objc_msgSendSuper)(&parent,sel,animated);
 NSString *title=@"蜂窝网络";
#ifdef POLARIS_MOBILE_NETWORK
 if(mobileIsHotspot(self))title=@"个人热点";
 mobilePrepare(self);
#endif
 [(UIViewController *)self setTitle:title];
 refreshPanel(self);
}
static void appeared(id self,SEL sel,BOOL animated){
 struct objc_super parent={self,class_getSuperclass(panelClass)};
 ((void(*)(struct objc_super *,SEL,BOOL))objc_msgSendSuper)(&parent,sel,animated);
 __weak UIViewController *weakPanel=self;
 dispatch_async(dispatch_get_main_queue(),^{
  UIViewController *panel=weakPanel;if(!panel || !panel.viewIfLoaded.window)return;
  UITableView *table=[panel table];[table layoutIfNeeded];
  NSInteger sections=table.numberOfSections,rows=0;
  for(NSInteger i=0;i<sections;i++)rows+=[table numberOfRowsInSection:i];
  NSUInteger details=0;
  for(UITableViewCell *cell in table.visibleCells)if(cell.detailTextLabel.text.length)details++;
  cellNote([NSString stringWithFormat:@"panel sections=%ld rows=%ld visible=%lu details=%lu",(long)sections,(long)rows,(unsigned long)table.visibleCells.count,(unsigned long)details]);
 });
 [(NSTimer *)objc_getAssociatedObject(self,&timerKey) invalidate];
 NSTimer *timer=[NSTimer scheduledTimerWithTimeInterval:3 repeats:YES block:^(NSTimer *t){
  UIViewController *panel=weakPanel;
  if(!panel || !panel.viewIfLoaded.window){[t invalidate];return;}
  if(UIApplication.sharedApplication.applicationState==UIApplicationStateActive)refreshPanel(panel);
 }];
 objc_setAssociatedObject(self,&timerKey,timer,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}
static void disappeared(id self,SEL sel,BOOL animated){
 [(NSTimer *)objc_getAssociatedObject(self,&timerKey) invalidate];
 objc_setAssociatedObject(self,&timerKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
#ifdef POLARIS_MOBILE_NETWORK
 mobileHide(self);
#endif
 struct objc_super parent={self,class_getSuperclass(panelClass)};
 ((void(*)(struct objc_super *,SEL,BOOL))objc_msgSendSuper)(&parent,sel,animated);
}
static UIImage *panelIcon(NSString *symbol){
 UIImageSymbolConfiguration *config=[UIImageSymbolConfiguration configurationWithPointSize:18 weight:UIImageSymbolWeightMedium];
 UIImage *glyph=[[UIImage systemImageNamed:symbol withConfiguration:config] imageWithTintColor:UIColor.whiteColor renderingMode:UIImageRenderingModeAlwaysOriginal];
 if(!glyph)return nil;
 UIGraphicsImageRenderer *renderer=[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(29,29)];
 return [[renderer imageWithActions:^(UIGraphicsImageRendererContext *ctx){
  (void)ctx;[UIColor.systemGreenColor setFill];[[UIBezierPath bezierPathWithRoundedRect:CGRectMake(0,0,29,29) cornerRadius:6.5] fill];
  CGFloat ratio=MIN(23/glyph.size.width,21/glyph.size.height);
  CGFloat w=ratio*glyph.size.width,h=ratio*glyph.size.height;
  [glyph drawInRect:CGRectMake((29-w)/2,(29-h)/2,w,h)];
 }] imageWithRenderingMode:UIImageRenderingModeAlwaysOriginal];
}
static NSArray *(*oldSpecs)(id,SEL);
static NSArray *rootSpecs(id self,SEL sel){
 NSArray *original=oldSpecs(self,sel);if(![original isKindOfClass:NSArray.class] || !original.count)return original;
#ifdef POLARIS_MOBILE_NETWORK
 return mobileRoot(self,original);
#else
 NSUInteger position=NSNotFound;
 for(NSUInteger i=0;i<original.count;i++){
  NSString *key=[original[i] propertyForKey:@"id"];
  if(!key)continue;
  if([@[@"MOBILE_DATA_SETTINGS_ID",@"CELLULAR",@"Cellular",@"MOBILE_DATA_SETTINGS"] containsObject:key])return original;
  if([@[@"WIFI",@"Bluetooth",@"BLUETOOTH"] containsObject:key])position=i+1;
 }
 NSMutableArray *rows=[original mutableCopy];
 NSObject *row=[NSClassFromString(@"PSSpecifier") preferenceSpecifierNamed:@"蜂窝网络" target:self set:NULL get:NULL detail:panelClass cell:1 edit:Nil];
 if(!row)return original;
 [row setIdentifier:@"MOBILE_DATA_SETTINGS_ID"];
 UIImage *icon=panelIcon(@"antenna.radiowaves.left.and.right");if(icon)[row setProperty:icon forKey:@"iconImage"];
 [rows insertObject:row atIndex:position==NSNotFound?MIN((NSUInteger)3,rows.count):position];
 [self setValue:rows forKey:@"_specifiers"];
 cellNote(@"native entry added");return rows;
#endif
}
__attribute__((constructor)) static void installCellular(void){
 if(strcmp(getprogname(),"Preferences"))return;
 @autoreleasepool {
  dlopen("/System/Library/PrivateFrameworks/PreferencesUI.framework/PreferencesUI",RTLD_NOW);
  Class root=NSClassFromString(@"PSUIPrefsListController"),base=NSClassFromString(@"PSListController");
  Method m=class_getInstanceMethod(root,@selector(specifiers));
  if(!m || strcmp(method_getTypeEncoding(m),"@16@0:8") || !base || !class_getInstanceVariable(base,"_specifiers") ||
     !class_getInstanceMethod(base,@selector(table)) || !class_getClassMethod(NSClassFromString(@"PSSpecifier"),@selector(groupSpecifierWithName:)) ||
     !class_getInstanceMethod(NSClassFromString(@"PSSpecifier"),@selector(setIdentifier:))){
   cellNote(@"native Settings ABI unavailable");return;
  }
  panelClass=objc_allocateClassPair(base,"PVCellularSettings",0);if(!panelClass)return;
  class_addMethod(panelClass,@selector(specifiers),(IMP)panelSpecs,"@16@0:8");
  class_addMethod(panelClass,sel_registerName("pvCellularValue:"),(IMP)readValue,"@24@0:8@16");
  class_addMethod(panelClass,@selector(viewWillAppear:),(IMP)appear,"v20@0:8B16");
  class_addMethod(panelClass,@selector(viewDidAppear:),(IMP)appeared,"v20@0:8B16");
  class_addMethod(panelClass,@selector(viewDidDisappear:),(IMP)disappeared,"v20@0:8B16");
#ifdef POLARIS_MOBILE_NETWORK
  mobileInstallMethods(panelClass);
#endif
  objc_registerClassPair(panelClass);
#ifdef POLARIS_MOBILE_NETWORK
  if(!mobileRegisterHotspot(base))return;
#endif
  oldSpecs=(void *)method_getImplementation(m);class_replaceMethod(root,@selector(specifiers),(IMP)rootSpecs,method_getTypeEncoding(m));
  cellNote(@"native Settings integration ready");
 }
}
