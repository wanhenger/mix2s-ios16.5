/* Independent Qualcomm VOICE/WMS service. No CommCenter/Apple modem ABI spoof.
 * Phone operations occur only after an explicit local client request.
 * Incoming messages are atomically persisted and fsynced BEFORE WMS ACK. */
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include "radio_protocol.h"
#include "radio_codec.h"
#include "radio_client.h"
static int device=-1;
static struct hr_info info;
static uint16_t sequence;
static NSMutableArray *calls,*tasks;
static NSString *store=@"/private/var/db/hakios-radio";
static bool configured_voice,configured_wms;
static bool transmit(unsigned service,unsigned message,NSData *payload,uint64_t epoch,uint16_t *transaction){
    if(payload.length>HR_MAX-7)return false;
    struct hr_record out={.version=HR_VERSION,.service=service,.length=(uint32_t)payload.length+7,.epoch=epoch};
    if(!++sequence)++sequence;*transaction=sequence;
    rc_put16(out.data+1,sequence);rc_put16(out.data+3,message);rc_put16(out.data+5,(unsigned)payload.length);
    if(payload.length)memcpy(out.data+7,payload.bytes,payload.length);
    ssize_t expected=(ssize_t)offsetof(struct hr_record,data)+out.length;
    return write(device,&out,(size_t)expected)==expected;
}
static uint64_t milliseconds(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000+(uint64_t)t.tv_nsec/1000000;}
static NSDictionary *failure(NSString *message){return @{ @"ok":@NO,@"error":message };}
static bool persist(NSString *name,NSDictionary *entry){
    NSData *data=[NSJSONSerialization dataWithJSONObject:entry options:0 error:NULL];if(!data)return false;
    NSString *file=[store stringByAppendingPathComponent:name];
    if(![data writeToFile:file options:NSDataWritingAtomic error:NULL])return false;
    chmod(file.fileSystemRepresentation,0600);int fd=open(file.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW);
    if(fd<0)return false;int result=fsync(fd);close(fd);if(result)return false;
    fd=open(store.fileSystemRepresentation,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);if(fd<0)return false;result=fsync(fd);close(fd);return result==0;
}
static NSString *digest(NSData *data){unsigned char hash[CC_SHA256_DIGEST_LENGTH];CC_SHA256(data.bytes,(CC_LONG)data.length,hash);NSMutableString *s=[NSMutableString string];for(unsigned i=0;i<sizeof(hash);i++)[s appendFormat:@"%02x",hash[i]];return s;}
static void decoded_fields(NSMutableDictionary *entry,const struct rc_sms *sms,bool transfer_route){
    entry[@"number"]=@(sms->number);entry[@"text"]=@(sms->text);entry[@"parts"]=@(sms->parts);
    entry[@"part"]=@(sms->part);entry[@"reference"]=@(sms->reference);entry[@"decoded"]=@YES;
    entry[@"transferRoute"]=@(transfer_route);entry[@"decoderVersion"]=@2;
}
static bool save_incoming(const uint8_t *p,size_t n,unsigned format,bool transfer_route){
    if(!p || !n || n>512)return false;NSData *raw=[NSData dataWithBytes:p length:n];
    NSString *key=[NSString stringWithFormat:@"in-%@.json",digest(raw)];
    struct rc_sms sms;bool decoded=format==6 && rc_deliver_framed(p,n,&sms,transfer_route);
    NSMutableDictionary *entry=[@{ @"direction":@"in",@"raw":[raw base64EncodedStringWithOptions:0],@"format":@(format),@"decoded":@(decoded),@"transferRoute":@(transfer_route),@"decoderVersion":@2,@"received":@([NSDate date].timeIntervalSince1970),@"id":key } mutableCopy];
    if(decoded)decoded_fields(entry,&sms,transfer_route);
    printf("radio: received format=%u bytes=%u transfer_route=%u decoded=%u\n",format,(unsigned)n,transfer_route,decoded);fflush(stdout);
    return persist(key,entry);
}
static void call_status(const uint8_t *p,size_t n,bool indication){
    size_t bytes;const uint8_t *v=rc_tlv(p,n,indication?1:0x10,&bytes);
    if(!v || bytes<1 || bytes!=1+(size_t)v[0]*7 || v[0]>32)return;
    NSMutableArray *next=[NSMutableArray array];
    for(unsigned i=0;i<v[0];i++){const uint8_t *c=v+1+7*i;[next addObject:[@{ @"id":@(c[0]),@"state":@(c[1]),@"type":@(c[2]),@"direction":@(c[3]),@"mode":@(c[4]) } mutableCopy]];}
    v=rc_tlv(p,n,indication?0x10:0x11,&bytes);
    if(v && bytes){size_t at=1;bool valid=true;
        for(unsigned i=0;i<v[0];i++){if(bytes-at<3){valid=false;break;}unsigned id=v[at++],presentation=v[at++],length=v[at++];if(length>bytes-at){valid=false;break;}
            if(presentation==0 && length<=40){NSString *number=[[NSString alloc] initWithBytes:v+at length:length encoding:NSASCIIStringEncoding];for(NSMutableDictionary *call in next)if([call[@"id"] unsignedIntValue]==id && number)call[@"number"]=number;}at+=length;}
        if(!valid || at!=bytes)return;
    }
    calls=next;
}
static void indication(const struct hr_record *r){
    const uint8_t *p=r->data;unsigned msg=rc_u16(p+3);size_t bytes;
    if(r->service==HR_VOICE && msg==0x2e){call_status(p,r->length,true);return;}
    if(r->service!=HR_WMS || msg!=1)return;
    const uint8_t *v=rc_tlv(p,r->length,0x11,&bytes);
    if(v && bytes>=8 && rc_u16(v+6)==bytes-8){
        bool saved=save_incoming(v+8,bytes-8,v[5],true);
        if(saved && v[0]==0){
            uint8_t ack[9]={1,6,0,0,0,0,0,1,1};memcpy(ack+3,v+1,4);
            NSMutableData *payload=[NSMutableData dataWithBytes:ack length:sizeof(ack)];
            size_t count;const uint8_t *ims=rc_tlv(p,r->length,0x16,&count);
            if(ims && count==1){uint8_t field[4]={0x12,1,0,ims[0]};[payload appendBytes:field length:4];}
            /* ACK immediately even while another request waits for the modem.
             * A separate transaction cannot complete that outstanding request. */
            uint16_t transaction;(void)transmit(HR_WMS,0x37,payload,r->epoch,&transaction);
        }
        return;
    }
    v=rc_tlv(p,r->length,0x10,&bytes);
    if(v && bytes==5 && tasks.count<64){uint8_t raw[12]={1,5,0,0,0,0,0,0,0x10,1,0,1};memcpy(raw+3,v,5);
        [tasks addObject:@{ @"msg":@0x22,@"payload":[NSData dataWithBytes:raw length:sizeof(raw)],@"epoch":@(r->epoch) }];}
}
static bool refresh(void){
    if(device<0 || ioctl(device,HR_INFO,&info)<0)return false;
    static uint64_t epoch=UINT64_MAX;
    if(epoch!=info.epoch){epoch=info.epoch;configured_voice=configured_wms=false;calls=[NSMutableArray array];[tasks removeAllObjects];
        printf("radio: services=%u epoch=%llu dropped=%u\n",info.services,(unsigned long long)info.epoch,info.dropped);fflush(stdout);}
    return info.version==HR_VERSION;
}
/* Return a QMI response only for the exact transaction, service and epoch.
 * Timeouts are ambiguous; this function NEVER retries an operation. */
