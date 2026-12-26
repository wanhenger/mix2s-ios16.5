"""Run actual frame-demand DVFS with mock hardware and existing scene regressions."""
import ast
import subprocess
import tempfile
from pathlib import Path
W=Path(__file__).resolve().parent
O=W.parent
def literal(file,name):
    tree=ast.parse((W/file).read_text())
    return next(ast.literal_eval(n.value) for n in tree.body if isinstance(n,ast.Assign)
        and isinstance(n.targets[0],ast.Name) and n.targets[0].id==name)
mock=literal('fixtures/governor.py','mock')+'''
#define NSEC_PER_SEC 1000000000ULL
static void nanoseconds_to_absolutetime(uint64_t x,uint64_t *out){*out=x;}
static void absolutetime_to_nanoseconds(uint64_t x,uint64_t *out){*out=x;}
bool sched_polaris_standby,sched_polaris_background;
'''
mock=mock.replace('    if (strcmp(name, "cpufreq_touch")) return false;',
    '    if (!strcmp(name,"cpufreq_interactive")){*(uint32_t *)value=3;return true;}\n'
    '    if (!strcmp(name,"cpufreq_scene_touch")){*(uint32_t *)value=2400;return true;}\n'
    '    if (!strcmp(name,"cpufreq_frame")){*(uint32_t *)value=1;return true;}\n'
    '    if (strcmp(name, "cpufreq_touch")) return false;')
driver=(O/'drivers/power/hakios.cpufreq.c').read_text()
driver=driver[driver.index('#define OSM_LITTLE_PHYS'):driver.index('\nvoid\nhakios_cpufreq_init(void)')]
driver=driver.replace('__asm__ volatile ("dsb sy" ::: "memory");','__sync_synchronize();')
support,setup=literal('fixtures/governor.py','tests').split('int main(void) {',1)
setup=setup[:setup.index('    sample(10, 5, 0);')]
tests=literal('fixtures/scene.py','tests').replace('expect_mhz(1824,576);assert(govScene==SCENE_NORMAL);',
    'expect_mhz(2400,576);assert(govSceneTouchKhz==2400000 && govFrameBoost && govScene==SCENE_NORMAL);')
extra=r'''
    assert(govFrameUntil==0 && !govFrameActive);
    hakios_cpufreq_frame(25000,16666);assert(govFrameUntil==0); /* No recent input. */
    hakios_cpufreq_touch();run_tick(5,0);expect_mhz(2400,576);
    hakios_cpufreq_frame(16666,16666);hakios_cpufreq_frame(18000,16666);
    hakios_cpufreq_frame(90000,16666);hakios_cpufreq_frame(25000,0);
    assert(govFrameUntil==0);
    hakios_cpufreq_frame(25000,16666);
    assert(govFrameUntil>now && !govFrameActive);expect_mhz(2400,576); /* Callback posts only. */
    run_tick(5,0);assert(govFrameActive);expect_mhz(2803,1152);
    sample(2,5,0);assert(govFrameActive);expect_mhz(2803,1152);
    sample(2,5,0);assert(!govFrameActive);expect_mhz(1612,576);
    hakios_cpufreq_touch();hakios_cpufreq_frame(30000,16666);
    temperature(600);run_tick(5,0);assert(!govFrameActive);
    temperature(400);hakios_cpufreq_touch();hakios_cpufreq_frame(30000,16666);
    run_tick(5,0);assert(govFrameActive);expect_mhz(2803,1152);
    dark=true;run_tick(5,0);assert(!govFrameActive && govFrameUntil==0);expect_mhz(825,300);
    hakios_cpufreq_frame(30000,16666);assert(govFrameUntil==0);
    dark=false;run_tick(5,0);hakios_cpufreq_touch();hakios_cpufreq_frame(30000,16666);
    memset(sensors,0,sizeof(sensors));sample(10,100,100);
    assert(govSensorFault && !govFrameActive);expect_mhz(825,300);
    temperature(400);sample(30,5,0);expect_mhz(825,300);
    puts("PASS frame feedback: recent-input gate, valid frame budget, deferred OSM writes, short dual-cluster boost, expiration, temperature gate, sleep and sensor priority");
'''
tests=tests.replace('    struct scene_policy p={0};',extra+'    struct scene_policy p={0};')
header=(O/'drivers/input/polaris_interactive_policy.h').read_text()
fb=(O/'xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp').read_text()
assert fb.count('hakios_cpufreq_frame(')==2
assert 'NSEC_PER_SEC/NSEC_PER_USEC/refreshHz()' in fb
code='\n'.join([mock,header,driver,support,'int main(void) {',setup,tests])
with tempfile.TemporaryDirectory() as tmp:
    source=Path(tmp)/'feedback.c';source.write_text(code);binary=source.with_suffix('')
    subprocess.run(['clang','-std=c11','-O1','-Wall','-Werror','-Wno-unused-function',
        '-fsanitize=address,undefined',str(source),'-o',str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
