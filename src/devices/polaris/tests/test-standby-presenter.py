"""Exercise the Polaris framebuffer's real presenter and dark-screen paths on a host.

Run under WSL with python3 test-standby-presenter.py [MiniIOMobileFramebuffer.cpp].
Pass the old pwr02 file to reproduce the queue spin without a device.
"""
from pathlib import Path
import os
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[3]
DEFAULT = ROOT / 'xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp'


def snippets(source):
    def method(name):
        start = re.search(r'^(?:void|bool|IOReturn)\nIOMobileFramebuffer::' + name + r'\(', source, re.M)
        if not start:
            raise ValueError(f'Could not find framebuffer method {name}')
        end = source.index('\n}', start.end())
        return source[start.start():end + 2]

    definitions = re.findall(
        r'^#define (?:SWAP_SIZE|SWAP_ID|SWAP_SURFACE|SWAP_LAYERS|SWAP_HELD_MS|'
        r'SWAP_QUEUE|INTF_FRAME_COUNT|SETTLE_MS|FAST_FRAMES)\b.*$', source, re.M)
    writers = source[source.index('static inline bool\ndisplayWriterEnter('):
                     source.index('static bool\npolarisDisplayInterface(')]
    # Keep the actual entry check and early exit. Any attempt at the lit path
    # from a dark queue is a failure, before the first GPU wait or scanout read.
    show = method('show')
    show = show[:show.index('uint32_t set = swapWord(')] + r'''
        (void)swap; (void)surfaces;
        assert(false && "dark frame reached the rendering path");
    }'''
    methods = [method(name) for name in (
        'presenter', 'swapWaitersLocked', 'trackSwapLocked', 'finishSwapLocked',
        'finishSwap', 'waitForSwap', 'completeLatchedSwap', 'retireNativeWaiters',
        'completeCopy', 'nativeHold', 'nativeRelease', 'nativeReleaseAll')]
    extras = []
    if 'static bool\npolarisDisplayDrain(' in source:
        definitions.append('#define TEST_DRAIN 1')
        start = source.index('static bool\npolarisDisplayDrain(')
        extras.append(source[start:source.index('\n}', start) + 2])
        extras.append(method('displayPower'))
        # Replace only the hardware portion of a flip. Run its real guard and
        # both call sites' guard handoff, including a late gate request.
        flip = method('flipPresent')
        extras.append(flip[:flip.index('if (fCopySlots != 3')] + r'''
            (void)sizeof(next);
            assert(gDisplayWriters == 1);
            ++fFlipCount;
        }''')
        for name in ('show', 'settle'):
            if not re.search(r'\bflipPresent\(\s*writer\s*\);', method(name)):
                raise ValueError(f'{name} must reuse its existing writer at the flip')
        full = method('show')
        tail = full[full.index('bool latchCompletion ='):full.index('} else if (!fGraphics)')]
        extras.append(r'''
            void IOMobileFramebuffer::copyAtGate(const uint8_t *swap) {
                DisplayWriterGuard writer;
                assert(writer.active);
                gDisplayPipelineOff = true;  // gate requested during this copy
                const bool presented = false;
                const unsigned gFBNative = 2;
            ''' + tail + '\n    }\n}')
    return '\n'.join([*definitions, STUBS, writers, FRAMEBUFFER, *methods, show, *extras, TESTS])


STUBS = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using IOReturn = unsigned;
using AbsoluteTime = uint64_t;
constexpr unsigned THREAD_UNINT = 0, THREAD_TIMED_OUT = 1, kMillisecondScale = 1;
constexpr unsigned kIOReturnSuccess = 0, kIOReturnTimeout = 1, NSEC_PER_MSEC = 1000000;
static const unsigned gFilter = 2;
static volatile bool gDisplayPipelineOff;
static unsigned gDisplayWriters;
static unsigned reads, drops, completions, releases, steps, queueWakes;
static bool draining, latchReady = true;
static void *ticketEvent, *capacityEvent, *queueEvent;

