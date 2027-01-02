#!/usr/bin/env python3
"""The Classic HID input/output plugins: manifest rules and code-space checks.

Checks:
- classic-hid-input-v1 (remote_definition): data-only remote input plugins (e.g. ps3-bd-remote).
- bluetooth-bd-v1 (output_definition): legacy data-only PS3 output plugin (ps3).
- classic-hid-device-v1 (output_definition): generic Classic BT HID device plugins, both data-only
  (key_reports) and process-backed (entrypoint + keys), matching harmony-ng classic_hid_defs.h.
- One code space: every ps3-bd input code has a command in every ps3-bd output plugin.

Run from run_host_tests.sh; exits non-zero with the reasons."""
import glob
import json
import os
import re
import sys

root = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
inputs, outputs, classic_devs, errors = {}, {}, 0, []
MAX_BUTTONS, MAX_NAME = 64, 23
MAX_DESCRIPTOR, MAX_REPORT, MAX_KEYS, MAX_KEY_NAME = 1024, 64, 64, 24


def check_data_only(pid, m, refused):
    if m.get('platform') != 'any':
        errors.append(f'{pid}: a data-only plugin needs "platform": "any"')
    for field in refused:
        if field in m:
            errors.append(f'{pid}: a data-only plugin has no {field}')


def check_buttons(pid, remote):
    """The codes of the buttons the Hub accepts, each problem in errors"""
    buttons, codes = remote.get('buttons') or {}, set()
    no_key = (remote.get('report') or {}).get('no_key')
    if not 0 < len(buttons) <= MAX_BUTTONS:
        errors.append(f'{pid}: {len(buttons)} buttons, the Hub takes 1 to {MAX_BUTTONS}')
    for c, name in buttons.items():
        if not re.fullmatch(r'[0-9a-f]{2}', c):
            errors.append(f'{pid}: button code {c!r} is not 2 lowercase hex digits')
            continue
        if int(c, 16) == no_key:
            errors.append(f'{pid}: button code {c!r} is the report\'s no_key')
        if not isinstance(name, str) or not re.fullmatch(r'[a-z0-9_-]{1,%d}' % MAX_NAME, name):
            errors.append(f'{pid}: button name {name!r} is not 1 to {MAX_NAME} of a-z, 0-9, _ and -')
        codes.add(int(c, 16))
    return codes


def parse_uint(val, max_val):
    if isinstance(val, bool):
        return None
    if isinstance(val, int):
        return val if 0 <= val <= max_val else None
    if isinstance(val, str) and val:
        try:
            n = int(val, 16) if val.startswith(('0x', '0X')) else int(val, 10)
        except ValueError:
            return None
        return n if 0 <= n <= max_val else None
    return None


def parse_lower_hex(val, min_bytes, max_bytes):
    if not isinstance(val, str) or not val or len(val) % 2 != 0:
        return None
    if not re.fullmatch(r'[0-9a-f]+', val):
        return None
    raw = bytes.fromhex(val)
    return raw if min_bytes <= len(raw) <= max_bytes else None


