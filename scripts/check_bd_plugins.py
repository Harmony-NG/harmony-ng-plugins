#!/usr/bin/env python3
"""The BD Remote plugins: data only, and one code space.

An input plugin (remote_definition, "code_space": "ps3-bd") names the key codes a BD remote sends; an
output plugin (output_definition) is a device whose commands are those codes ("PS3:<hex>"), sent
by the Hub as Sony's BD Remote Control. A BD remote passed through to a PS3 device (harmony-ng
docs/API.md 6.2c) sends each key's own code, so every input code needs a command in every output
plugin. Run from run_host_tests.sh; exits non-zero with the reasons."""
import glob
import json
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
inputs, outputs, errors = {}, {}, []
for path in sorted(glob.glob(os.path.join(root, '*', 'manifest.json'))):
    m = json.load(open(path, encoding='utf-8-sig'))
    pid = m.get('id')
    remote = m.get('remote_definition') or {}
    output = m.get('output_definition')
    if remote.get('transport') == 'classic-hid-input-v1' and remote.get('code_space') == 'ps3-bd':
        inputs[pid] = {int(c, 16) for c in remote.get('buttons', {})}
        layout = (remote.get('mapper') or {}).get('layout')
        if layout is not None:
            # the apps draw the button-mapping screen from these: one position per button
            names, spots = set(remote.get('buttons', {}).values()), layout.get('hotspots') or {}
            w, h = layout.get('width'), layout.get('height')
            if not (isinstance(w, int) and isinstance(h, int) and w > 0 and h > 0):
                errors.append(f'{pid}: mapper.layout needs positive integer width and height')
            elif any(not (isinstance(p, list) and len(p) == 2 and 0 <= p[0] < w and 0 <= p[1] < h) for p in spots.values()):
                errors.append(f'{pid}: a mapper.layout hotspot is not [x, y] inside the image')
            if names != set(spots):
                errors.append(f'{pid}: mapper.layout hotspots differ from buttons: '
                              f'missing {sorted(names - set(spots))}, extra {sorted(set(spots) - names)}')
    if output is None:
        continue
    if output.get('transport') != 'bluetooth-bd-v1':
        errors.append(f'{pid}: output transport must be bluetooth-bd-v1')
    if m.get('platform') != 'any' or m.get('entrypoint') or m.get('files') or m.get('needs'):
        errors.append(f'{pid}: an output plugin is data only ("platform": "any", no entrypoint, files or needs)')
    codes, names = set(), set()
    for c in (m.get('device_definition') or {}).get('default_commands', []):
        k, n = c.get('keyCode', ''), c.get('name', '')
        if not re.fullmatch(r'PS3:[0-9A-Fa-f]{2}', k):
            errors.append(f'{pid}: {n}: keyCode {k!r} is not PS3:<2 hex digits>')
            continue
        code = int(k[4:], 16)
        if code in codes or n in names:
            errors.append(f'{pid}: {n} ({k}) repeats a code or a name')
        codes.add(code)
        names.add(n)
    outputs[pid] = codes
for out, codes in outputs.items():
    for inp, keys in inputs.items():
        missing = sorted(keys - codes)
        if missing:
            errors.append(f'{out}: no command for the {inp} codes ' + ', '.join('%02X' % c for c in missing))
for e in errors:
    print('[!]', e)
if errors:
    sys.exit(1)
print(f'[+] BD Remote plugins: {len(inputs)} input, {len(outputs)} output, one code space')
