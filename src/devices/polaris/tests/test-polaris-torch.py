"""Run the Polaris service against a FLASH_V2 model that samples current at enable."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'drivers/camera/hakios.torch.polaris.c').read_text()


def part(start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


test = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define DEVFS_CHAR 0
#define UID_ROOT 0
#define GID_WHEEL 0
static void note(const char *fmt,...){(void)fmt;}
#define say(...) ((void)0)
static int torch_cdevsw;
struct peripheral { int unused; };
static struct peripheral flash;
static uint32_t wanted, shown, flash_sequence, flash_requested, flash_shown;
static unsigned max_secs=30, tick, edges;
static uint64_t clock_ms;
static bool broken, leaving, forcing;
static int temperature=46, fail_reg=-1;
static int hakios_battery_temperature(void){return temperature;}
static int cdevsw_add(int n,void *p){(void)n;(void)p;return 1;}
static int makedev(int a,int b){return a+b;}
static void *devfs_make_node(int a,int b,int c,int d,int e,const char *f){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;return (void *)1;}
static const char *trouble(void){return temperature>=45?"hot":NULL;}
static void give_up(const char *why){(void)why;broken=true;}
static uint64_t now_ms(void){return clock_ms;}
''' + part('#define FLASH_REVISION1', 'static const uint8_t writable_regs') + r'''
static uint8_t regs[256], latched;
static unsigned dropped, reads, delay_us;
static void spin_us(uint32_t us){delay_us+=us;}
#define DROPPED "the transfer was dropped"
''' + part('static bool\nretry_dropped(', 'static const char *\nspmi_read_once(') + r'''
static const char *spmi_read_once(const struct peripheral *device, uint8_t reg, uint8_t *value, uint32_t count){
    assert(device==&flash && count==1);
    reads++;
    if (reg==FLASH_EN_LED_CTRL && dropped) {dropped--; return DROPPED;}
    *value=regs[reg]; return NULL;
}
''' + part('static bool\nget(const struct peripheral', '/* only the bits') + r'''
static bool put(uint8_t reg, uint8_t value){
    if (broken && !forcing) return false;
    if (fail_reg==reg) {fail_reg=-1; broken=true; return false;}
    if (reg==FLASH_EN_LED_CTRL && (value&3)) {
        assert(temperature<45 && !broken && !(regs[reg]&3) && (value&3)==3);
        assert((regs[FLASH_MODULE_EN]&0x80) && !(regs[FLASH_IRESOLUTION]&15));
        assert(regs[FLASH_ITARGET0]==regs[FLASH_ITARGET0+1]);
        assert(regs[FLASH_SAFETY_TIMER0]==regs[FLASH_SAFETY_TIMER0+1]);
        latched=regs[FLASH_ITARGET0]; edges++;
    }
    regs[reg]=value; return true;
}
''' + part('static bool\nput_bits(', 'static void\nfind_channel(') + part('static bool configured, lit;', 'static bool pulse(') + r'''
static void check_on(unsigned level, unsigned code, unsigned count){
    assert(lit && shown==level && !flash_shown && edges==count && latched==code);
    assert(regs[FLASH_SAFETY_TIMER0]==0x13 && (regs[FLASH_EN_LED_CTRL]&3)==3);
}
static void check_off(void){
    assert(!lit && !shown && !flash_shown && !(regs[FLASH_EN_LED_CTRL]&3));
    assert(!(regs[FLASH_MODULE_EN]&0x80));
}
static void wait_ms(unsigned ms){
    clock_ms+=ms;
    switch(++tick){
    case 1: check_off(); assert(!edges); temperature=44; break;
    case 2: check_off(); wanted=0; break;
    case 3: wanted=250; break;
    case 4: check_on(250,1,1); wanted=500; break;
    case 5: check_on(500,2,2); wanted=850; break;
    case 6: check_on(850,4,3); wanted=1000; break;
    case 7: check_on(1000,5,4); dropped=3; wanted=950; break;
    case 8: check_on(950,5,4); wanted=850; break;
    case 9: check_on(850,4,5); assert(!dropped && delay_us==175); wanted=500; break;
    case 10: check_on(500,2,6); wanted=250; break;
    case 11: check_on(250,1,7); clock_ms=30210; break; // 30 s after first enable
    case 12: check_off(); wanted=1000; break;
    case 13: check_off(); wanted=0; break;
    case 14: wanted=250; break;
    case 15: check_on(250,1,8); flash_requested=200; flash_sequence++; break;
    case 16: assert(lit && flash_shown && !shown && latched==39 && edges==9);
             assert(regs[FLASH_SAFETY_TIMER0]==0x93); clock_ms+=200; break;
    case 17: check_on(250,1,10); temperature=45; break;
    case 18: check_off(); temperature=44; break;
    case 19: check_off(); wanted=0; break;
    case 20: wanted=750; break;
    case 21: check_on(750,4,11); fail_reg=FLASH_EN_LED_CTRL; wanted=500; break;
    default: assert(0);
    }
}
''' + part('static void\nserve(void)', '/* ---- the start') + r'''
int main(void){
    uint8_t value=0xff;
    dropped=10;
    assert(!get(&flash,FLASH_EN_LED_CTRL,&value));
    assert(reads==8 && dropped==2 && delay_us==3175 && value==0xff);
    dropped=delay_us=0;
    assert(!retry_dropped("the transfer failed",0,0x4c));
    assert(!retry_dropped("the arbiter refuses",0,0x4c));
    assert(!retry_dropped("no answer from the arbiter",0,0x4c));
    assert(!delay_us);
    wanted=250; flash_requested=100; flash_sequence=1;
    serve();
    assert(tick==21 && broken && edges==11); check_off();
    puts("PASS four levels, deduplication, 3 dropped reads, retry limit, timeout, flash restore, heat and failed disable");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path / 'test.c').write_text(test)
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', str(path / 'test.c'),
                    '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
