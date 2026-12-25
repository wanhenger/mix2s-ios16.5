"""Exercise the actual XNU bridge with synthetic Ethernet packets and a busy radio."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
bridge = Path("drivers/wifi/hakios.lx.c")
src = (root / bridge).read_text()
worker = src[src.index("#define LX_QUEUE"):src.index("static struct hakios_net_link lx_link =")]
test = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#define __unused __attribute__((unused))
#define LCK_MTX_DECLARE(n,g) int n
#define LCK_SLEEP_DEFAULT 0
#define THREAD_UNINT 0
#define THREAD_TIMED_OUT 2
#define HAKIOS_NET_FRAME_MAX 1514
typedef void *event_t;
typedef int wait_result_t;
typedef const uint8_t *mbuf_t;
static jmp_buf done;
static unsigned wakes, sent, busy, fail_copy;
static uint8_t order[128];
static void lck_mtx_lock(int *p){assert(!*p); *p=1;}
static void lck_mtx_unlock(int *p){assert(*p); *p=0;}
static void lck_mtx_sleep(int *p,int a,event_t e,int b){lck_mtx_unlock(p);longjmp(done,1);}
static int lck_mtx_sleep_deadline(int *p,int a,event_t e,int b,uint64_t d){assert(*p);return THREAD_TIMED_OUT;}
static void thread_wakeup(event_t e){assert(e);wakes++;}
static uint64_t mach_absolute_time(void){return 0;}
static uint64_t lx_os_nanoseconds(void){return 1;}
static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *a){*a=n;}
static int mbuf_copydata(mbuf_t p,size_t off,size_t n,void *dst){
    if(fail_copy && off) return -1;
    memcpy(dst,p+off,n);return 0;
}
static int lx_transmit(const uint8_t *p,unsigned long n);
''' + worker + r'''
static struct lx_frame slots[LX_QUEUE];
static int lx_transmit(const uint8_t *p,unsigned long n){
    assert(!lx_queue_lock && n && sent<sizeof order);
    if(busy){busy--;return EAGAIN;}
    order[sent++]=p[0];return 0;
}
static void drain(void){
    if(!setjmp(done))lx_queue_runs(NULL,0);
    assert(!lx_queue_lock && lx_queue_in==lx_queue_out && lx_setup_in==lx_setup_out);
}
static void put16(uint8_t *p,unsigned n){p[0]=n>>8;p[1]=n;}
static void put32(uint8_t *p,uint32_t n){put16(p,n>>16);put16(p+2,n);}
static void ip(uint8_t *p,unsigned h,unsigned proto,unsigned len){
    memset(p,0,160);put16(p+12,h==34?0x0800:0x86dd);
    if(h==34){p[14]=0x45;p[23]=proto;put16(p+16,len+20);}
    else {p[14]=0x60;p[20]=proto;p[21]=255;put16(p+18,len);}
}
static void ack(uint8_t *p,unsigned h,unsigned n,uint32_t seq){
    ip(p,h,6,n);uint8_t *t=p+h;t[12]=n*4;t[13]=16;t[14]=23;
    put32(t+8,seq);if(n==32)put32(t+20,0x0101080a);
}
int main(void){
    lx_queue=slots;lx_queue_in=lx_queue_out=lx_setup_in=lx_setup_out=UINT32_MAX-3;
    uint8_t p[160]={0},d[160];
    for(unsigned i=0;i<64;i++){p[0]=i;assert(lx_link_transmit(p,160));}
    assert(!lx_link_transmit(p,160));
    ip(d,34,17,32);put16(d+36,53);put16(d+38,32);
    for(unsigned i=0;i<16;i++){d[0]=128+i;assert(lx_link_transmit(d,66));}
    assert(!lx_link_transmit(d,66) && lx_setup_drop==1 && wakes==1);
    busy=2;drain();assert(sent==80 && lx_tx_timeouts==2);
    for(unsigned i=0;i<16;i++)assert(order[i+i/4]==128+i);
    for(unsigned i=0;i<4;i++)assert(order[4+i*5]==i);
    assert(order[79]==63);
    fail_copy=1;assert(!lx_link_transmit(p,160));fail_copy=0;
    assert(lx_queue_in==lx_queue_out);
    for(unsigned h=34;h<=54;h+=20){
        ip(p,h,6,20);p[h+12]=80;p[h+13]=2;assert(lx_setup_packet(p,h+20));
        p[h+13]=18;assert(!lx_setup_packet(p,h+20));
        ip(p,h,17,48);put16(p+h+2,53);put16(p+h+4,48);assert(lx_setup_packet(p,h+48));
        put16(p+h+2,443);assert(!lx_setup_packet(p,h+48));
        for(unsigned n=20;n<=32;n+=12){
            sent=0;unsigned start=lx_ack_merged;
            for(unsigned i=0;i<7;i++)assert(lx_link_transmit(d,1));
            for(unsigned i=0;i<5;i++){
                ack(p,h,n,UINT32_MAX-2+i);assert(lx_link_transmit(p,h+n));
            }
            assert(lx_ack_merged==start+3 && lx_queue_in-lx_queue_out==9);
            assert(lx_be32(slots[(lx_queue_in-2)%LX_QUEUE].bytes+h+8)==0);
            assert(lx_link_transmit(p,h+n)); /* duplicate */
            put32(p+h+8,2);assert(lx_link_transmit(p,h+n));
            p[h+14]++;put32(p+h+8,3);assert(lx_link_transmit(p,h+n));
            p[h+1]++;put32(p+h+8,4);assert(lx_link_transmit(p,h+n));
            p[h+13]=0x50;assert(!lx_plain_ack(p,h+n));
            p[h+13]=16;p[h+12]|=1;assert(!lx_plain_ack(p,h+n));
            ack(p,h,n,5);p[h+14]=0;assert(!lx_plain_ack(p,h+n));
            ack(p,h,n,6);if(n==32){p[h+20]=5;assert(!lx_plain_ack(p,h+n));}
            if(h==34)p[20]=0x20;else p[20]=44;
            assert(!lx_plain_ack(p,h+n) && lx_ack_merged==start+3);
            drain();assert(sent==13);
        }
    }
    /* Interleaved connections share a saturated queue. A flow's latest
       ACK may replace its own earlier ACK, never the head or a data packet. */
    for(unsigned h=34;h<=54;h+=20){
        sent=0;unsigned start=lx_ack_merged;
        for(unsigned i=0;i<64;i++){
            ack(p,h,20,100);put16(p+h,i+1);assert(lx_link_transmit(p,h+20));
        }
        for(unsigned i=0;i<64;i++){
            ack(p,h,20,200);put16(p+h,i+1);assert(lx_link_transmit(p,h+20)==(i!=0));
        }
        assert(lx_ack_merged==start+63);
        for(unsigned i=0;i<64;i++){
            struct lx_frame *s=&slots[(lx_queue_out+i)%LX_QUEUE];
            assert(lx_be16(s->bytes+h)==i+1 && lx_be32(s->bytes+h+8)==(i?200:100));
        }
        drain();assert(sent==64);
        sent=0;start=lx_ack_merged;
        for(unsigned i=0;i<5;i++)assert(lx_link_transmit(d,1));
        ack(p,h,20,100);assert(lx_link_transmit(p,h+20));
        p[h+13]=0x18;assert(lx_link_transmit(p,h+20));
        ack(p,h,20,200);assert(lx_link_transmit(p,h+20));
        assert(lx_ack_merged==start);drain();
        sent=0;
        for(unsigned i=0;i<3;i++){d[0]=40+i;assert(lx_link_transmit(d,66));}
        for(unsigned i=0;i<5;i++){
            ack(p,h,20,100+i);p[0]=50+i;put16(p+h,1111);if(!i)p[h+13]=2;
            assert(lx_link_transmit(p,h+20));
        }
        assert(lx_setup_in-lx_setup_out==7 && lx_queue_in-lx_queue_out==1);
        drain();assert(sent==8);
        for(unsigned i=0;i<5;i++)assert(order[i+3]==50+i);
        p[h+13]=2;assert(lx_promote(p,h+20,true,true,10));
        p[h+13]=16;assert(!lx_promote(p,h+20,false,true,3000000010ull));
    }
    puts("PASS 63 interleaved ACKs replaced at capacity, busy head immutable, TCP flow ordering and expiry");
    ip(p,54,58,24);p[54]=135;assert(lx_setup_packet(p,78));
    memset(p,0,160);put16(p+12,0x0806);assert(lx_setup_packet(p,42));
    for(unsigned i=0;i<128;i++){
        uint8_t tiny[i+1];memset(tiny,0,i+1);
        (void)lx_plain_ack(tiny,i);(void)lx_setup_packet(tiny,i);
    }
    puts("PASS setup fairness, saturation, busy retry, wrap, IPv4/IPv6, ACK bounds and exceptions");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    dest = Path(tmp)
    exe = dest / "speed"
    subprocess.run(["clang", "-O1", "-std=gnu11", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-x", "c", "-", "-o", exe], input=test, text=True, check=True)
    subprocess.run([exe], check=True, timeout=5)
