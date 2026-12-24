#ifndef HAKIOS_RADIO_CLIENT_H
#define HAKIOS_RADIO_CLIENT_H
#import <Foundation/Foundation.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#define RADIO_SOCKET "/private/var/run/hakios-radio.sock"
static inline NSDictionary *radio_call(NSDictionary *query){
    int fd=socket(AF_UNIX,SOCK_STREAM,0);if(fd<0)return @{ @"ok":@NO,@"error":@"无法连接基带服务" };
    struct timeval timeout={90,0};setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    int yes=1;setsockopt(fd,SOL_SOCKET,SO_NOSIGPIPE,&yes,sizeof(yes));
    struct sockaddr_un address={.sun_family=AF_UNIX};strlcpy(address.sun_path,RADIO_SOCKET,sizeof(address.sun_path));
    if(connect(fd,(const struct sockaddr *)&address,sizeof(address))){close(fd);return @{ @"ok":@NO,@"error":@"基带服务尚未就绪" };}
    NSMutableData *data=[[NSJSONSerialization dataWithJSONObject:query options:0 error:NULL] mutableCopy];[data appendBytes:"\n" length:1];
    size_t sent=0;while(sent<data.length){ssize_t n=write(fd,(const char *)data.bytes+sent,data.length-sent);if(n<0 && errno==EINTR)continue;if(n<=0)break;sent+=(size_t)n;}
    NSMutableData *reply=[NSMutableData data];char buffer[4096];
    if(sent==data.length)for(;;){ssize_t n=read(fd,buffer,sizeof(buffer));if(n<0 && errno==EINTR)continue;if(n<=0 || reply.length+(size_t)n>4*1024*1024)break;[reply appendBytes:buffer length:(size_t)n];if(memchr(buffer,'\n',(size_t)n))break;}
    close(fd);id value=[NSJSONSerialization JSONObjectWithData:reply options:0 error:NULL];
    return [value isKindOfClass:NSDictionary.class]?value:@{ @"ok":@NO,@"error":@"请求结果未知，请先检查状态，勿重复发送" };
}
#endif
