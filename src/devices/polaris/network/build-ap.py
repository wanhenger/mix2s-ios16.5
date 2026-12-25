"""Build a separate ath10k object with WPA2 AP support, preserving all baselines."""
import argparse
from pathlib import Path
import hashlib
import json
import shutil
import subprocess
import tempfile

AP = Path(__file__).resolve().parent
ATH = Path('xnu-deps/build/ath10k')
WLAN = Path('wifi/wcn3990/src')


def replace(s, old, new):
    if s.count(old) != 1:
        raise ValueError(f'Unexpected station source near {old!r}')
    return s.replace(old, new)


def prepare(dest, source, station_overlay=None):
    for name in ['wifi/wcn3990', ATH / 'src', ATH / 'gen', 'xnu-src']:
        shutil.copytree(source / name, dest / name, symlinks=True)
    for name in [ATH / 'freebsd', 'xnu-deps/host']:
        (dest / name).symlink_to(source / name, target_is_directory=True)
    (dest / 'tools').mkdir()
    for name in ['tools/mk-ath10k.sh', 'xnu-env.sh']:
        shutil.copy2(source / name, dest / name)
    if station_overlay is not None:
        for name in ['wifi', ATH / 'src']:
            shutil.copytree(station_overlay / name, dest / name, dirs_exist_ok=True)
    for name in ('ap_wire.h','ap_wpa.inc','ap_radio.inc'):
        shutil.copy2(AP / 'ath10k' / name, dest / WLAN / name)
    shutil.copy2(AP / 'drivers/wifi/polaris_hotspot_ap.h', dest / WLAN)
    shutil.copy2(AP / 'ath10k/ap_wmi.inc', dest / ATH / 'src/ath10k')
    for path, header in [(dest / ATH / 'src/ath10k/mac.c', 'ap_wmi.inc'), (dest / WLAN / 'lx_wpa.c','ap_wpa.inc')]:
        with path.open('a') as fp:
            fp.write(f'\n#include "{header}"\n')
    path = dest / ATH / 'src/ath10k/mac.c'
    code = path.read_text()
    # key_drop() releases its key even if the firmware did not acknowledge
    # DISABLE_KEY. Only retire that exact reference, never a replacement.
    code = replace(code, 'else if (peer && cmd == DISABLE_KEY)\n\t\tpeer->keys[key->keyidx] = NULL;',
                   'else if (peer && cmd == DISABLE_KEY && peer->keys[key->keyidx] == key)\n'
                   '\t\tpeer->keys[key->keyidx] = NULL;')
    tail = '''\tmutex_unlock(&ar->conf_mutex);
\treturn ret;
}

static void ath10k_set_default_unicast_key'''
    code = replace(code, 'exit:\n' + tail, '''exit:
\tif (ret && cmd == DISABLE_KEY) {
\t\t/* The caller frees key on failure, too. Recheck after the WMI wait. */
\t\tspin_lock_bh(&ar->data_lock);
\t\tpeer = ath10k_peer_find(ar, arvif->vdev_id, peer_addr);
\t\tif (peer && peer->keys[key->keyidx] == key)
\t\t\tpeer->keys[key->keyidx] = NULL;
\t\tspin_unlock_bh(&ar->data_lock);
\t}
''' + tail)
    path.write_text(code)
    path = dest / WLAN / 'lx_80211.c'
    code = path.read_text()
    code = replace(code, 'static struct lx_radio *the_radio;', '''#include "polaris_hotspot_ap.h"
static bool ap_mode;
static struct lx_radio *the_radio;''')
    code = replace(code, 'vif->type = NL80211_IFTYPE_STATION;', '''vif->type = __atomic_load_n(&ap_mode, __ATOMIC_ACQUIRE) ? NL80211_IFTYPE_AP : NL80211_IFTYPE_STATION;''')
    code = replace(code, 'radio->frames++;\n\tif (radio->joined', '''radio->frames++;
    if (__atomic_load_n(&ap_mode, __ATOMIC_ACQUIRE)) {
        unsigned flags = status->flag;
        if (!(flags & (RX_FLAG_FAILED_FCS_CRC | RX_FLAG_MMIC_ERROR | RX_FLAG_ONLY_MONITOR))) {
            if (!(flags & RX_FLAG_8023) && skb->len >= 24 && (skb->data[0] & 0x0c) == 0) {
                uint8_t t = skb->data[0];
                if (t == 0xb0 || t == 0 || t == 0x20 || t == 0xc0 || t == 0xa0)
                    lx_os_ap_enqueue(AP_MGMT, skb->data, skb->len);
            } else if ((flags & RX_FLAG_8023) || (skb->len >= 32 && (skb->data[1] & 3) == 1 &&
                       !memcmp(skb->data + 4, hw->wiphy->perm_addr, 6) &&
                       to_ethernet(skb, (flags & RX_FLAG_IV_STRIPPED) != 0))) {
                if (skb->len >= 14 && skb->data[12] == 0x88 && skb->data[13] == 0x8e)
                    lx_os_ap_enqueue(AP_EAPOL, skb->data, skb->len);
                else if (skb->len >= 14 && (flags & RX_FLAG_DECRYPTED))
                    lx_os_ap_enqueue(AP_DATA, skb->data, skb->len);
            }
        }
        dev_kfree_skb_any(skb);
        return;
    }
\tif (radio->joined''')
    code = replace(code, 'static struct hakios_sta_ops boundary = {', '#include "ap_radio.inc"\n\nstatic struct hakios_sta_ops boundary = {')
    code = replace(code, 'lx_os_station(&boundary);','lx_os_ap_register(&ap_ops);\n\tlx_os_station(&boundary);')
    code = replace(code, 'lx_os_station(NULL);','lx_os_station(NULL);\n\tlx_os_ap_register(NULL);')
    path.write_text(code)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='HakiOS tree with prepared WCN3990 and ath10k sources and build tools')
    parser.add_argument('output', type=Path, help='directory for the object, build log and checksums')
    parser.add_argument('--station-overlay', type=Path, help='station changes in wifi/ and xnu-deps/build/ath10k/src/ if not already integrated')
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(prefix='polaris-ap-') as d:
        stage = Path(d)
        prepare(stage, args.source.resolve(), args.station_overlay)
        with (output / 'build.log').open('w') as log:
            subprocess.run(['bash','tools/mk-ath10k.sh'],cwd=stage,stdout=log,stderr=subprocess.STDOUT,check=True)
        obj = stage / ATH / 'out/ath10k.o'
        names = subprocess.check_output(['llvm-nm','-u',obj],text=True)
        for suffix in ('enqueue','link','deliver','register'):
            assert '_lx_os_ap_' + suffix in names
        blob = obj.read_bytes()
        assert b'polaris-ap: firmware accepted' in blob and b'NO BEACON FROM THE ACCESS POINT' in blob
        (output/'ath10k.o').write_bytes(blob)
        inputs = [p for p in (AP/'ath10k').iterdir() if p.is_file()] + [AP/'drivers/wifi/polaris_hotspot_ap.h',Path(__file__).resolve()]
        manifest = {'sha256':hashlib.sha256(blob).hexdigest(), 'bytes':len(blob),
                    'sources':{str(p.relative_to(AP)):hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs}}
        (output/'build.json').write_text(json.dumps(manifest,indent=2)+'\n')
        print(json.dumps(manifest,indent=2))

if __name__ == '__main__':
    main()
