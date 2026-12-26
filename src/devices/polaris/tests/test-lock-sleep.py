"""Failure injection against the real display resume and touch parking code."""
from pathlib import Path
import subprocess
import tempfile

R = Path(__file__).resolve().parents[3]


def function(text, signature):
    start = text.index(signature + '\n{')
    return text[start:text.index('\n}', start) + 2]


def run(code):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test'
        subprocess.run(['c++', '-x', 'c++', '-std=c++17', '-Wall', '-Werror', '-O1',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-', '-o', exe],
                       input=code, text=True, check=True)
        subprocess.run([exe], check=True)


fb = (R / 'xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp').read_text()
display = function(fb, 'static bool\npolarisDisplayClockIsOn(uint32_t value)') + '\n'
display += function(fb, 'static bool\npolarisDisplayOn(struct PolarisDisplayPower * d)')
display = display.replace('__asm__ volatile ("dsb sy" ::: "memory");', '(void)0;')
run(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#define INTF_TIMING_ENGINE_EN 0
#define INTF_FRAME_COUNT 4
struct PolarisDisplayClock { uint32_t offset, saved; };
struct PolarisDisplayPower {
    int mode; bool ready, off, debug; unsigned clock_count, restore_failures;
    volatile uint32_t *intf; uint32_t timing; PolarisDisplayClock clocks[7];
};
static bool gDisplayPipelineOff = true, clockReady, framesMove;
static unsigned writes;
static uint32_t branches[7], intf[2];
static void IOLog(const char *, ...) {}
static unsigned cpuDisplay=1;
static void hakios_native_cpus_display(unsigned asleep) {cpuDisplay=asleep;}
static void IOSleep(unsigned) { if (intf[0] && framesMove) ++intf[1]; }
static bool polarisDisplayClockWrite(PolarisDisplayPower *, unsigned off, uint32_t value) {
    ++writes; branches[off] = value; return true;
}
static uint32_t polarisDisplayClockRead(PolarisDisplayPower *, unsigned off) {
    return branches[off] | (clockReady ? 0 : 0x80000000u);
}
''' + display + r'''
int main() {
    PolarisDisplayPower d{}; d.mode=2; d.ready=true; d.off=true;
    d.intf=intf; d.timing=1; d.clock_count=7;
    for (unsigned i=0; i<7; ++i) d.clocks[i]={i,1};
    assert(!polarisDisplayOn(&d));
    assert(d.off && gDisplayPipelineOff && !intf[0] && cpuDisplay==1);
    for (unsigned b:branches) assert(!(b&1));
    clockReady=true;
    for (unsigned attempt=0; attempt<3; ++attempt) {
        assert(!polarisDisplayOn(&d));
        assert(d.off && gDisplayPipelineOff && !intf[0] && cpuDisplay==1);
        for (unsigned b:branches) assert(!(b&1));
    }
    framesMove=true;
    assert(polarisDisplayOn(&d));
    assert(!d.off && !gDisplayPipelineOff && intf[0] && cpuDisplay==0);
    for (unsigned b:branches) assert(b&1);
    unsigned old=writes; assert(polarisDisplayOn(&d)); assert(old==writes);
    puts("PASS failed clock/frame resumes roll back; later wake succeeds");
}
''')

syn = (R / 'devices/polaris/drivers/input/hakios.synaptics.c').read_text()
chunks = [function(syn, name) for name in (
    'void\nhakios_synaptics_display_set(unsigned power)', 'static void\nsyn_wait_display(void)',
    'static void\nsyn_release(void)',
    'static bool\nsyn_decode(const uint8_t *raw, unsigned slot, uint32_t *x, uint32_t *y, bool *present)',
    'static void\nsyn_report(void)')]
start = syn.index('\t\t\tsyn_wait_display();')
prefix = syn[start:syn.index('\t\t\tsyn_frames++;', start)]
run(r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#define SYNAPTICS_MAX_SLOTS 10
#define SYNAPTICS_SLOT_BYTES 8
#define SYNAPTICS_BAD_FRAMES 3
#define THREAD_UNINT 0
#define THREAD_CONTINUE_NULL 0
#define THREAD_AWAKENED 0
#define HAKIOS_TOUCH_UP 3
#define HAKIOS_TOUCH_DOWN 1
#define HAKIOS_TOUCH_MOVE 2
using event_t=void*;
static volatile bool syn_display_on=true;
static uint32_t syn_display_wake, syn_display_generation, syn_blocked_slots;
static uint32_t syn_reports, syn_trace, syn_bad, syn_max_x=1080, syn_max_y=2160;
static bool syn_page_valid=true, waiting, failRead;
static unsigned parks, blocks, downs, ups, schedule;
static uint8_t syn_f12_data, rawData[80];
static unsigned syn_slots=2;
static struct { bool down; uint32_t x,y; } syn_contact[10];
void hakios_synaptics_display_set(unsigned);
static void hakios_tl(const char*,...) {}
static void thread_wakeup(event_t) { waiting=false; }
static void assert_wait(event_t, int) {
    waiting=true; ++parks;
    if(schedule==1) hakios_synaptics_display_set(1);
}
static void thread_block(int) {
    ++blocks; assert(blocks<10);
    if(schedule==2 && blocks==1) waiting=false; // spurious wake
    else hakios_synaptics_display_set(1);
}
static void *current_thread() { return nullptr; }
static void clear_wait(void*,int) { waiting=false; }
static bool syn_read(uint16_t,uint8_t *out,unsigned n) {
    assert(syn_display_on && !waiting);
    if(failRead) return false;
    memcpy(out,rawData,n); return true;
}
static void hakios_touch_post(unsigned type,unsigned,unsigned,unsigned) {
    if(type==HAKIOS_TOUCH_DOWN) ++downs;
    if(type==HAKIOS_TOUCH_UP) ++ups;
}
''' + '\n'.join(chunks) + '\nstatic void poll() { static uint32_t display_generation;\n' + prefix + r'''
    syn_report();
}
int main() {
    rawData[0]=1; rawData[1]=100; rawData[3]=100;
    poll(); assert(downs==1);
    hakios_synaptics_display_set(0); schedule=1; poll();
    assert(parks==1 && !blocks && !waiting && ups==1 && downs==1);
    assert(!syn_page_valid && (syn_blocked_slots&3)==1);
    poll(); assert(downs==1);
    failRead=true; poll(); failRead=false; assert((syn_blocked_slots&3)==1);
    rawData[0]=0; poll(); assert(!(syn_blocked_slots&3));
    rawData[0]=1; poll(); assert(downs==2);
    // A complete off/on edge between polls still quarantines held contacts.
    hakios_synaptics_display_set(0); hakios_synaptics_display_set(1); poll();
    assert(downs==2 && ups==2 && (syn_blocked_slots&3)==1);
    hakios_synaptics_display_set(0); schedule=2; poll();
    assert(parks==3 && blocks==2 && !waiting && downs==2);
    rawData[0]=0; poll(); rawData[0]=1; poll(); assert(downs==3);
    puts("PASS parking, wake-before-block, spurious wake, rapid relock, held contact and read failure");
}
''')
