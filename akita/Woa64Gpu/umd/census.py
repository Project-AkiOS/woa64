#!/usr/bin/env python3
# census.py: reads the UM* traces of a monitor log (Woa64Display, our user-mode driver's census) and prints each
# process's DDI calls by name. Names come from the Windows SDK's d3d10umddi.h / dxgiddi.h (the 16299 kit the build
# uses), read here; nothing is copied out of them.
#   python3 census.py LOG            the census in LOG
#   python3 census.py --check        the header's tables have the sizes the DLL assumes (174/168/170/164 entries, 18)
# SPDX-License-Identifier: BSD-2-Clause-Patent
import re
import sys

KITS = '/mnt/c/Program Files (x86)/Windows Kits/10/Include/10.0.16299.0/um/'
HEADER_VERSION = 12                     # D3D11DDI_MINOR_HEADER_VERSION of the 16299 headers
TABLES = {0x000B0010: ('D3DWDDM1_3DDI_DEVICEFUNCS', 164), 0x000B0020: ('D3DWDDM2_0DDI_DEVICEFUNCS', 168),
          0x000B0022: ('D3DWDDM2_1DDI_DEVICEFUNCS', 170), 0x000B0023: ('D3DWDDM2_2DDI_DEVICEFUNCS', 174)}
ADAPTER = ['CalcPrivateDeviceSize', 'CreateDevice', 'CloseAdapter', 'GetSupportedVersions', 'GetCaps', 'OpenAdapter10_2']


def members(path, name):
    """member names of every definition of struct NAME in PATH whose #if conditions hold, in order"""
    found, lines = [], open(path, encoding='latin-1').read().split('\n')
    i = 0
    while i < len(lines):
        if re.match(r'\s*typedef struct %s\b' % name, lines[i]):
            names, stack, i = [], [], i + 1
            while not re.match(r'\s*}\s*%s\s*;' % name, lines[i]):
                l = lines[i].strip()
                m = re.match(r'#\s*if(n?def)?\s*(.*)', l)
                if m:
                    cond = m.group(2)
                    v = re.match(r'D3D11DDI_MINOR_HEADER_VERSION\s*>=\s*(\d+)', cond)
                    ok = (int(v.group(1)) <= HEADER_VERSION) if v else (m.group(1) != 'def' or 'PSGP' not in cond)
                    stack.append(ok)
                elif l.startswith('#else'):
                    stack[-1] = not stack[-1]
                elif l.startswith('#endif'):
                    stack.pop()
                elif all(stack):
                    p = re.search(r'\*?\s*(pfn\w+)\s*\)?\s*[;(]', l)
                    if p and not l.startswith('//'):
                        names.append(p.group(1)[3:])
                i += 1
            found.append(names)
        i += 1
    return found


def device_names(interface):
    if interface not in TABLES:
        return None
    name, n = TABLES[interface]
    for cand in members(KITS + 'd3d10umddi.h', name):
        if len(cand) == n:
            return cand
    return None


def dxgi_names():
    c = [x for x in members(KITS + 'dxgiddi.h', 'DXGI1_3_DDI_BASE_FUNCTIONS') if len(x) == 18]
    return c[0] if c else None


def slot_name(slot, dev, dxgi):
    if slot < 0x100:
        return dev[slot] if dev and slot < len(dev) else 'device+%d' % slot
    if slot < 0x180:
        return 'DXGI.' + (dxgi[slot - 0x100] if dxgi and slot - 0x100 < len(dxgi) else str(slot - 0x100))
    return 'Adapter.' + (ADAPTER[slot - 0x180] if slot - 0x180 < len(ADAPTER) else str(slot - 0x180))


def check():
    bad = 0
    for iface, (name, n) in sorted(TABLES.items()):
        got = device_names(iface)
        print('%-28s %s' % (name, 'ok, %d entries, DestroyDevice at %d' % (n, got.index('DestroyDevice'))
                                  if got else 'NOT FOUND with %d entries' % n))
        bad += got is None or got.index('DestroyDevice') != 99
    d = dxgi_names()
    print('DXGI1_3_DDI_BASE_FUNCTIONS   %s' % ('ok, 18 entries' if d else 'NOT FOUND'))
    return 1 if bad or not d else 0


def name8(v):
    return v.to_bytes(8, 'little').rstrip(b'\0').decode('latin-1')