static NSDictionary *request(unsigned service,unsigned message,NSData *payload,unsigned timeout){
    if(!refresh() || !(info.services&(service==HR_VOICE?1u:2u)))return failure(@"基带服务未连接");
    if(payload.length>HR_MAX-7)return failure(@"请求过长");
    uint64_t epoch=info.epoch;uint16_t transaction;
    if(!transmit(service,message,payload,epoch,&transaction))return failure(@"基带请求发送失败");
    uint64_t until=milliseconds()+timeout;
    while(milliseconds()<until){
        struct hr_record r;ssize_t n=read(device,&r,sizeof(r));
        if(n<0 && errno==EINTR)continue;
        if(n<0 && errno!=EAGAIN)return failure(@"基带读取失败，结果未知");
        if(n>=(ssize_t)offsetof(struct hr_record,data) && r.version==HR_VERSION && r.length<=HR_MAX && n==(ssize_t)offsetof(struct hr_record,data)+r.length && r.epoch==epoch && rc_frame(r.data,r.length)){
            if(r.data[0]==4)indication(&r);
            else if(r.data[0]==2 && r.service==service && rc_u16(r.data+1)==transaction && rc_u16(r.data+3)==message){
                size_t bytes;const uint8_t *v=rc_tlv(r.data,r.length,2,&bytes);if(!v || bytes!=4)return failure(@"基带响应缺少结果");
                if(message!=0x2f || rc_u16(v) || rc_u16(v+2)){
                    printf("radio: response service=%u message=%04x result=%u error=%u\n",service,message,rc_u16(v),rc_u16(v+2));fflush(stdout);
                }
                return @{ @"ok":@(rc_u16(v)==0 && rc_u16(v+2)==0),@"qmiError":@(rc_u16(v+2)),@"frame":[NSData dataWithBytes:r.data length:r.length] };
            }
        }
        if(!refresh() || info.epoch!=epoch)return failure(@"基带重新连接，结果未知");
        if(n<0)usleep(10000);
    }
    return failure(@"请求超时，结果未知，请检查后再操作");
}
static NSData *field(unsigned type,const void *v,size_t n){uint8_t p[2048];size_t bytes=rc_field(p,sizeof(p),type,v,n);return [NSData dataWithBytes:p length:bytes];}
static NSArray *inbox(void){
    NSMutableArray *result=[NSMutableArray array];
    for(NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:store error:NULL])if([name hasSuffix:@".json"]){
        NSData *data=[NSData dataWithContentsOfFile:[store stringByAppendingPathComponent:name]];if(!data || data.length>16384)continue;
        id value=[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];if(![value isKindOfClass:NSDictionary.class])continue;
        if([value[@"direction"] isEqual:@"in"] && ![value[@"decoded"] boolValue] && [value[@"format"] unsignedIntValue]==6 && [value[@"raw"] isKindOfClass:NSString.class]){
            NSData *raw=[[NSData alloc] initWithBase64EncodedString:value[@"raw"] options:0];struct rc_sms sms;bool route=false,decoded=false;
            if(raw.length && raw.length<=512){
                if([value[@"transferRoute"] isKindOfClass:NSNumber.class]){route=[value[@"transferRoute"] boolValue];decoded=rc_deliver_framed(raw.bytes,raw.length,&sms,route);}
                else decoded=rc_deliver_legacy(raw.bytes,raw.length,&sms,&route);
            }
            if(decoded){NSMutableDictionary *repaired=[value mutableCopy];decoded_fields(repaired,&sms,route);
                repaired[@"recoveredFromRaw"]=@YES;
                if(persist(name,repaired)){value=repaired;printf("radio: recovered saved SMS from raw bytes=%u transfer_route=%u\n",(unsigned)raw.length,route);fflush(stdout);}
            }
        }
        [result addObject:value];
    }
    [result sortUsingComparator:^NSComparisonResult(NSDictionary *a,NSDictionary *b){return [a[@"received"] compare:b[@"received"]];}];
    if(result.count>500)[result removeObjectsInRange:NSMakeRange(0,result.count-500)];return result;
}
static NSDictionary *handle(NSDictionary *q){
    NSString *op=q[@"op"];if(![op isKindOfClass:NSString.class])return failure(@"无效操作");
    if([op isEqual:@"inbox"])return @{ @"ok":@YES,@"messages":inbox() };
    if([op isEqual:@"status"]){refresh();return @{ @"ok":@YES,@"services":@(info.services),@"epoch":@(info.epoch),@"dropped":@(info.dropped),@"voiceReady":@(configured_voice),@"smsReady":@(configured_wms),@"voiceAudioReady":@NO,@"calls":calls?:@[] };}
    if([op isEqual:@"dial"]){NSString *number=q[@"number"];if(![number isKindOfClass:NSString.class] || strlen(number.UTF8String)!=[number lengthOfBytesUsingEncoding:NSUTF8StringEncoding] || !rc_number(number.UTF8String))return failure(@"号码格式无效");
        return request(HR_VOICE,0x20,field(1,number.UTF8String,strlen(number.UTF8String)),30000);}
    if([op isEqual:@"answer"] || [op isEqual:@"hangup"]){id value=q[@"id"];if(![value isKindOfClass:NSNumber.class] || [value unsignedIntValue]>255 || [value intValue]<1)return failure(@"通话 ID 无效");
        bool active=false;for(NSDictionary *c in calls)if([c[@"id"] isEqual:value] && [c[@"state"] unsignedIntValue]!=9)active=true;if(!active)return failure(@"该通话已结束");
        uint8_t id=[value unsignedCharValue];return request(HR_VOICE,[op isEqual:@"answer"]?0x22:0x21,field(1,&id,1),10000);}
    if([op isEqual:@"sms"]){NSString *number=q[@"number"],*text=q[@"text"];
        if(![number isKindOfClass:NSString.class] || ![text isKindOfClass:NSString.class])return failure(@"短信参数无效");
        if(strlen(number.UTF8String)!=[number lengthOfBytesUsingEncoding:NSUTF8StringEncoding] || strlen(text.UTF8String)!=[text lengthOfBytesUsingEncoding:NSUTF8StringEncoding])return failure(@"短信包含无效字符");
        uint8_t pdu[176],raw[179];size_t n=rc_submit(number.UTF8String,text.UTF8String,pdu,sizeof(pdu));if(!n)return failure(@"请输入有效号码和 1–70 个文字字符（暂不支持表情）");
        NSString *key=[NSString stringWithFormat:@"out-%@.json",NSUUID.UUID.UUIDString];
        NSMutableDictionary *entry=[@{ @"id":key,@"direction":@"out",@"number":number,@"text":text,@"received":@([NSDate date].timeIntervalSince1970),@"state":@"pending" } mutableCopy];
        if(!persist(key,entry))return failure(@"无法保存短信，未发送");
        raw[0]=6;rc_put16(raw+1,(unsigned)n);memcpy(raw+3,pdu,n);
        NSDictionary *reply=request(HR_WMS,0x20,field(1,raw,n+3),60000);
        entry[@"state"]=[reply[@"ok"] boolValue]?@"accepted":reply[@"qmiError"]?@"failed":@"unknown";
        if(reply[@"qmiError"])entry[@"qmiError"]=reply[@"qmiError"];
        bool saved=persist(key,entry);
        NSMutableDictionary *result=[reply mutableCopy];result[@"id"]=key;result[@"state"]=entry[@"state"];result[@"saved"]=@(saved);return result;
    }
    return failure(@"不支持的操作");
}
static void configure(void){
    if(!refresh())return;
    if((info.services&1) && !configured_voice){uint8_t registration[4]={0x13,1,0,1};NSDictionary *r=request(HR_VOICE,3,[NSData dataWithBytes:registration length:4],3000);
        /* Some VOICE revisions report calls without accepting registration.
         * Establish readiness by an actual successful call-state query. */
        r=request(HR_VOICE,0x2f,nil,3000);configured_voice=[r[@"ok"] boolValue];
        NSData *frame=r[@"frame"];if(configured_voice)call_status(frame.bytes,frame.length,false);}
    if((info.services&2) && !configured_wms){
        uint8_t events[4]={0x10,1,0,1};NSDictionary *r=request(HR_WMS,1,[NSData dataWithBytes:events length:4],3000);
        if([r[@"ok"] boolValue]){
            /* Classes 0,1,3,none go to this client, ACK after durable journal.
             * Leave class 2 (SIM data download) untouched. */
            uint8_t routes[21]={1,18,0,4,0,0,0,255,2,0,1,255,2,0,3,255,2,0,4,255,2};
            r=request(HR_WMS,0x32,[NSData dataWithBytes:routes length:sizeof(routes)],3000);configured_wms=[r[@"ok"] boolValue];
        }
    }
    static int previous=-1;int state=(configured_voice?1:0)|(configured_wms?2:0);
    if(state!=previous){previous=state;printf("radio: ready voice=%u sms=%u audio=0 ims=0\n",configured_voice,configured_wms);fflush(stdout);}
}
static void drain(void){
    for(unsigned i=0;i<64;i++){struct hr_record r;ssize_t n=read(device,&r,sizeof(r));if(n<0)break;
        if(n>=(ssize_t)offsetof(struct hr_record,data) && r.version==HR_VERSION && r.length<=HR_MAX && n==(ssize_t)offsetof(struct hr_record,data)+r.length && r.epoch==info.epoch && rc_frame(r.data,r.length) && r.data[0]==4)indication(&r);}
    if(tasks.count){NSDictionary *task=tasks[0];[tasks removeObjectAtIndex:0];
        if([task[@"epoch"] unsignedLongLongValue]!=info.epoch)return;
        unsigned message=[task[@"msg"] unsignedIntValue];NSDictionary *r=request(HR_WMS,message,task[@"payload"],3000);
        if(message==0x22 && [r[@"ok"] boolValue]){NSData *frame=r[@"frame"];size_t bytes;const uint8_t *v=rc_tlv(frame.bytes,frame.length,1,&bytes);if(v && bytes>=4 && rc_u16(v+2)==bytes-4)save_incoming(v+4,bytes-4,v[1],false);}
    }
}
static void serve(int server){
    int client=accept(server,NULL,NULL);if(client<0)return;
    uid_t uid;gid_t gid;if(getpeereid(client,&uid,&gid) || (uid!=0 && uid!=501)){close(client);return;}
    struct timeval timeout={2,0};setsockopt(client,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(client,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    NSMutableData *data=[NSMutableData data];char buffer[1024];bool line=false;
    while(data.length<8192){ssize_t n=read(client,buffer,sizeof(buffer));if(n<=0)break;[data appendBytes:buffer length:(size_t)n];if(memchr(buffer,'\n',(size_t)n)){line=true;break;}}
    id query=line?[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL]:nil;
    NSDictionary *reply=[query isKindOfClass:NSDictionary.class]?handle(query):failure(@"请求格式无效");
    NSMutableDictionary *safe=[reply mutableCopy];[safe removeObjectForKey:@"frame"];
    NSMutableData *output=[[NSJSONSerialization dataWithJSONObject:safe options:0 error:NULL] mutableCopy];[output appendBytes:"\n" length:1];
    size_t sent=0;while(sent<output.length){ssize_t n=write(client,(const char *)output.bytes+sent,output.length-sent);if(n<0 && errno==EINTR)continue;if(n<=0)break;sent+=(size_t)n;}close(client);
}
int main(int argc,char **argv){@autoreleasepool{
    signal(SIGPIPE,SIG_IGN);
    if(argc==3 && !strcmp(argv[1],"--request")){NSData *data=[@(argv[2]) dataUsingEncoding:NSUTF8StringEncoding];id q=[NSJSONSerialization JSONObjectWithData:data options:0 error:NULL];if(![q isKindOfClass:NSDictionary.class])return 2;NSDictionary *r=radio_call(q);NSData *reply=[NSJSONSerialization dataWithJSONObject:r options:NSJSONWritingPrettyPrinted error:NULL];fwrite(reply.bytes,1,reply.length,stdout);puts("");return [r[@"ok"] boolValue]?0:1;}
    if(argc!=1 || getuid()!=0)return 2;
    umask(0077);calls=[NSMutableArray array];tasks=[NSMutableArray array];
    if(![[NSFileManager defaultManager] createDirectoryAtPath:store withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions:@0700} error:NULL])return 3;
    device=open("/dev/hakios-radio",O_RDWR|O_NONBLOCK|O_CLOEXEC);if(device<0){perror("radio device");return 4;}
    printf("radio: daemon started; root-only QRTR device opened\n");fflush(stdout);
    /* Repair t02's saved records at startup, without a new network receive. */
    (void)inbox();
    int server=socket(AF_UNIX,SOCK_STREAM,0);if(server<0)return 5;
    struct stat st;if(!lstat(RADIO_SOCKET,&st)){if(!S_ISSOCK(st.st_mode) || st.st_uid!=0)return 6;unlink(RADIO_SOCKET);}else if(errno!=ENOENT)return 6;
    struct sockaddr_un address={.sun_family=AF_UNIX};strlcpy(address.sun_path,RADIO_SOCKET,sizeof(address.sun_path));
    if(bind(server,(const struct sockaddr *)&address,sizeof(address)) || chown(RADIO_SOCKET,0,501) || chmod(RADIO_SOCKET,0660) || listen(server,8))return 7;
    uint64_t next_config=0,next_calls=0;
    for(;;){@autoreleasepool{
        if(milliseconds()>=next_config){configure();next_config=milliseconds()+10000;}
        refresh();drain();
        if(configured_voice && milliseconds()>=next_calls){NSDictionary *r=request(HR_VOICE,0x2f,nil,3000);NSData *p=r[@"frame"];if([r[@"ok"] boolValue])call_status(p.bytes,p.length,false);next_calls=milliseconds()+3000;}
        fd_set ready;FD_ZERO(&ready);FD_SET(server,&ready);struct timeval delay={0,100000};
        if(select(server+1,&ready,NULL,NULL,&delay)>0)serve(server);
    }}
}}
