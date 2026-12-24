/* Native app entry points for the independent radio service.
 * Runs only in MobilePhone/MobileSMS, or for incoming calls in SpringBoard. */
#import <UIKit/UIKit.h>
#import <AudioToolbox/AudioToolbox.h>
#include "radio_client.h"
static UIWindow *radio_window;
static dispatch_queue_t work;
static bool springboard,busy,polling;
static NSArray *live_calls;
static NSInteger incoming_id=-1;
@interface HRController : UIViewController
@property(nonatomic,strong) UILabel *state;
@property(nonatomic,strong) UITextField *number;
@property(nonatomic,strong) UITextView *draft;
@property(nonatomic,strong) UITextView *history;
@property(nonatomic,strong) UIButton *dial;
@property(nonatomic,strong) UIButton *answer;
@property(nonatomic,strong) UIButton *end;
@property(nonatomic,strong) UIButton *send;
@property(nonatomic,strong) UILabel *result;
@property(nonatomic) BOOL sms;
- (void)render:(NSDictionary *)status messages:(NSArray *)messages;
@end
static HRController *controller;
static void perform(NSDictionary *q);
@implementation HRController
- (UIButton *)button:(NSString *)title action:(SEL)action {
    UIButton *b=[UIButton buttonWithType:UIButtonTypeSystem];[b setTitle:title forState:UIControlStateNormal];b.titleLabel.font=[UIFont systemFontOfSize:20 weight:UIFontWeightSemibold];[b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];[b.heightAnchor constraintGreaterThanOrEqualToConstant:44].active=YES;return b;
}
- (void)viewDidLoad {
    [super viewDidLoad];self.view.backgroundColor=UIColor.systemBackgroundColor;
    UIStackView *stack=[[UIStackView alloc] init];stack.axis=UILayoutConstraintAxisVertical;stack.spacing=12;stack.translatesAutoresizingMaskIntoConstraints=NO;[self.view addSubview:stack];
    UILayoutGuide *safe=self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[[stack.topAnchor constraintEqualToAnchor:safe.topAnchor constant:16],[stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:20],[stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-20],[stack.bottomAnchor constraintLessThanOrEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor constant:-12]]];
    UILabel *title=[[UILabel alloc] init];title.text=self.sms?@"短信":springboard?@"来电":@"电话";title.font=[UIFont systemFontOfSize:30 weight:UIFontWeightBold];[stack addArrangedSubview:title];
    self.state=[[UILabel alloc] init];self.state.numberOfLines=0;self.state.text=@"正在连接…";[stack addArrangedSubview:self.state];
    self.number=[[UITextField alloc] init];self.number.placeholder=@"电话号码";self.number.keyboardType=UIKeyboardTypePhonePad;self.number.borderStyle=UITextBorderStyleRoundedRect;self.number.accessibilityLabel=@"电话号码";[self.number.heightAnchor constraintEqualToConstant:44].active=YES;[stack addArrangedSubview:self.number];
    UIStackView *buttons=[[UIStackView alloc] init];buttons.axis=UILayoutConstraintAxisHorizontal;buttons.distribution=UIStackViewDistributionFillEqually;buttons.spacing=12;
    if(self.sms){
        self.draft=[[UITextView alloc] init];self.draft.font=[UIFont systemFontOfSize:18];self.draft.layer.borderColor=UIColor.separatorColor.CGColor;self.draft.layer.borderWidth=1;self.draft.layer.cornerRadius=8;self.draft.accessibilityLabel=@"短信正文";[self.draft.heightAnchor constraintEqualToConstant:100].active=YES;[stack addArrangedSubview:self.draft];
        UILabel *limit=[[UILabel alloc] init];limit.text=@"每条最多 70 字，暂不支持表情";limit.font=[UIFont systemFontOfSize:13];limit.textColor=UIColor.secondaryLabelColor;[stack addArrangedSubview:limit];
        self.send=[self button:@"发送短信" action:@selector(sendSMS)];[buttons addArrangedSubview:self.send];
    }else{
        self.dial=[self button:@"拨号" action:@selector(dialCall)];self.answer=[self button:@"接听" action:@selector(answerCall)];self.end=[self button:@"挂断" action:@selector(endCall)];
        [buttons addArrangedSubview:self.dial];[buttons addArrangedSubview:self.answer];[buttons addArrangedSubview:self.end];
        UILabel *audio=[[UILabel alloc] init];audio.text=@"测试版本：通话声音尚未验收";audio.textColor=UIColor.secondaryLabelColor;audio.font=[UIFont systemFontOfSize:13];[stack addArrangedSubview:audio];
    }
    [stack addArrangedSubview:buttons];self.result=[[UILabel alloc] init];self.result.numberOfLines=0;self.result.font=[UIFont systemFontOfSize:14];[stack addArrangedSubview:self.result];
    self.history=[[UITextView alloc] init];self.history.editable=NO;self.history.font=[UIFont systemFontOfSize:17];self.history.accessibilityLabel=self.sms?@"短信记录":@"通话状态";[self.history.heightAnchor constraintEqualToConstant:self.sms?250:140].active=YES;[stack addArrangedSubview:self.history];
}
- (void)dialCall {perform(@{ @"op":@"dial",@"number":self.number.text?:@"" });}
- (NSNumber *)callForAnswer:(BOOL)answer {
    for(NSDictionary *c in live_calls){unsigned state=[c[@"state"] unsignedIntValue];if(answer?(state==2 || state==7 || state==10 || state==11):(state>0 && state!=9))return c[@"id"];}return nil;
}
- (void)answerCall {NSNumber *c=[self callForAnswer:YES];if(c)perform(@{ @"op":@"answer",@"id":c });}
- (void)endCall {NSNumber *c=[self callForAnswer:NO];if(c)perform(@{ @"op":@"hangup",@"id":c });}
- (void)sendSMS {perform(@{ @"op":@"sms",@"number":self.number.text?:@"",@"text":self.draft.text?:@"" });}
- (void)render:(NSDictionary *)status messages:(NSArray *)messages {
    if(![status[@"ok"] boolValue]){self.state.text=status[@"error"]?:@"基带服务未就绪";self.dial.enabled=self.answer.enabled=self.end.enabled=self.send.enabled=NO;return;}
    live_calls=status[@"calls"]?:@[];
    self.state.text=self.sms?([status[@"smsReady"] boolValue]?@"短信服务已连接":@"等待短信服务"):
        ([status[@"voiceReady"] boolValue]?@"电话服务已连接":@"等待电话服务");
    self.dial.enabled=!busy && [status[@"voiceReady"] boolValue] && ![self callForAnswer:NO];
    self.answer.enabled=!busy && [self callForAnswer:YES]!=nil;self.end.enabled=!busy && [self callForAnswer:NO]!=nil;self.send.enabled=!busy && [status[@"smsReady"] boolValue];
    NSMutableString *text=[NSMutableString string];
    if(self.sms){
        for(NSDictionary *m in messages){NSString *direction=[m[@"direction"] isEqual:@"in"]?@"收到":@"发送";
            NSString *state=m[@"state"],*stateText=[state isEqual:@"accepted"]?@"基带已接受":[state isEqual:@"failed"]?@"失败":[state isEqual:@"pending"]?@"发送中":[state isEqual:@"unknown"]?@"结果未知":@"";
            NSString *part=[m[@"parts"] unsignedIntValue]>1?[NSString stringWithFormat:@"（%u/%u）",[m[@"part"] unsignedIntValue],[m[@"parts"] unsignedIntValue]]:@"";
            [text appendFormat:@"%@ %@ %@ %@\n%@%@\n\n",direction,m[@"number"]?:@"未知号码",part,stateText,m[@"text"]?:@"该短信格式暂不支持显示",@""];
        }
    }else{
        NSArray *states=@[@"未知",@"拨号中",@"来电",@"通话中",@"连接中",@"振铃中",@"已保持",@"呼叫等待",@"挂断中",@"已结束",@"来电",@"来电"];
        for(NSDictionary *c in live_calls){unsigned state=[c[@"state"] unsignedIntValue];[text appendFormat:@"%@  %@\n",c[@"number"]?:@"未知号码",state<states.count?states[state]:@"未知"];
            if(springboard && c[@"number"])self.number.text=c[@"number"];}
    }
    if(![self.history.text isEqual:text])self.history.text=text;
}
@end
static void perform(NSDictionary *q){
    if(busy)return;busy=true;controller.result.text=@"处理中…";
    controller.dial.enabled=controller.answer.enabled=controller.end.enabled=controller.send.enabled=NO;
    dispatch_async(work,^{NSDictionary *r=radio_call(q);dispatch_async(dispatch_get_main_queue(),^{
        busy=false;controller.result.text=[r[@"ok"] boolValue]?([q[@"op"] isEqual:@"sms"]?@"基带已接受，尚未确认送达":@"请求已接受"):
            (r[@"error"]?:[NSString stringWithFormat:@"基带拒绝请求（%@）",r[@"qmiError"]?:@"未知"]);
        if([r[@"ok"] boolValue] && [q[@"op"] isEqual:@"sms"])controller.draft.text=@"";
    });});
}
static void show(void){
    if(radio_window)return;UIApplication *app=UIApplication.sharedApplication;UIWindowScene *scene=nil;
    for(UIScene *s in app.connectedScenes)if([s isKindOfClass:UIWindowScene.class] && s.activationState==UISceneActivationStateForegroundActive){scene=(UIWindowScene *)s;break;}
    radio_window=scene?[[UIWindow alloc] initWithWindowScene:scene]:[[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    controller=[[HRController alloc] init];controller.sms=!strcmp(getprogname(),"MobileSMS");radio_window.rootViewController=controller;
    radio_window.windowLevel=springboard?UIWindowLevelAlert+1:UIWindowLevelNormal+5;[radio_window makeKeyAndVisible];
}
static void tick(void){
    if(busy || polling)return;polling=true;dispatch_async(work,^{NSDictionary *status=radio_call(@{ @"op":@"status" });NSArray *messages=nil;
        if(!springboard && !strcmp(getprogname(),"MobileSMS"))messages=radio_call(@{ @"op":@"inbox" })[@"messages"];
        dispatch_async(dispatch_get_main_queue(),^{
            polling=false;
            if(springboard){NSInteger next=-1;for(NSDictionary *c in status[@"calls"]){unsigned s=[c[@"state"] unsignedIntValue];if(s==2 || s==7 || s==10 || s==11){next=[c[@"id"] integerValue];break;}}
                if(next>=0){show();if(incoming_id!=next)AudioServicesPlaySystemSound(1000);incoming_id=next;}
                else if(radio_window){bool active=false;for(NSDictionary *c in status[@"calls"]){unsigned s=[c[@"state"] unsignedIntValue];if(s>0 && s!=9)active=true;}
                    if(!active){radio_window.hidden=YES;radio_window=nil;controller=nil;incoming_id=-1;}}
            }else show();
            [controller render:status messages:messages?:@[]];
        });
    });
}
__attribute__((constructor)) static void start(void){@autoreleasepool{
    const char *name=getprogname();springboard=!strcmp(name,"SpringBoard");
    if(!springboard && strcmp(name,"MobilePhone") && strcmp(name,"MobileSMS"))return;
    work=dispatch_queue_create("hakios.telephony.ui",DISPATCH_QUEUE_SERIAL);
    dispatch_async(dispatch_get_main_queue(),^{
        static dispatch_source_t timer;timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_main_queue());
        dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,3*NSEC_PER_SEC),2*NSEC_PER_SEC,NSEC_PER_SEC/4);
        dispatch_source_set_event_handler(timer,^{tick();});dispatch_resume(timer);
    });
}}