def check_classic_hid_device(pid, m, out):
    """Validate classic-hid-device-v1 against harmony-ng payload/source/classic_hid_defs.h."""
    if m.get('kind') == 'remote' or 'remote_definition' in m:
        errors.append(f'{pid}: classic-hid-device-v1 cannot set kind "remote" or remote_definition')
    if m.get('on_demand') is True:
        errors.append(f'{pid}: classic-hid-device-v1 cannot set on_demand: true')

    has_proc = 'entrypoint' in m
    if not has_proc:
        check_data_only(pid, m, ('files', 'dev_files', 'needs', 'requires_libs', 'events', 'on_demand', 'apps'))
    else:
        ep = m.get('entrypoint')
        if not isinstance(ep, str) or not ep:
            errors.append(f'{pid}: entrypoint must be a non-empty string')
        if m.get('platform') == 'any':
            errors.append(f'{pid}: process-backed classic-hid-device-v1 needs a binary platform, not "any"')

    hint = out.get('pairing_hint')
    if hint is not None and (not isinstance(hint, str) or len(hint.encode('utf-8')) > 256):
        errors.append(f'{pid}: output_definition.pairing_hint must be a string up to 256 UTF-8 bytes')

    ident = out.get('identity')
    if not isinstance(ident, dict):
        errors.append(f'{pid}: output_definition.identity must be an object')
    else:
        name = ident.get('name')
        if not isinstance(name, str) or not 1 <= len(name.strip()) <= 63 or any(ord(c) < 0x20 or ord(c) == 0x7f for c in name):
            errors.append(f'{pid}: identity.name must be 1..63 printable ASCII bytes')
        if parse_uint(ident.get('cod'), 0xFFFFFF) is None:
            errors.append(f'{pid}: identity.cod must be a 24-bit integer or hex string')
        vsrc = ident.get('vendor_id_source', 'usb')
        if vsrc not in ('usb', 'bluetooth'):
            errors.append(f'{pid}: identity.vendor_id_source must be "usb" or "bluetooth"')
        if parse_uint(ident.get('vendor_id'), 0xFFFF) is None:
            errors.append(f'{pid}: identity.vendor_id must be 0..0xffff')
        if parse_uint(ident.get('product_id'), 0xFFFF) is None:
            errors.append(f'{pid}: identity.product_id must be 0..0xffff')
        if 'version' in ident and parse_uint(ident.get('version'), 0xFFFF) is None:
            errors.append(f'{pid}: identity.version must be 0..0xffff')

    sdp = out.get('sdp')
    if not isinstance(sdp, dict):
        errors.append(f'{pid}: output_definition.sdp must be an object')
    else:
        if parse_lower_hex(sdp.get('hid_descriptor_hex'), 1, MAX_DESCRIPTOR) is None:
            errors.append(f'{pid}: sdp.hid_descriptor_hex must be lowercase hex of 1..{MAX_DESCRIPTOR} bytes')
        if 'subclass' in sdp and parse_uint(sdp.get('subclass'), 0xFF) is None:
            errors.append(f'{pid}: sdp.subclass must be 0..0xff')
        if 'country_code' in sdp and parse_uint(sdp.get('country_code'), 255) is None:
            errors.append(f'{pid}: sdp.country_code must be 0..255')
        for bfield in ('virtual_cable', 'remote_wake', 'reconnect_initiate', 'normally_connectable', 'boot_device'):
            if bfield in sdp and not isinstance(sdp[bfield], bool):
                errors.append(f'{pid}: sdp.{bfield} must be a boolean')
        for ufield in ('ssr_host_max_latency', 'ssr_host_min_timeout', 'supervision_timeout'):
            if ufield in sdp and parse_uint(sdp[ufield], 0xFFFF) is None:
                errors.append(f'{pid}: sdp.{ufield} must be 0..0xffff')

    pairing = out.get('pairing')
    if pairing is not None:
        if not isinstance(pairing, dict):
            errors.append(f'{pid}: output_definition.pairing must be an object')
        else:
            sec_ex = pairing.get('security_exempt', False)
            keep_b = pairing.get('keep_bond', False)
            if not isinstance(sec_ex, bool) or not isinstance(keep_b, bool):
                errors.append(f'{pid}: pairing.security_exempt and keep_bond must be booleans')
            elif sec_ex and keep_b:
                errors.append(f'{pid}: pairing.security_exempt and keep_bond cannot both be true')
            if 'pin' in pairing:
                pin = pairing['pin']
                if not isinstance(pin, str) or not re.fullmatch(r'[0-9]{1,16}', pin):
                    errors.append(f'{pid}: pairing.pin must be 1..16 ASCII digits')
            if 'inquiry' in pairing and pairing['inquiry'] not in ('limited', 'general'):
                errors.append(f'{pid}: pairing.inquiry must be "limited" or "general"')

    link = out.get('link')
    if link is not None:
        if not isinstance(link, dict):
            errors.append(f'{pid}: output_definition.link must be an object')
        else:
            for bfield in ('auto_reconnect', 'drop_acl_on_disconnect'):
                if bfield in link and not isinstance(link[bfield], bool):
                    errors.append(f'{pid}: link.{bfield} must be a boolean')
            if 'default_hold_ms' in link:
                hm = parse_uint(link['default_hold_ms'], 1000)
                if hm is None or hm < 10:
                    errors.append(f'{pid}: link.default_hold_ms must be 10..1000')

    max_rep = out.get('max_report_bytes', MAX_REPORT)
    if isinstance(max_rep, bool) or not isinstance(max_rep, int) or not 2 <= max_rep <= MAX_REPORT:
        errors.append(f'{pid}: max_report_bytes must be an integer in 2..{MAX_REPORT}')
        max_rep = MAX_REPORT

    idle = parse_lower_hex(out.get('idle_report'), 2, max_rep)
    if idle is None or idle[0] != 0xA1:
        errors.append(f'{pid}: idle_report must be lowercase hex (2..{max_rep} bytes) starting with a1')
    elif 'idle_mask' in out:
        if parse_lower_hex(out.get('idle_mask'), 1, len(idle)) is None:
            errors.append(f'{pid}: idle_mask must be lowercase hex of 1..{len(idle)} bytes')

    code_space = out.get('code_space')
    if code_space is not None and (not isinstance(code_space, str) or not re.fullmatch(r'[a-z0-9_-]{1,23}', code_space)):
        errors.append(f'{pid}: code_space must be 1..23 of a-z, 0-9, _ and -')

    declared_lower = set()
    if has_proc:
        if 'key_reports' in out:
            errors.append(f'{pid}: process-backed classic-hid-device-v1 cannot declare key_reports')
        keys = out.get('keys')
        if not isinstance(keys, list) or not 1 <= len(keys) <= MAX_KEYS:
            errors.append(f'{pid}: process-backed classic-hid-device-v1 needs 1..{MAX_KEYS} keys')
        else:
            for k in keys:
                if not isinstance(k, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,%d}' % MAX_KEY_NAME, k):
                    errors.append(f'{pid}: invalid key name {k!r}')
                elif k.lower() in declared_lower:
                    errors.append(f'{pid}: duplicate key name {k!r} (case-insensitive)')
                else:
                    declared_lower.add(k.lower())
    else:
        if 'keys' in out:
            errors.append(f'{pid}: data-only classic-hid-device-v1 cannot declare keys')
        kr = out.get('key_reports')
        if not isinstance(kr, dict) or not 1 <= len(kr) <= MAX_KEYS:
            errors.append(f'{pid}: data-only classic-hid-device-v1 needs 1..{MAX_KEYS} key_reports')
        else:
            for k, rhex in kr.items():
                if not re.fullmatch(r'[A-Za-z0-9_-]{1,%d}' % MAX_KEY_NAME, k):
                    errors.append(f'{pid}: invalid key_reports key {k!r}')
                elif k.lower() in declared_lower:
                    errors.append(f'{pid}: duplicate key_reports key {k!r} (case-insensitive)')
                else:
                    declared_lower.add(k.lower())
                rb = parse_lower_hex(rhex, 2, max_rep)
                if rb is None or rb[0] != 0xA1:
                    errors.append(f'{pid}: key_reports[{k!r}] must be lowercase hex (2..{max_rep} bytes) starting with a1')

    km = out.get('key_map')
    if km is not None:
        if not isinstance(km, dict):
            errors.append(f'{pid}: key_map must be an object')
        else:
            for tbl, pat in (('keyboard', r'[0-9a-f]{2}'), ('consumer', r'[0-9a-f]{4}')):
                sub = km.get(tbl)
                if sub is None:
                    continue
                if not isinstance(sub, dict) or len(sub) > MAX_KEYS:
                    errors.append(f'{pid}: key_map.{tbl} must be an object with up to {MAX_KEYS} entries')
                    continue
                for u, target in sub.items():
                    if not re.fullmatch(pat, u) or not isinstance(target, str) or target.lower() not in declared_lower:
                        errors.append(f'{pid}: key_map.{tbl}[{u!r}] -> {target!r} invalid or undeclared key')

    dd = m.get('device_definition')
    if not isinstance(dd, dict):
        errors.append(f'{pid}: device_definition is required')
        return
    if not has_proc and ('optional_commands' in dd or not dd.get('default_commands')):
        errors.append(f'{pid}: data-only classic-hid-device-v1 needs default_commands and no optional_commands')

    prefix = f'PLUGIN:{pid}:'
    seen_cmd_names = set()
    for list_name in ('default_commands', 'optional_commands'):
        arr = dd.get(list_name)
        if arr is None:
            continue
        if not isinstance(arr, list):
            errors.append(f'{pid}: device_definition.{list_name} must be a list')
            continue
        for c in arr:
            n = c.get('name', '') if isinstance(c, dict) else ''
            kc = c.get('keyCode', '') if isinstance(c, dict) else ''
            if not isinstance(n, str) or not n:
                errors.append(f'{pid}: command in {list_name} is missing name')
                continue
            if n in seen_cmd_names:
                errors.append(f'{pid}: duplicate command name {n!r}')
            seen_cmd_names.add(n)
            if not isinstance(kc, str) or not kc.lower().startswith(prefix.lower()):
                if not has_proc:
                    errors.append(f'{pid}: {n}: keyCode {kc!r} must start with {prefix}')
                continue
            key = kc[len(prefix):]
            if key.lower() not in declared_lower:
                errors.append(f'{pid}: {n}: keyCode {kc!r} references undeclared key {key!r}')

    if not has_proc and code_space == 'ps3-bd':
        codes = set()
        for k in (out.get('key_reports') or {}):
            if re.fullmatch(r'[0-9a-fA-F]{2}', k):
                codes.add(int(k, 16))
        outputs[pid] = codes


for path in sorted(glob.glob(os.path.join(root, '*', 'manifest.json'))):
    m = json.load(open(path, encoding='utf-8-sig'))
    pid = m.get('id')
    remote = m.get('remote_definition') or {}
    output = m.get('output_definition')
    if remote.get('transport') == 'classic-hid-input-v1':
        check_data_only(pid, m, ('entrypoint', 'device_definition', 'needs', 'files', 'dev_files'))
        codes = check_buttons(pid, remote)
        if remote.get('code_space') == 'ps3-bd':
            inputs[pid] = codes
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
    transport = output.get('transport')
    if transport == 'classic-hid-device-v1':
        check_classic_hid_device(pid, m, output)
        classic_devs += 1
        continue
    if transport != 'bluetooth-bd-v1':
        errors.append(f'{pid}: output transport must be bluetooth-bd-v1 or classic-hid-device-v1')
        continue
    check_data_only(pid, m, ('entrypoint', 'files', 'dev_files', 'needs', 'requires_libs', 'remote_definition'))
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
print(f'[+] Classic HID plugins: {len(inputs)} input, {len(outputs)} BD output, {classic_devs} classic-hid-device-v1')
