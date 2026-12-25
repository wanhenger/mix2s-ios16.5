/* Compile the same 20F66 Preferences adapter as the status-only build. */
#import <UIKit/UIKit.h>
#include "mobile-control.h"
#define POLARIS_MOBILE_NETWORK 1
static BOOL mobileIsHotspot(id);
static void mobileRows(id, NSMutableArray *);
static void mobileRead(id);
static void mobileHide(id);
static void mobilePrepare(id);
static NSArray *mobileRoot(id, NSArray *);
static void mobileInstallMethods(Class);
static BOOL mobileRegisterHotspot(Class);
#include "cellular-settings.m"

static Class sharingClass;
static char valuesKey, pendingKey, activeKey;
static BOOL mobileIsHotspot(id panel) { return [panel isKindOfClass:sharingClass]; }

static NSString *errorText(int code) {
    switch(code) {
        case ENETDOWN: return @"请先关闭飞行模式，打开蜂窝数据并等待网络连接。";
        case ENXIO: case ENODEV: return @"无线设备尚未就绪，请稍后再试。";
        case EBUSY: return @"无线网络正在切换，请稍后再试。";
        case EINVAL: return @"密码须由 8 至 63 个可打印的英文字符组成。";
        case ENOTCONN: return @"无法连接到网络设置服务。";
        case EOPNOTSUPP: return @"当前无线固件不支持热点模式。";
        default: return [NSString stringWithFormat:@"操作未完成（错误 %d）。",code];
    }
}
static void notifyPanel(UIViewController *panel,NSString *text) {
    if (!panel.viewIfLoaded.window || panel.presentedViewController) return;
    UIAlertController *a=[UIAlertController alertControllerWithTitle:@"网络设置" message:text
        preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
    [panel presentViewController:a animated:YES completion:nil];
}
static NSArray *mobileValues(struct pn_reply r, BOOL hotspot) {
    if (r.enabled<0 || r.up<0 || r.airplane<0)
        return @[@NO,@"服务不可用",@NO,@"—",@"—",@NO,@NO];
    NSString *connection= r.airplane ? @"飞行模式" : !r.enabled ? @"已关闭" :
        !r.up ? @"等待数据连接" : r.configured ? @"已获取 IPv4 地址" : @"正在获取地址";
    if (r.enabled && !r.airplane && !r.up) {
        switch (r.waiting) {
            case 1: connection=@"等待归属网络"; break;
            case 2: connection=@"数据硬件未就绪"; break;
            case 3: connection=@"正在准备数据接口"; break;
            case 4: connection=@"正在连接运营商"; break;
            case 5: connection=@"连接失败，稍后重试"; break;
        }
    }
    NSString *ap=nil;
    switch (r.share) {
        case PN_OFF: ap=r.airplane?@"飞行模式":!r.enabled?@"请先开蜂窝数据":!r.up?connection:@"已关闭"; break;
        case PN_STARTING: ap=@"正在开启"; break;
        case PN_ADVERTISING: ap=@"等待设备加入"; break;
        case PN_CLIENT: ap=@"已连接 1 台设备"; break;
        case PN_STOPPING: ap=@"正在关闭"; break;
        case -EOPNOTSUPP: ap=@"固件不支持热点"; break;
        case -EACCES: ap=@"没有可用信道"; break;
        case -ENXIO: case -ENODEV: ap=@"无线设备未就绪"; break;
        default: ap=[NSString stringWithFormat:@"开启失败（%d）",abs(r.share)]; break;
    }
    NSString *key=(hotspot && r.password[0])?[NSString stringWithUTF8String:r.password]:nil;
    return @[@(r.enabled==1),connection,@(r.share>=PN_STARTING && r.share<=PN_CLIENT),
             ap,key?:@"—",@(r.up==1 && r.enabled==1 && !r.airplane),@YES];
}
static dispatch_queue_t controlQueue(void) {
    static dispatch_once_t token;
    static dispatch_queue_t queue;
    dispatch_once(&token,^{queue=dispatch_queue_create("org.hakios.mobile.settings",DISPATCH_QUEUE_SERIAL);});
    return queue;
}
static void mobileRequest(UIViewController *panel, struct pn_request request) {
    BOOL hotspot=mobileIsHotspot(panel);
    BOOL writing=request.action!=PN_STATUS && request.action!=PN_DETAILS;
    if (!writing && objc_getAssociatedObject(panel,&pendingKey)) return;
    NSObject *token=[NSObject new];
    objc_setAssociatedObject(panel,&pendingKey,token,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    __weak UIViewController *weakPanel=panel;
    dispatch_async(controlQueue(),^{
        struct pn_reply reply=pn_call(request);
        int error=reply.error;
        if (writing && reply.enabled>=0)
            reply=pn_call((struct pn_request){.action=hotspot?PN_DETAILS:PN_STATUS});
        NSArray *next=mobileValues(reply,hotspot);
        dispatch_async(dispatch_get_main_queue(),^{
            UIViewController *p=weakPanel;
            if (!p || objc_getAssociatedObject(p,&pendingKey)!=token) return;
            objc_setAssociatedObject(p,&pendingKey,nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            if (!objc_getAssociatedObject(p,&activeKey)) return;
            if (writing || ![next isEqual:objc_getAssociatedObject(p,&valuesKey)]) {
                objc_setAssociatedObject(p,&valuesKey,next,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                [p reloadSpecifiers];
            }
            if (writing && error) notifyPanel(p,errorText(error));
        });
    });
}
static void mobileRead(id panel) {
    mobileRequest(panel,(struct pn_request){.action=mobileIsHotspot(panel)?PN_DETAILS:PN_STATUS});
}
static id mobileGet(id panel,SEL command,id specifier) {
    (void)command;
    NSUInteger index=[[specifier propertyForKey:@"pnField"] unsignedIntegerValue];
    NSArray *values=objc_getAssociatedObject(panel,&valuesKey);
    if (index<values.count) return values[index];
    return (index==0 || index==2)?(id)@NO:@"—";
}
static void mobileSet(id panel,SEL command,NSNumber *value,id specifier) {
    (void)command;
    BOOL hotspot=mobileIsHotspot(panel);
    if (![[specifier propertyForKey:@"pnField"] isEqual:hotspot?@2:@0]) return;
    uint8_t action=hotspot?(value.boolValue?PN_SHARE:PN_STOP):(value.boolValue?PN_ENABLE:PN_DISABLE);
    mobileRequest(panel,(struct pn_request){.action=action});
}
static void changePassword(UIViewController *panel,SEL command,id sender) {
    (void)command;(void)sender;
    NSArray *values=objc_getAssociatedObject(panel,&valuesKey);
    if (values.count<6 || [values[2] boolValue]) {
        notifyPanel(panel,@"请先关闭个人热点再修改密码。");
        return;
    }
    UIAlertController *a=[UIAlertController alertControllerWithTitle:@"无线局域网密码"
        message:@"输入 8 至 63 个英文字母、数字或英文符号。重启后会自动生成新密码。"
        preferredStyle:UIAlertControllerStyleAlert];
    [a addTextFieldWithConfigurationHandler:^(UITextField *field){
        field.autocorrectionType=UITextAutocorrectionTypeNo;
        field.autocapitalizationType=UITextAutocapitalizationTypeNone;
        field.keyboardType=UIKeyboardTypeASCIICapable;
        field.secureTextEntry=YES;
        field.placeholder=@"输入新密码";
    }];
    [a addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    __weak UIAlertController *weakAlert=a;
    [a addAction:[UIAlertAction actionWithTitle:@"完成" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action){
        (void)action;
        NSString *s=weakAlert.textFields.firstObject.text;
        NSData *bytes=[s dataUsingEncoding:NSASCIIStringEncoding allowLossyConversion:NO];
        if (!pn_key_ok(bytes.bytes,bytes.length)) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,400*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
                notifyPanel(panel,errorText(EINVAL));
            });
            return;
        }
        struct pn_request request={.action=PN_PASSWORD,.length=(uint8_t)bytes.length};
        memcpy(request.password,bytes.bytes,bytes.length);
        mobileRequest(panel,request);
    }]];
    [panel presentViewController:a animated:YES completion:nil];
}
static void mobilePrepare(id panel) {
    objc_setAssociatedObject(panel,&activeKey,@YES,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (mobileIsHotspot(panel)) {
        UIViewController *p=panel;
        p.navigationItem.rightBarButtonItem=[[UIBarButtonItem alloc] initWithTitle:@"修改密码"
            style:UIBarButtonItemStylePlain target:p action:sel_registerName("pnPassword:")];
    }
}
static void mobileHide(id panel) {
    void *keys[]={&activeKey,&pendingKey,&valuesKey};
    for (unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);++i)
        objc_setAssociatedObject(panel,keys[i],nil,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    if (mobileIsHotspot(panel)) [panel reloadSpecifiers];
}
static NSObject *networkRow(id panel,NSString *title,NSUInteger index,BOOL toggle,Class detail) {
    Class spec=NSClassFromString(@"PSSpecifier");
    NSObject *row=[spec preferenceSpecifierNamed:title target:panel
        set:toggle?sel_registerName("pnSet:specifier:"):NULL get:sel_registerName("pnGet:")
        detail:detail cell:toggle?6:detail?1:4 edit:Nil];
    [row setProperty:@(index) forKey:@"pnField"];
    [row setIdentifier:[NSString stringWithFormat:@"PN_ROW_%lu",(unsigned long)index]];
    return row;
}
static void mobileRows(id panel,NSMutableArray *rows) {
    Class spec=NSClassFromString(@"PSSpecifier");
    NSArray *values=objc_getAssociatedObject(panel,&valuesKey);
    BOOL ready=values.count>=7 && [values[6] boolValue];
    BOOL hotspot=mobileIsHotspot(panel);
    NSObject *group=[spec groupSpecifierWithName:hotspot?@"个人热点":@"蜂窝数据"];
    [group setProperty:hotspot?
        @"请先打开蜂窝数据。开启热点会断开当前无线局域网。仅支持一台设备通过 2.4 GHz 和 WPA2 加入。":
        @"仅使用归属网络，可能产生流量费用。关闭蜂窝数据也会关闭个人热点。"
        forKey:@"footerText"];
    [rows addObject:group];
    NSObject *toggle=networkRow(panel,hotspot?@"允许其他人加入":@"蜂窝数据",hotspot?2:0,YES,Nil);
    [toggle setProperty:@(ready && (!hotspot || [values[5] boolValue] || [values[2] boolValue])) forKey:@"enabled"];
    [rows addObject:toggle];
    [rows addObject:networkRow(panel,hotspot?@"热点状态":@"数据连接",hotspot?3:1,NO,Nil)];
    if (!hotspot) {
        [rows addObject:networkRow(panel,@"个人热点",3,NO,sharingClass)];
    } else {
        NSObject *info=[spec groupSpecifierWithName:@"加入网络"];
        [info setProperty:@"在另一台设备的无线局域网列表中选择“MIX 2S”，然后输入此密码。重启后密码会更换。"
                   forKey:@"footerText"];
        [rows addObject:info];
        [rows addObject:networkRow(panel,@"无线局域网密码",4,NO,Nil)];
    }
}
static NSArray *mobileRoot(id panel, NSArray *original) {
    NSMutableArray *rows=[NSMutableArray array];
    NSUInteger position=NSNotFound;
    for (id item in original) {
        NSString *key=[item propertyForKey:@"id"];
        if ([key isEqual:@"PN_MOBILE"]) return original;
        if (key && [@[@"MOBILE_DATA_SETTINGS_ID",@"CELLULAR",@"Cellular",@"MOBILE_DATA_SETTINGS",
                      @"INTERNET_TETHERING",@"PERSONAL_HOTSPOT",@"PN_HOTSPOT"] containsObject:key]) continue;
        [rows addObject:item];
        if (key && [@[@"WIFI",@"Bluetooth",@"BLUETOOTH"] containsObject:key]) position=rows.count;
    }
    if (position==NSNotFound) position=MIN((NSUInteger)3,rows.count);
    for (int i=0;i<2;i++) {
        NSObject *row=[NSClassFromString(@"PSSpecifier") preferenceSpecifierNamed:i?@"个人热点":@"蜂窝网络"
            target:panel set:NULL get:NULL detail:i?sharingClass:panelClass cell:1 edit:Nil];
        if (!row) return original;
        [row setIdentifier:i?@"PN_HOTSPOT":@"PN_MOBILE"];
        UIImage *icon=panelIcon(i?@"personalhotspot":@"antenna.radiowaves.left.and.right");
        if (icon) [row setProperty:icon forKey:@"iconImage"];
        [rows insertObject:row atIndex:position++];
    }
    [panel setValue:rows forKey:@"_specifiers"];
    cellNote(@"network and hotspot entries added");
    return rows;
}
static void mobileInstallMethods(Class cls) {
    class_addMethod(cls,sel_registerName("pnGet:"),(IMP)mobileGet,"@24@0:8@16");
    class_addMethod(cls,sel_registerName("pnSet:specifier:"),(IMP)mobileSet,"v32@0:8@16@24");
    class_addMethod(cls,sel_registerName("pnPassword:"),(IMP)changePassword,"v24@0:8@16");
}
static BOOL mobileRegisterHotspot(Class base) {
    sharingClass=objc_allocateClassPair(base,"PVPersonalHotspot",0);
    if (!sharingClass) return NO;
    mobileInstallMethods(sharingClass);
    class_addMethod(sharingClass,@selector(specifiers),(IMP)panelSpecs,"@16@0:8");
    class_addMethod(sharingClass,@selector(viewWillAppear:),(IMP)appear,"v20@0:8B16");
    class_addMethod(sharingClass,@selector(viewDidAppear:),(IMP)appeared,"v20@0:8B16");
    class_addMethod(sharingClass,@selector(viewDidDisappear:),(IMP)disappeared,"v20@0:8B16");
    objc_registerClassPair(sharingClass);
    return YES;
}
