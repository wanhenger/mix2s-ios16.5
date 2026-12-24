/* Boot fallback and resident rejoin helper for HakiOS iOS 16.5. wifid owns credentials and authentication. */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef CFTypeRef Ref;
typedef void (*ScanDone)(Ref,CFArrayRef,int,void *);
typedef void (*JoinDone)(Ref,Ref,int,void *);
#define API(X) \
 X(Ref,ManagerClientCreate,(CFAllocatorRef,int)) \
 X(void,ManagerClientScheduleWithRunLoop,(Ref,CFRunLoopRef,CFStringRef)) \
 X(Boolean,ManagerClientGetPower,(Ref)) \
 X(Boolean,ManagerClientGetUserAutoJoinState,(Ref)) \
 X(CFArrayRef,ManagerClientCopyDevices,(Ref)) \
 X(CFArrayRef,ManagerClientCopyNetworks,(Ref)) \
 X(Ref,DeviceClientCopyCurrentNetwork,(Ref)) \
 X(int,DeviceClientScanAsync,(Ref,CFDictionaryRef,ScanDone,void *)) \
 X(int,DeviceClientAssociateAsync,(Ref,Ref,JoinDone,void *)) \
 X(Boolean,NetworkIsEnabled,(Ref)) \
 X(Boolean,NetworkIsAutoJoinDisabledUntilFirstUserJoin,(Ref)) \
 X(Boolean,NetworkIsWPAWPA2PSK,(Ref)) \
 X(Boolean,NetworkIsSameSecurity,(Ref,Ref)) \
 X(CFDateRef,NetworkGetLastAssociationDate,(Ref)) \
 X(CFDataRef,NetworkGetSSIDData,(Ref))
#define DECLARE(T,N,P) static T (*N)P;
API(DECLARE)

