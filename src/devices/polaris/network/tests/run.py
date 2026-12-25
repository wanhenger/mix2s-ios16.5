"""Run the offline Polaris network tests on Linux or WSL with Python 3 and Clang."""
from pathlib import Path
import subprocess
import sys
import tempfile


TESTS = Path(__file__).resolve().parent
NETWORK = TESTS.parent


def hotspot_tests(work):
    wifi = NETWORK / 'drivers/wifi'
    # The worker calls the actual power request hook, without XNU's scheduler.
    station = (wifi / 'hakios.sta.c').read_text()
    begin = station.index('int\nhakios_sta_ask_power(')
    end = station.index('\n}', begin) + 2
    (work / 'ap-power-under-test.inc').write_text(station[begin:end] + '\n')
    for case in ('ap', 'worker', 'net'):
        exe = work / case
        subprocess.run([
            'clang', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-I', work, '-I', wifi, '-I', NETWORK / 'drivers/modem', '-I', NETWORK / 'ath10k',
            TESTS / f'test-hotspot-{case}.c', '-o', exe,
        ], cwd=work, check=True, timeout=60)
        subprocess.run([exe], cwd=work, check=True, timeout=10)


def main():
    with tempfile.TemporaryDirectory(prefix='polaris-network-') as directory:
        work = Path(directory)
        for case in ('dhcp', 'control', 'ipa-timeout', 'data'):
            subprocess.run([sys.executable, '-B', TESTS / f'test-mobile-{case}.py'],
                           cwd=work, check=True, timeout=120)
        subprocess.run([sys.executable, '-B', TESTS / 'test-wifi-speed.py'],
                       cwd=work, check=True, timeout=60)
        hotspot_tests(work)


if __name__ == '__main__':
    main()