def parse(log):
    procs, cur, order, counted = {}, None, [], []
    for line in open(log, encoding='latin-1'):
        m = re.search(r'trace (UM\w\w): ([0-9a-f]+) ([0-9a-f]+)', line)
        if not m:
            continue
        tag, a, b = m.group(1), int(m.group(2), 16), int(m.group(3), 16)
        if tag in ('UMP0', 'UMT0', 'UMDH'):
            n = name8(a)
            if n not in procs:
                procs[n] = {'entries': [], 'seq': [], 'caps': [], 'versions': []}
                order.append(n)
            cur = procs[n]
            cur[{'UMP0': 'total', 'UMT0': 'final', 'UMDH': 'hello'}[tag]] = b
            if tag == 'UMP0':
                counted.append(n)       # the details (UMOP..) come later in this same order
            continue
        if cur is None:
            continue
        if tag == 'UMP1':
            cur['iface'], cur['flags'] = a, b
        elif tag == 'UMP2':
            cur['sends'], cur['tables'] = a, b
        elif tag == 'UMSC':
            cur['entries'] += [e for e in (a >> 32, a & 0xFFFFFFFF, b >> 32, b & 0xFFFFFFFF) if e]
    return procs, order, counted


def detail_blocks(log):
    """UMOP starts a process's details; they come in the same process order as the counts"""
    blocks, cur = [], None
    for line in open(log, encoding='latin-1'):
        m = re.search(r'trace (UM\w\w): ([0-9a-f]+) ([0-9a-f]+)', line)
        if not m:
            continue
        tag, a, b = m.group(1), int(m.group(2), 16), int(m.group(3), 16)
        if tag == 'UMOP':
            cur = {'open': a, 'dev': b, 'versions': [], 'caps': [], 'seq': []}
            blocks.append(cur)
        elif cur is not None and tag == 'UMVR':
            cur['versions'] += [v for v in (a, b) if v]
        elif cur is not None and tag == 'UMCP':
            cur['caps'] += [c for c in (a, b) if c]
        elif cur is not None and tag == 'UMSQ':
            cur['seq'] += [(w >> s) & 0xFFFF for w in (a, b) for s in (48, 32, 16, 0)]
    return blocks


def report(log):
    procs, order, counted = parse(log)
    if not order:
        print('no census in %s (no UMDH/UMP0 trace)' % log)
        return 1
    dxgi = dxgi_names()
    details = detail_blocks(log)
    for i, n in enumerate(order):
        p = procs[n]
        iface = p.get('iface', p.get('hello', 0)) >> 32
        dev = device_names(iface)
        print('%s: interface %x version %x, %d calls (final %s), flags %x' %
              (n, iface, p.get('iface', p.get('hello', 0)) & 0xFFFFFFFF, p.get('total', 0), p.get('final', '-'),
               p.get('flags', 0) & 0xFFFF))
        for e in sorted(p['entries'], key=lambda e: -(e & 0x3FFFFF)):
            print('  %8d  %03x  %s' % (e & 0x3FFFFF, e >> 22, slot_name(e >> 22, dev, dxgi)))
        if n in counted and counted.index(n) < len(details):
            d = details[counted.index(n)]
            print('  OpenAdapter %x/%x, CreateDevice flags %x hr %x' % (d['open'] >> 32, d['open'] & 0xFFFFFFFF,
                                                                        d['dev'] >> 32, d['dev'] & 0xFFFFFFFF))
            print('  versions offered: %s' % ' '.join('%x' % v for v in d['versions']))
            for c in d['caps']:
                print('  GetCaps %02x size %d %s value %x' % (c >> 56, (c >> 32) & 0xFFFF,
                                                               'ok' if (c >> 48) & 0xFF else 'failed', c & 0xFFFFFFFF))
            seq = d['seq']
            while seq and seq[-1] == 0:     # the last trace's padding (a real slot 0 at the end is lost: rare)
                seq = seq[:-1]
            print('  first calls: %s' % ', '.join(slot_name(s, dev, dxgi) for s in seq))
    return 0


if __name__ == '__main__':
    if len(sys.argv) == 2 and sys.argv[1] == '--check':
        sys.exit(check())
    if len(sys.argv) != 2:
        sys.exit('usage: census.py LOG | --check')
    sys.exit(report(sys.argv[1]))