static CFArrayRef results;
static int scanned, finished, joining;
static int console_fd;
#define note(...) dprintf(console_fd,"boot-wifi: " __VA_ARGS__)
static void scan_done(Ref dev,CFArrayRef rows,int status,void *ctx) {
    (void)dev;(void)ctx;
    if(scanned) return;
    scanned=1;
    if(!status && rows && CFGetTypeID(rows)==CFArrayGetTypeID())
        results=(CFArrayRef)CFRetain(rows);
    note("scan status=%d count=%ld\n",status,results?(long)CFArrayGetCount(results):0L);
}
static void join_done(Ref dev,Ref network,int status,void *ctx) {
    (void)dev;(void)network;(void)ctx;
    finished=1;
    joining=0;
    (void)status;
    note("association callback\n");
}
static void pump(int *flag,int n) {
    for(int i=0;i<n && !*flag;i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode,0.25,false);
}
static void nap(int seconds) {
    int wait=0;
    pump(&wait,seconds*4);
}
static int connected(Ref dev) {
    Ref network=DeviceClientCopyCurrentNetwork(dev);
    if(network){CFRelease(network);return 1;}
    struct ifaddrs *list=NULL;
    if(getifaddrs(&list)) return 1;
    int up=0;
    for(struct ifaddrs *p=list;p;p=p->ifa_next)
        if(p->ifa_addr && p->ifa_addr->sa_family==AF_INET && !strcmp(p->ifa_name,"en0")) up=1;
    freeifaddrs(list);
    return up;
}
static int has_network(Ref dev) {
    Ref network=DeviceClientCopyCurrentNetwork(dev);
    if(network){CFRelease(network);return 1;}
    return 0;
}
static int allowed(Ref manager,Ref device) {
    return ManagerClientGetPower(manager) && ManagerClientGetUserAutoJoinState(manager) && !connected(device);
}
static Ref select_profile(CFArrayRef known) {
    Ref chosen=NULL;CFDateRef newest=NULL;
    int eligible=0,matching=0;
    for(CFIndex i=0;i<CFArrayGetCount(known);i++) {
        Ref saved=CFArrayGetValueAtIndex(known,i);
        if(!NetworkIsEnabled(saved) || NetworkIsAutoJoinDisabledUntilFirstUserJoin(saved) ||
           !NetworkIsWPAWPA2PSK(saved)) continue;
        CFDateRef date=NetworkGetLastAssociationDate(saved);
        CFDataRef name=NetworkGetSSIDData(saved);
        if(!date || CFGetTypeID(date)!=CFDateGetTypeID() || !name || CFGetTypeID(name)!=CFDataGetTypeID() || !CFDataGetLength(name)) continue;
        eligible++;
        for(CFIndex j=0;j<CFArrayGetCount(results);j++) {
            Ref seen=CFArrayGetValueAtIndex(results,j);
            CFDataRef other=NetworkGetSSIDData(seen);
            if(!other || !CFEqual(name,other)) continue;
            matching++;
            if(NetworkIsWPAWPA2PSK(seen) && NetworkIsSameSecurity(saved,seen) &&
                (!newest || CFDateCompare(date,newest,NULL)==kCFCompareGreaterThan)) {
                chosen=saved;newest=date;
            }
        }
    }
    note("saved=%ld enabled=%d matching=%d picked=%d\n",(long)CFArrayGetCount(known),eligible,matching,chosen!=NULL);
    return chosen;
}
int main(void) {
    console_fd=open("/dev/console",O_WRONLY|O_NOCTTY);
    if(console_fd<0) console_fd=STDERR_FILENO;
    note("startup\n");
    sleep(22);
    void *lib=dlopen("/System/Library/PrivateFrameworks/MobileWiFi.framework/MobileWiFi",RTLD_LAZY|RTLD_LOCAL);
    if(!lib){note("framework unavailable\n");return 0;}
#define LOAD(T,N,P) N=dlsym(lib,"WiFi" #N); if(!N){note("missing " #N "\n");return 0;}
    API(LOAD)
    Ref manager=ManagerClientCreate(NULL,0);
    if(!manager){note("no manager\n");return 0;}
    ManagerClientScheduleWithRunLoop(manager,CFRunLoopGetCurrent(),kCFRunLoopDefaultMode);
    CFArrayRef devices=NULL;
    for(int i=0;i<5;i++){
        int wait=0; pump(&wait,6);
        devices=ManagerClientCopyDevices(manager);
        if(devices && CFArrayGetCount(devices)) break;
        if(devices) CFRelease(devices);
        devices=NULL;
    }
    if(!devices || CFArrayGetCount(devices)!=1){note("device count=%ld\n",devices?(long)CFArrayGetCount(devices):0L);return 0;}
    Ref device=CFArrayGetValueAtIndex(devices,0);
    note("power=%d userAuto=%d connected=%d\n",ManagerClientGetPower(manager),ManagerClientGetUserAutoJoinState(manager),connected(device));
    CFDictionaryRef request=CFDictionaryCreate(NULL,NULL,NULL,0,NULL,NULL);
    CFDataRef firstName=NULL;
    for(int pass=0;pass<3;pass++){
        if(!allowed(manager,device)) goto supervise;
        scanned=0;
        int status=DeviceClientScanAsync(device,request,scan_done,NULL);
        note("scan requested=%d\n",status);
        pump(&scanned,44);
        if(!scanned || !allowed(manager,device)) goto supervise;
        CFArrayRef known=ManagerClientCopyNetworks(manager);
        Ref profile=(known && results)?select_profile(known):NULL;
        if(profile && allowed(manager,device)){
            CFDataRef name=NetworkGetSSIDData(profile);
            if(!name || (firstName && !CFEqual(firstName,name))){ if(known) CFRelease(known); goto supervise; }
            if(!firstName) firstName=(CFDataRef)CFRetain(name);
            finished=0; joining=1;
            int ret=DeviceClientAssociateAsync(device,profile,join_done,NULL);
            note("saved join requested=%d attempt=%d\n",ret,pass+1);
            if(ret!=0) joining=0;
            if(ret==0) pump(&finished,64);
            /* A callback alone does not mean the AP kept the link.
             * Never overlap pending joins or retry after seeing a live link. */
            if(ret==0 && !finished){ if(known) CFRelease(known); goto supervise; }
            int up=0;
            for(int step=0;step<8 && ret==0;step++){
                if(connected(device)){ up=1; break; }
                int wait=0; pump(&wait,1);
            }
            if(up){ note("done connected=1\n"); if(known) CFRelease(known); goto supervise; }
            note("no link after attempt=%d\n",pass+1);
        }
        if(known) CFRelease(known);
        if(results){CFRelease(results);results=NULL;}
        if(pass<2) nap(4+pass*2);
    }
supervise:
    /* Stay resident: when the link is gone (out of range, or the driver watched the beacons stop) and
     * Wi-Fi and auto-join are on, find the saved network again and ask wifid to join it. Back off
     * between attempts while no matching network is heard, and never start another join while one
     * is pending. */
    if(firstName) CFRelease(firstName);
    int delay=4;
    for(;;){
        if(joining){ int wait=0; pump(&wait,1); continue; }
        nap(1);
        if(has_network(device)){ delay=4; continue; }
        if(!ManagerClientGetPower(manager) || !ManagerClientGetUserAutoJoinState(manager)){ delay=4; continue; }
        scanned=0; finished=0;
        int status=DeviceClientScanAsync(device,request,scan_done,NULL);
        if(status!=0){
            note("rejoin scan requested=%d\n",status);
            nap(delay); if(delay<16) delay*=2; continue;
        }
        pump(&scanned,44);
        CFArrayRef known=ManagerClientCopyNetworks(manager);
        Ref profile=(known && results)?select_profile(known):NULL;
        int up=0;
        if(profile && !has_network(device)){
            finished=0; joining=1;
            int ret=DeviceClientAssociateAsync(device,profile,join_done,NULL);
            note("rejoin requested=%d delay=%d\n",ret,delay);
            if(ret!=0) joining=0;
            else {
                pump(&finished,64);
                if(finished){
                    for(int step=0;step<8;step++){
                        if(connected(device)){ up=1; break; }
                        int wait=0; pump(&wait,1);
                    }
                }
            }
            if(up){ note("rejoin done connected=1\n"); delay=4; }
            else if(!joining){ if(delay<16) delay*=2; }
        } else {
            if(delay<16) delay*=2;
        }
        if(known) CFRelease(known);
        if(results){CFRelease(results);results=NULL;}
        if(!joining) nap(delay);
    }
    return 0;
}
