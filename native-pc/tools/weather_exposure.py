"""Adds each weather's exposure settings (TIME_OF_DAY_PARAMS) to the runtime's
local weather files, %LOCALAPPDATA%\\InfamousNative\\weather\\<weather>.txt:

    exposure <EXPOSURE> <EXPOSURE_ADAPT> <MID_GREY> <ADAPT_MIN> <ADAPT_MAX> <ADAPT_SPEED>

(fields +0x2d0 .. +0x2e4 of the settings object; used by the exposure pass,
see RESEARCH_NOTES "Exposure and tone map"). Values come from
world_seaport.xpps through tools/xpps_script.py: section 69 holds the blocks
for dismal, hdr_night, sunset_candy, prototype, blustery, early_morning (in
that order), section 156 hazy_sunset. Output is derived from your game files
and stays outside the repository.

    python tools/weather_exposure.py <eboot.bin> <world_seaport.xpps>
"""
from __future__ import annotations

import os
import subprocess
import sys

PROPS = ['EXPOSURE', 'EXPOSURE_ADAPT', 'MID_GREY', 'EXPOSURE_ADAPT_MIN', 'EXPOSURE_ADAPT_MAX',
         'EXPOSURE_ADAPT_SPEED']
# +0x2f4..+0x308; copied to G+0x17c..+0x190 by 0x1b8e60 for the bloom bright pass.
BLOOM = ['BLOOM_SCALE', 'BLOOM_SCALE_SKY', 'BLOOM_THRESHOLD', 'BLOOM_THRESHOLD_SKY', 'BLOOM_TOE', 'BLOOM_TOE_SKY']
# The sun of each weather: LIGHT_DATA records (base = CID offset - 0x10) whose
# object id (+0x18) is the weather entry's id; +0xa0 HSV colour (LIGHT +0x310),
# +0xd8 the scale 0x1b8e60 copies to G[0xa4] (sun colour in the lighting cb).
WEATHER_IDS = {0x50ba775c1116e1ea: 'dismal', 0xaf84cc946e3c9dd3: 'hdr_night', 0x3d2ebf7fa059d3c8: 'sunset_candy',
               0xdad8248f423dff22: 'prototype', 0xd63d738a49531a96: 'blustery', 0x4909139d75b53a42: 'early_morning',
               0x9b76bbaa7495ae15: 'hazy_sunset'}


def suns(eboot: str, pack: str) -> dict:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import struct
    import xpps_classes as xc
    import xpps_pack as xp
    exe, pk = xc.Executable(eboot), xp.load(pack)
    names = xc.class_registry(exe)
    out = {}
    for off, cid in xc.pack_objects(pk).items():
        if names.get(cid) != 'LIGHT_DATA':
            continue
        base = off - 0x10
        weather = WEATHER_IDS.get(pk.u64(base + 0x18))
        if weather:
            out[weather] = (struct.unpack_from('<3f', pk.data, base + 0xa0), struct.unpack_from('<f', pk.data, base + 0xd8)[0],
                            struct.unpack_from('<f', pk.data, base + 0xd0)[0])  # +0xd0 intensity (stops, LIGHT +0x320)
    return out


ORDER = {69: ['dismal', 'hdr_night', 'sunset_candy', 'prototype', 'blustery', 'early_morning'],
         156: ['hazy_sunset']}


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 1
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'xpps_script.py')
    out = subprocess.run([sys.executable, script, argv[1], argv[2], ','.join(PROPS + BLOOM)],
                         capture_output=True, text=True).stdout
    blocks, section = {}, None
    for line in out.splitlines():
        if line.startswith('== section'):
            section = int(line.split()[2].rstrip(':'))
            continue
        parts = line.split()
        if section not in ORDER or len(parts) < 5 or parts[2] not in PROPS + BLOOM:
            continue
        rows = blocks.setdefault(section, [])
        if not rows or parts[2] in rows[-1]:  # a property repeats: the next weather's block
            rows.append({})
        rows[-1][parts[2]] = parts[-1]
    sun = suns(argv[1], argv[2])
    folder = os.path.join(os.environ['LOCALAPPDATA'], 'InfamousNative', 'weather')
    for section, names in ORDER.items():
        for name, values in zip(names, blocks.get(section, [])):
            path = os.path.join(folder, name + '.txt')
            lines = open(path).read().splitlines() if os.path.exists(path) else []
            lines = [l for l in lines if not l.startswith(('exposure ', 'bloom ', 'sun_hsv ', 'sun_scale '))]
            hsv, scale, stops = sun.get(name, ((0.0, 0.0, 1.0), 0.0, 0.0))  # no sun: no direct light
            # sun_color holds the intensity 2^(I - 10) (white): the weather script's
            # HDR_BRIGHTNESS where one is set, else the record's own I. Placeholder 2^-10 = unset.
            lines = [f'sun_color {2.0 ** (stops - 10):g} {2.0 ** (stops - 10):g} {2.0 ** (stops - 10):g}'
                     if l.startswith('sun_color ') and abs(float(l.split()[1]) - 2.0 ** -10) < 1e-6 else l for l in lines]
            lines.append('sun_hsv ' + ' '.join(f'{v:g}' for v in hsv))
            lines.append(f'sun_scale {scale:g}')
            lines.append('exposure ' + ' '.join(values.get(p, '0') for p in PROPS))
            lines.append('bloom ' + ' '.join(values.get(p, '0') for p in BLOOM))
            with open(path, 'w') as f:
                f.write('\n'.join(lines) + '\n')
            print(name, lines[-1])
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