struct IOLock { bool held = false; };
struct Parked {};
void IOLockLock(IOLock *l) {
    assert(++steps < 128 && "presenter failed to block");
    assert(!l->held); l->held = true;
}
void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
void IOLockWakeup(IOLock *l, void *event, bool) {
    assert(l->held);
    if (event == ticketEvent) ++completions;
    if (event == capacityEvent) ++releases;
    if (event == queueEvent) ++queueWakes;
}
#ifdef TEST_DRAIN
static IOLock powerLock, *gDisplayPowerLock = &powerLock;
static bool gDisplayPower, transitionOK = true;
static uint32_t control, *gFlipCtl = &control;
IOLock *IOLockAlloc() { return &powerLock; }
bool polarisDisplayOn(bool *) {
    assert(powerLock.held);
    gDisplayPipelineOff = !transitionOK;
    return transitionOK;
}
bool polarisDisplayOff(bool *, uint32_t *) {
    assert(powerLock.held);
    gDisplayPipelineOff = transitionOK;
    return transitionOK;
}
bool dpuWaitFlushSleeping(uint32_t *ctl) { assert(ctl == gFlipCtl); return latchReady; }
#endif
void IOLockSleep(IOLock *l, void *event, unsigned) {
    assert(event == queueEvent);
    IOLockUnlock(l);
    throw Parked{};  // deterministic end of one run of the kernel worker
}
int IOLockSleepDeadline(IOLock *l, void *event, uint64_t, unsigned) {
    assert(l->held);
    assert(event == ticketEvent && "presenter polled instead of parking in the dark");
    return THREAD_TIMED_OUT;
}
uint64_t mach_absolute_time() { static uint64_t now; return ++now; }
void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *out) { *out = ms; }
void nanoseconds_to_absolutetime(uint64_t n, uint64_t *out) { *out = n; }
uint32_t swapWord(const uint8_t *s, unsigned at) {
    uint32_t v; memcpy(&v, s + at, sizeof(v)); return v;
}
struct MiniIOSurface { uint32_t sid, drawn = 0, refs = 0; };
MiniIOSurface pool[] = {{0}, {1}, {2}, {3}};
MiniIOSurface *MiniIOSurfaceDisplayCopy(uint32_t sid) {
    assert(sid > 0 && sid < 4);
    ++pool[sid].refs;
    return &pool[sid];
}
void MiniIOSurfaceDisplayDrop(MiniIOSurface *s) {
    assert(s && s->refs > 0 && "same queued surface released twice");
    --s->refs; ++drops;
}
void MiniIOSurfaceClearKept() {}
'''


FRAMEBUFFER = r'''
struct IOMobileFramebuffer {
    IOLock swap, display, *fSwapLock = &swap, *fLock = &display;
    struct Ticket { uint32_t id = 0, waiters = 0; bool active = false; } fSwapTickets[8];
    uint8_t fSwap[SWAP_QUEUE][SWAP_SIZE]{};
    MiniIOSurface *fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]{}, *fNativeHeld[3]{};
    unsigned fSwapFirst = SWAP_QUEUE - 1, fSwapsWaiting = 0, fStatSettleReused = 0;
    uint32_t fNativeHeldFrame[3]{}, fNativeHeldSwap[3]{}, fNativeHeldCount = 0;
    uint32_t regs[64]{}, *fIntf = regs, fDisplaySubmittedSwap = 0;
    bool fFilterFrame = false, fFlipOn = true, fNativeReading = false;
    bool fDisplaySubmittedPending = false;
    unsigned fFlipCount = 0;
    void flipPresent(const DisplayWriterGuard &writer);
    void copyAtGate(const uint8_t *);
    bool displayPower(bool);
    bool copyWaitReady() {
        assert(fLock->held);
        if (draining) assert(gDisplayPipelineOff && gDisplayWriters == 0);
        else assert(!gDisplayPipelineOff && gDisplayWriters != 0 && "unprotected scanout register access");
        ++reads;
        return latchReady;
    }
    void settle(const uint8_t *, MiniIOSurface **) { assert(false); }
    void show(const uint8_t *, MiniIOSurface **);
    void presenter();
    bool swapWaitersLocked();
    bool trackSwapLocked(uint32_t);
    void finishSwapLocked(uint32_t);
    void finishSwap(uint32_t);
    IOReturn waitForSwap(uint32_t);
    void retireNativeWaiters();
    void completeLatchedSwap();
    void completeCopy(bool native = false);
    bool nativeHold(uint32_t, uint32_t);
    void nativeRelease();
    void nativeReleaseAll();

    // Insert one accepted swap, with the same separate per-layer hold as present().
    void enqueue(uint32_t id, unsigned sid) {
        IOLockLock(fSwapLock);
        assert(fSwapsWaiting < SWAP_QUEUE && trackSwapLocked(id));
        unsigned slot = (fSwapFirst + fSwapsWaiting++) % SWAP_QUEUE;
        memcpy(fSwap[slot] + SWAP_ID, &id, sizeof(id));
        memcpy(fSwap[slot] + SWAP_SURFACE(0), &sid, sizeof(sid));
        fSwapSurfaces[slot][0] = sid ? MiniIOSurfaceDisplayCopy(sid) : nullptr;
        IOLockUnlock(fSwapLock);
    }
    void runUntilParked() {
        steps = 0;
        try { presenter(); assert(false); } catch (Parked &) {}
        assert(!swap.held && !display.held && gDisplayWriters == 0);
        assert(fSwapsWaiting == 0);
    }
};
'''


TESTS = r'''
int main() {
    IOMobileFramebuffer fb;
    ticketEvent = fb.fSwapTickets;
    capacityEvent = &fb.fSwapsWaiting;
    queueEvent = fb.fSwap;

    // A blank racing queued swaps must consume each exactly once. Exercise
    // wrapping of the FIFO, swap IDs, empty layers and ticket reuse.
    uint32_t id = UINT32_MAX;
    for (unsigned i = 0; i < 32; ++i) {
        steps = 0;
        gDisplayPipelineOff = false;
        unsigned first = fb.fSwapFirst, n = i % SWAP_QUEUE + 1;
        unsigned oldDrops = drops, oldReleases = releases, oldCompletions = completions;
        for (unsigned j = 0; j < n; ++j) fb.enqueue(id + j, i == 1 ? 0 : j + 1);
        fb.fSwapTickets[0].waiters = 1;
        gDisplayPipelineOff = true;
        fb.runUntilParked();
        assert(fb.fSwapFirst == (first + n) % SWAP_QUEUE);
        assert(releases == oldReleases + n && completions == oldCompletions + n);
        assert(drops == oldDrops + (i == 1 ? 0 : n) && reads == 0);
        for (auto &ticket : fb.fSwapTickets) assert(!ticket.active);
        fb.fSwapTickets[0].waiters = 0;
        for (unsigned j = 0; j < n; ++j) assert(fb.waitForSwap(id + j) == kIOReturnSuccess);
        id += n;
    }

    // Native scanout was already submitted when the clocks stopped. A new
    // dark swap must not retire that ticket, release its hold or poll MMIO.
    gDisplayPipelineOff = false;
    fb.enqueue(70, 0);
    assert(fb.nativeHold(3, 70));
    fb.fNativeReading = fb.fDisplaySubmittedPending = true;
    fb.fDisplaySubmittedSwap = 70;
    fb.completeCopy(true);
    fb.fSwapTickets[0].waiters = 1;
    fb.enqueue(71, 1);
    gDisplayPipelineOff = true;
    fb.retireNativeWaiters();
    fb.runUntilParked();
    assert(reads == 0 && pool[3].refs == 1 && !pool[1].refs);
    assert(fb.fDisplaySubmittedPending && fb.fSwapTickets[0].active);
    assert(fb.waitForSwap(71) == kIOReturnSuccess && fb.waitForSwap(70) == kIOReturnTimeout);
    gDisplayPipelineOff = false;
    fb.runUntilParked();
    assert(reads == 1 && !fb.fDisplaySubmittedPending && !fb.fSwapTickets[0].active);
    assert(fb.waitForSwap(70) == kIOReturnSuccess && pool[3].refs == 1);
    fb.fSwapTickets[0].waiters = 0;
    fb.nativeReleaseAll();

#ifdef TEST_DRAIN
    // Keep the outer writer admitted until the flip finishes, even if a
    // suspend request blocks new writers halfway through the copy.
    fb.enqueue(72, 0);
    fb.fNativeReading = true;
    assert(fb.nativeHold(3, 72));
    fb.copyAtGate(fb.fSwap[fb.fSwapFirst]);
    assert(!gDisplayWriters && fb.fFlipCount == 1 && !fb.fSwapsWaiting);
    assert(fb.fDisplaySubmittedPending && fb.fDisplaySubmittedSwap == 72);
    draining = true;
    latchReady = false;
    assert(!polarisDisplayDrain(&fb));
    assert(fb.fDisplaySubmittedPending && fb.fSwapTickets[0].active && pool[3].refs == 1);
    latchReady = true;
    assert(polarisDisplayDrain(&fb));
    assert(!fb.fDisplaySubmittedPending && !fb.fSwapTickets[0].active && pool[3].refs == 1);
    draining = false;
    unsigned before = queueWakes;
    transitionOK = false;
    assert(!fb.displayPower(true) && gDisplayPipelineOff && queueWakes == before);
    transitionOK = true;
    assert(fb.displayPower(true) && !gDisplayPipelineOff && queueWakes == before + 1);
    // An aborted gate must wake parked waiters too.
    transitionOK = false;
    assert(!fb.displayPower(false) && !gDisplayPipelineOff && queueWakes == before + 2);
    // No flip was submitted. Its ticket must not await a nonexistent latch.
    fb.fFlipOn = false;
    fb.enqueue(73, 0);
    fb.copyAtGate(fb.fSwap[fb.fSwapFirst]);
    assert(fb.fFlipCount == 1 && !fb.fSwapsWaiting && !fb.fDisplaySubmittedPending);
    assert(fb.waitForSwap(73) == kIOReturnSuccess && !gDisplayWriters);
    fb.nativeReleaseAll();
#else
    assert(false && "missing standby drain");
#endif
    for (auto &s : pool) assert(s.refs == 0);
    puts("PASS standby presenter: queue wrap, tickets, surface holds, native wait, drain, guarded flip and resume");
}
'''


def main():
    path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT
    compiler = os.environ.get('CXX', 'clang++')
    with tempfile.TemporaryDirectory() as d:
        cpp = Path(d) / 'presenter.cpp'
        exe = cpp.with_suffix('')
        cpp.write_text(snippets(path.read_text(encoding='utf-8')), encoding='utf-8')
        flags = ['-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Werror']
        sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
        probe = subprocess.run([compiler, *sanitizers, '-x', 'c++', '-', '-o', exe],
                               text=True, input='int main(){}', capture_output=True)
        if probe.returncode == 0:
            flags.extend(sanitizers)
        else:
            print('Sanitizer runtime unavailable, running assertions only.', file=sys.stderr)
        subprocess.run([compiler, *flags, cpp, '-o', exe], check=True)
        subprocess.run([exe], cwd=d, check=True, timeout=5)


if __name__ == '__main__':
    main()
