#!/usr/bin/env python3
# census.py: reads the UM* traces of a monitor log (Woa64Display, our user-mode driver's census) and prints each
# process's DDI calls by name; decodes the file the miniport writes (census and stage-2 report of every process).
# Names come from the Windows SDK's d3d10umddi.h / dxgiddi.h / dxgiformat.h (the 16299 kit the build uses), read
# here; nothing is copied out of them.
#   python3 census.py LOG            the census in LOG (and the UMRS/UMFW stage-2 summary traces)
#   python3 census.py --file BIN     Woa64Umd-<n>.bin (from the Data partition): each process's census and report
#   python3 census.py --report BIN   a bare report (the host test's)
#   python3 census.py --check        the header's tables have the sizes the DLL assumes (174/168/170/164 entries, 18)
# SPDX-License-Identifier: BSD-2-Clause-Patent
import re
import struct
import sys
import zlib

KITS = '/mnt/c/Program Files (x86)/Windows Kits/10/Include/10.0.16299.0/um/'
HEADER_VERSION = 12                     # D3D11DDI_MINOR_HEADER_VERSION of the 16299 headers
TABLES = {0x000B0010: ('D3DWDDM1_3DDI_DEVICEFUNCS', 164), 0x000B0020: ('D3DWDDM2_0DDI_DEVICEFUNCS', 168),
          0x000B0022: ('D3DWDDM2_1DDI_DEVICEFUNCS', 170), 0x000B0023: ('D3DWDDM2_2DDI_DEVICEFUNCS', 174),
          0x000B002D: ('D3DWDDM2_6DDI_DEVICEFUNCS', 0)}     # Windows 11; count 0: the longest definition
KITS_W11 = KITS.replace('10.0.16299.0', '10.0.26100.0')
HEADER_VERSION_W11 = 25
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
    global HEADER_VERSION
    name, n = TABLES[interface]
    if n == 0:
        old, HEADER_VERSION = HEADER_VERSION, HEADER_VERSION_W11
        try:
            cands = members(KITS_W11 + 'd3d10umddi.h', name)
        except OSError:
            cands = []
        HEADER_VERSION = old
        return max(cands, key=len) if cands else None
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


stage2 = []


def parse(log):
    procs, cur, order, counted = {}, None, [], []
    for line in open(log, encoding='latin-1'):
        m = re.search(r'trace (UM\w\w): ([0-9a-f]+) ([0-9a-f]+)', line)
        if not m:
            continue
        tag, a, b = m.group(1), int(m.group(2), 16), int(m.group(3), 16)
        if tag in ('UMRS', 'UMRC', 'UMFW'):
            stage2.append((tag, a, b))
            continue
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
    for tag, a, b in stage2:
        if tag == 'UMRS':       # name8, then draws << 32 | shaders ok << 16 | shaders distinct
            print('report %s: %d draws, shaders %d of %d compiled' % (name8(a), b >> 32, (b >> 16) & 0xFFFF,
                                                                     b & 0xFFFF))
        elif tag == 'UMRC':     # failed<<48 | pending<<32 | slowest ms<<16 | exceptions<<8 | flags, reports<<32 | ms
            print('  compile: %d failed, %d pending, slowest %d ms, %d ms in all; %d reports, observer exceptions %d, '
                  'report flags %x' % (a >> 48, (a >> 32) & 0xFFFF, (a >> 16) & 0xFFFF, b & 0xFFFFFFFF, b >> 32,
                                       (a >> 8) & 0xFF, a & 0xFF))
        else:                   # UMFW: where<<40 | dump<<32 | NTSTATUS, bytes<<32 | processes
            print('file %sWoa64Umd-%d.bin: status %08x, %d bytes, %d processes' %
                  ('C:\\Data\\' if (a >> 40) == 0 else 'C:\\Windows\\', (a >> 32) & 0xFF, a & 0xFFFFFFFF,
                   b >> 32, b & 0xFFFFFFFF))
    return 0


# ----------------------------------------------------------------------------------------------------------------
# stage 2: the report (w64umd_report.h) and the miniport's file (w64umd_esc.h)

def enum_values(path, prefix):
    """{value: name without prefix} of the enumerators / #defines PREFIX* = n in PATH"""
    out = {}
    for m in re.finditer(r'\b%s(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)' % prefix, open(path, encoding='latin-1').read()):
        out.setdefault(int(m.group(2), 0), m.group(1))
    return out


_names = {}


def names(kind):
    if kind not in _names:
        shared = KITS.replace('/um/', '/shared/')
        src = {'format': (shared + 'dxgiformat.h', 'DXGI_FORMAT_'),
               'topology': (KITS + 'd3d10umddi.h', 'D3D10_DDI_PRIMITIVE_TOPOLOGY_'),
               'blend': (KITS + 'd3d10umddi.h', 'D3D10_DDI_BLEND_'),
               'blendop': (KITS + 'd3d10umddi.h', 'D3D10_DDI_BLEND_OP_'),
               'cmp': (KITS + 'd3d10umddi.h', 'D3D10_DDI_COMPARISON_'),
               'stencilop': (KITS + 'd3d10umddi.h', 'D3D10_DDI_STENCIL_OP_'),
               'fill': (KITS + 'd3d10umddi.h', 'D3D10_DDI_FILL_'),
               'cull': (KITS + 'd3d10umddi.h', 'D3D10_DDI_CULL_'),
               'filter': (KITS + 'd3d10umddi.h', 'D3D10_DDI_FILTER_'),
               'address': (KITS + 'd3d10umddi.h', 'D3D10_DDI_TEXTURE_ADDRESS_'),
               'restype': (KITS + 'd3d10umddi.h', 'D3D10DDIRESOURCE_'),
               'usage': (KITS + 'd3d10umddi.h', 'D3D10_DDI_USAGE_')}[kind]
        try:
            _names[kind] = enum_values(*src)
        except OSError:
            _names[kind] = {}
    return _names[kind]


def nm(kind, v):
    n = names(kind).get(v)
    return n if n is not None else str(v)


SECTIONS = {  # type: (name, record format, fields)
    1: ('summary', '<23I16s5I', 'Config Devices ObjectsLive ObjectsPeak ObjectsCreated ObjectsUntracked ClassOverflow '
        'UnknownHandles Draws DrawsIndexed Frames FramesWithDraws ShadersCreated ShadersDistinct CompiledOk '
        'CompileFailed CompilePending CompileSkipped CompileThreads CompileUsTotal CompileUsMax ObserverExceptions '
        'ExceptionCode MaxBound r0 r1 r2 r3 r4'),
    2: ('resources', '<4BHH3I2I2HB3x', 'Dim Usage Samples Flags Format Pad Bind Misc Map Count Live MaxW MaxH MipsMax'),
    3: ('views', '<BBHHBB2I', 'Kind Dim Format ResFormat ResDim Flags Count Live'),
    4: ('blend', '<4B10B2x2I', 'AlphaToCoverage Independent OthersDiffer Pad Enable LogicEnable Src Dst Op SrcA DstA '
        'OpA Logic Mask Count Uses'),
    5: ('depth', '<16B2I', 'DepthEnable WriteMask Func StencilEnable FrontEnable BackEnable ReadMask StencilWriteMask '
        'FFail FDepthFail FPass FFunc BFail BDepthFail BPass BFunc Count Uses'),
    6: ('raster', '<8Bi2f2I', 'Fill Cull FrontCCW DepthClip Scissor Multisample AALine ForcedSamples DepthBias '
        'BiasClamp SlopeBias Count Uses'),
    7: ('samplers', '<I4BI3f4f2I', 'Filter U V W Compare MaxAnisotropy MipBias MinLod MaxLod B0 B1 B2 B3 Count Uses'),
    8: ('layouts', '<B3x2I128s', 'Elements Count Uses E'),
    9: ('shaders', '<Q4B7IHBxIIII4x', 'Hash Stage Status Inputs Outputs Version Tokens Created Binds Draws CompileUs '
        'OutBytes DxbcInstructions WorkRegs Instructions TlsBytes Detail QueueUs'),
    10: ('topology', '<HxxI', 'Key Count'),
    11: ('pipelines', '<HH6BHHBxI', 'Vs Ps Layout Blend Depth Raster Topology Rtvs Rt0Format DsvFormat Rt0Samples Draws'),
    12: ('targets', '<HBBIHH', 'Format Samples Kind Draws MaxW MaxH'),
    13: ('check_format', '<HxxI', 'Key Count'),
    14: ('check_ms', '<HHII', 'Format FlagsSeen Count SampleCounts'),
    15: ('callers', '<HBxI48s', 'Slot Depth Count F'),
    16: ('modules', '<QII32s', 'Base Size Pad Name'),
    17: ('frame', '<8I', 'Number Events Draws Flags Objects r0 r1 r2'),
    18: ('events', '<4B4I6I2I2IHBxIIHBBII4B2I2I4f4i3I', 'Kind Topology Rtvs Viewports A B C D Vs Ps Layout Blend Depth '
         'Raster Rtv0 Dsv Vb0 Vb0Offset Vb0Stride Vbs Ib IbOffset IbFormat VsCbs PsCbs VsCb0 PsCb0 PsSrvs PsSmps '
         'VsSrvs VsSmps PsSrv0 PsSrv1 PsSmp0 PsSmp1 VpX VpY VpW VpH ScL ScT ScR ScB BlendMask StencilRef StateHash'),
    19: ('objects', '<IBBHHHII', 'Id Kind Dim Format W H Info Extra'),
    20: ('errors', '<HH60s', 'Key Pad Text'),
}
RECORD_SIZES = {1: 0x80, 2: 0x24, 3: 0x10, 4: 0x18, 5: 0x18, 6: 0x1C, 7: 0x30, 8: 0x8C, 9: 0x40, 10: 8, 11: 0x14,
                12: 0x0C, 13: 8, 14: 0x0C, 15: 0x38, 16: 0x30, 17: 0x20, 18: 0x94, 19: 0x14, 20: 0x40}
STATUS = ['ok', 'format', 'unsupported', 'internal', 'FATAL', 'EXCEPTION', 'stage', 'disabled', 'no-memory', 'init',
          'pending', 'dropped']
STAGE = ['ps', 'vs', 'gs', 'hs', 'ds', 'cs']
OBJKIND = ['-', 'res', 'srv', 'rtv', 'dsv', 'uav', 'layout', 'blend', 'depth', 'raster', 'sampler', 'shader']
EVKIND = ['-', 'DrawIndexed', 'Draw', 'DrawIndexedInstanced', 'DrawInstanced', 'ClearRTV', 'ClearDSV', 'Copy',
          'CopyRegion', 'Update', 'MapDiscard', 'Discard']
BOUND = ['VB', 'VS-CB', 'PS-CB', 'VS-SRV', 'PS-SRV', 'VS-SMP', 'PS-SMP', 'RTV', 'viewports', 'scissors']


def parse_report(data):
    """{section name: [dict, ...]} and the header; raises ValueError on a malformed report"""
    if len(data) < 0x20:
        raise ValueError('report too short')
    magic, version, size, build, flags, sections, tick = struct.unpack_from('<6IQ', data)
    if magic != 0x52343657 or version != 1 or size > len(data):
        raise ValueError('not a version 1 report (magic %x version %d size %d of %d)' % (magic, version, size,
                                                                                        len(data)))
    hdr = {'Build': build, 'Flags': flags, 'TickMs': tick, 'Size': size}
    out, at = {}, 0x20
    for _ in range(sections):
        t, count, nbytes = struct.unpack_from('<HHI', data, at)
        at += 8
        if t not in SECTIONS or count * RECORD_SIZES[t] != nbytes or at + nbytes > size:
            raise ValueError('section %d: %d records in %d bytes' % (t, count, nbytes))
        name, fmt, fields = SECTIONS[t]
        fmt = fmt.replace(' ', '')
        assert struct.calcsize(fmt) == RECORD_SIZES[t], (name, struct.calcsize(fmt))
        recs = []
        for i in range(count):
            recs.append(dict(zip(fields.split(), struct.unpack_from(fmt, data, at + i * RECORD_SIZES[t]))))
        out[name] = recs
        at += nbytes
    return hdr, out


def cstr(b):
    return b.split(b'\0', 1)[0].decode('latin-1')


def bind_flags(v):
    bits = ['VB', 'IB', 'CB', 'SRV', 'SO', 'RT', 'DS', 'UAV', 'DECODER', 'VIDEO_ENC', 'CAPTURE']
    return '|'.join(b for i, b in enumerate(bits) if v & (1 << i)) or '0'


def print_report(hdr, r, indent='  '):
    p = lambda *a: print(indent + (a[0] % a[1:] if len(a) > 1 else a[0]))
    s = r.get('summary', [{}])[0]
    p('report: build %d, %d bytes, flags %x%s, at %d ms', hdr['Build'], hdr['Size'], hdr['Flags'],
      ' (CUT)' if hdr['Flags'] & 1 else '', hdr['TickMs'])
    if s:
        p('config %x, devices %d; objects live %d peak %d created %d untracked %d; class overflow %d, unknown '
          'handles %d', s['Config'], s['Devices'], s['ObjectsLive'], s['ObjectsPeak'], s['ObjectsCreated'],
          s['ObjectsUntracked'], s['ClassOverflow'], s['UnknownHandles'])
        p('draws %d (indexed %d), presents %d (%d after draws)', s['Draws'], s['DrawsIndexed'], s['Frames'],
          s['FramesWithDraws'])
        p('shaders: %d created, %d distinct; compiled ok %d, failed %d, pending %d, skipped %d; %d compile '
          'thread(s), %.1f ms in all, slowest %.1f ms', s['ShadersCreated'], s['ShadersDistinct'], s['CompiledOk'],
          s['CompileFailed'], s['CompilePending'], s['CompileSkipped'], s['CompileThreads'],
          s['CompileUsTotal'] / 1000, s['CompileUsMax'] / 1000)
        if s['ObserverExceptions']:
            p('OBSERVERS OFF after %d exception(s), first %08x', s['ObserverExceptions'], s['ExceptionCode'])
        p('most bound at a draw: %s', ', '.join('%s %d' % (BOUND[i], v) for i, v in enumerate(s['MaxBound'][:10])))
    for x in r.get('resources', []):
        dim = 'opened' if x['Dim'] == 0xFF else nm('restype', x['Dim'])
        p('resource %-9s %-26s usage %-8s bind %-14s misc %x map %x samples %d flags %x: %d created, %d live, '
          'up to %dx%d, mips %d', dim, nm('format', x['Format']), nm('usage', x['Usage']), bind_flags(x['Bind']),
          x['Misc'], x['Map'], x['Samples'], x['Flags'], x['Count'], x['Live'], x['MaxW'], x['MaxH'], x['MipsMax'])
    for x in r.get('views', []):
        p('view %-4s dim %d %-26s of %-26s (res dim %d) flags %x: %d created, %d live',
          ['-', 'SRV', 'RTV', 'DSV', 'UAV'][min(x['Kind'], 4)], x['Dim'], nm('format', x['Format']),
          nm('format', x['ResFormat']), x['ResDim'], x['Flags'], x['Count'], x['Live'])
    for i, x in enumerate(r.get('blend', [])):
        p('blend %d: %s src %s dst %s op %s | alpha src %s dst %s op %s, mask %x, a2c %d, independent %d/%d: %d '
          'created, %d draws', i + 1, 'ON ' if x['Enable'] else 'off', nm('blend', x['Src']), nm('blend', x['Dst']),
          nm('blendop', x['Op']), nm('blend', x['SrcA']), nm('blend', x['DstA']), nm('blendop', x['OpA']),
          x['Mask'], x['AlphaToCoverage'], x['Independent'], x['OthersDiffer'], x['Count'], x['Uses'])
    for i, x in enumerate(r.get('depth', [])):
        p('depth %d: depth %s write %d func %s, stencil %d (front %d/%d/%d %s): %d created, %d draws', i + 1,
          'on' if x['DepthEnable'] else 'off', x['WriteMask'], nm('cmp', x['Func']), x['StencilEnable'], x['FFail'],
          x['FDepthFail'], x['FPass'], nm('cmp', x['FFunc']), x['Count'], x['Uses'])
    for i, x in enumerate(r.get('raster', [])):
        p('raster %d: fill %s cull %s ccw %d clip %d scissor %d ms %d aaline %d forced %d bias %d/%g/%g: %d '
          'created, %d draws', i + 1, nm('fill', x['Fill']), nm('cull', x['Cull']), x['FrontCCW'], x['DepthClip'],
          x['Scissor'], x['Multisample'], x['AALine'], x['ForcedSamples'], x['DepthBias'], x['BiasClamp'],
          x['SlopeBias'], x['Count'], x['Uses'])
    for i, x in enumerate(r.get('samplers', [])):
        p('sampler %d: filter %s address %s/%s/%s cmp %s aniso %d lod %g..%g bias %g border %g,%g,%g,%g: %d '
          'created, %d draws', i + 1, nm('filter', x['Filter']), nm('address', x['U']), nm('address', x['V']),
          nm('address', x['W']), nm('cmp', x['Compare']), x['MaxAnisotropy'], x['MinLod'], x['MaxLod'],
          x['MipBias'], x['B0'], x['B1'], x['B2'], x['B3'], x['Count'], x['Uses'])
    for i, x in enumerate(r.get('layouts', [])):
        el = [struct.unpack_from('<4BHH', x['E'], k * 8) for k in range(min(x['Elements'], 16))]
        p('layout %d: %d created, %d draws: %s', i + 1, x['Count'], x['Uses'], '; '.join(
            'v%d slot %d %s +%d%s' % (e[0], e[1], nm('format', e[4]), e[5], ' inst/%d' % e[3] if e[2] else '')
            for e in el))
    for i, x in enumerate(r.get('shaders', [])):
        st = STATUS[x['Status']] if x['Status'] < len(STATUS) else str(x['Status'])
        p('shader %d %016x %s_%d_%d %d tokens, sig %d/%d: created %d bound %d draws %d | %s%s', i + 1, x['Hash'],
          STAGE[x['Stage']] if x['Stage'] < 6 else '?', (x['Version'] >> 4) & 0xF, x['Version'] & 0xF, x['Tokens'],
          x['Inputs'], x['Outputs'], x['Created'], x['Binds'], x['Draws'], st,
          ' %.2f ms (queued %.1f ms), %d -> %d instr, %d bytes, %d regs, tls %d' %
          (x['CompileUs'] / 1000, x['QueueUs'] / 1000, x['DxbcInstructions'], x['Instructions'], x['OutBytes'],
           x['WorkRegs'], x['TlsBytes']) if x['Status'] == 0 else ' detail %x' % x['Detail'])
    for x in r.get('errors', []):
        p('  shader %d: %s', x['Key'] + 1, cstr(x['Text']))
    if r.get('topology'):
        p('topologies: %s', ', '.join('%s %d' % (nm('topology', x['Key']), x['Count']) for x in r['topology']))
    for i, x in enumerate(r.get('pipelines', [])):
        p('pipeline %d: vs %d ps %d layout %d blend %d depth %d raster %d %s, %d RT %s x%d, DS %s: %d draws', i + 1,
          x['Vs'], x['Ps'], x['Layout'], x['Blend'], x['Depth'], x['Raster'], nm('topology', x['Topology']),
          x['Rtvs'], nm('format', x['Rt0Format']), x['Rt0Samples'], nm('format', x['DsvFormat']), x['Draws'])
    for x in r.get('targets', []):
        p('target %s %s x%d: %d draws, up to %dx%d', 'RTV' if x['Kind'] == 0 else 'DSV', nm('format', x['Format']),
          x['Samples'], x['Draws'], x['MaxW'], x['MaxH'])
    if r.get('check_format'):
        p('CheckFormatSupport: %s', ', '.join('%s %d' % (nm('format', x['Key']), x['Count'])
                                                for x in sorted(r['check_format'], key=lambda x: -x['Count'])))
    for x in sorted(r.get('check_ms', []), key=lambda x: -x['Count']):
        p('CheckMultisampleQualityLevels %-26s %5d calls, sample counts %s, flags %x', nm('format', x['Format']),
          x['Count'], ','.join(str(b + 1) for b in range(31) if x['SampleCounts'] >> b & 1) +
          (',>31' if x['SampleCounts'] >> 31 else ''), x['FlagsSeen'])
    mods = r.get('modules', [])
    dev = device_names(0x000B0023)
    for x in sorted(r.get('callers', []), key=lambda x: -x['Count']):
        frames = []
        for k in range(x['Depth']):
            m, _, rva = struct.unpack_from('<HHI', x['F'], k * 8)
            frames.append('%s+%x' % (cstr(mods[m - 1]['Name']), rva) if 0 < m <= len(mods) else '?%x' % rva)
        p('%-30s %6d from %s', slot_name(x['Slot'], dev, None), x['Count'], ' < '.join(frames))
    for f in r.get('frame', []):
        p('captured frame after %d presents: %d events, %d draws%s, %d objects', f['Number'], f['Events'], f['Draws'],
          ' (events cut)' if f['Flags'] & 1 else '', f['Objects'])
    for e in r.get('events', []):
        k = EVKIND[e['Kind']] if e['Kind'] < len(EVKIND) else str(e['Kind'])
        if e['Kind'] <= 4:
            p('  %s(%d, %d, %d) x%d %s vs %d ps %d il %d bs %d ds %d rs %d rt %d(%d) dsv %d vb %d+%d/%d ib %d+%d %s '
              'cb %d/%d srv %d,%d smp %d,%d vp %gx%g@%g,%g sc %d,%d-%d,%d state %08x', k, e['A'], e['B'], e['C'],
              e['D'], nm('topology', e['Topology']), e['Vs'], e['Ps'], e['Layout'], e['Blend'], e['Depth'],
              e['Raster'], e['Rtv0'], e['Rtvs'], e['Dsv'], e['Vb0'], e['Vb0Offset'], e['Vb0Stride'], e['Ib'],
              e['IbOffset'], nm('format', e['IbFormat']), e['VsCb0'], e['PsCb0'], e['PsSrv0'], e['PsSrv1'],
              e['PsSmp0'], e['PsSmp1'], e['VpW'], e['VpH'], e['VpX'], e['VpY'], e['ScL'], e['ScT'], e['ScR'],
              e['ScB'], e['StateHash'])
        else:
            p('  %s %d %d %d', k, e['A'], e['B'], e['C'])
    for o in r.get('objects', []):
        p('  object %d %s dim %d %s %dx%d info %x extra %x', o['Id'], OBJKIND[o['Kind']] if o['Kind'] < 12 else '?',
          o['Dim'], nm('format', o['Format']), o['W'], o['H'], o['Info'], o['Extra'])


def decode_report(path):
    hdr, r = parse_report(open(path, 'rb').read())
    print_report(hdr, r, '')
    return 0


def decode_file(path):
    data = open(path, 'rb').read()
    magic, version, size, crc, dump, secs, nproc, _ = struct.unpack_from('<8I', data)
    if magic != 0x46343657 or version != 1:
        print('%s: not a Woa64Umd file (magic %x version %d)' % (path, magic, version))
        return 1
    ok = size <= len(data) and zlib.crc32(data[0x20:size]) == crc
    print('%s: dump %d at %d s, %d processes, %d bytes, crc %s' % (path, dump, secs, nproc, size,
                                                                  'ok' if ok else 'BAD'))
    dxgi, at, bad = dxgi_names(), 0x20, 0 if ok else 1
    for _ in range(nproc):
        name, pid, cen, rep, errs, cbytes, rbytes, _ = struct.unpack_from('<QQ6I', data, at)
        at += 0x28
        print('%s (pid %d): %d censuses, %d reports, %d chunk errors' % (name8(name), pid, cen, rep, errs))
        if cbytes >= 0x480:
            c = data[at:at + cbytes]
            flags, oif, over, dif, dver, dflags, dhr = struct.unpack_from('<7I', c, 0x0C)
            total, = struct.unpack_from('<Q', c, 0x70)
            nent, = struct.unpack_from('<I', c, 0x6C)
            dev = device_names(dif & 0xFFFFFFFF)
            print('  census: interface %x version %x, CreateDevice flags %x hr %x, %d calls, flags %x' %
                  (dif & 0xFFFFFFFF, dver & 0xFFFFFFFF, dflags & 0xFFFFFFFF, dhr & 0xFFFFFFFF, total, flags))
            ents = struct.unpack_from('<%dI' % min(nent, 192), c, 0x180)
            for e in sorted(ents, key=lambda e: -(e & 0x3FFFFF))[:40]:
                print('    %8d  %03x  %s' % (e & 0x3FFFFF, e >> 22, slot_name(e >> 22, dev, dxgi)))
        at += cbytes
        if rbytes:
            try:
                hdr, r = parse_report(data[at:at + rbytes])
                print_report(hdr, r, '  ')
            except ValueError as e:
                print('  report: %s' % e)
                bad = 1
        at += rbytes
    return bad


if __name__ == '__main__':
    if len(sys.argv) == 2 and sys.argv[1] == '--check':
        sys.exit(check())
    if len(sys.argv) == 3 and sys.argv[1] == '--file':
        sys.exit(decode_file(sys.argv[2]))
    if len(sys.argv) == 3 and sys.argv[1] == '--report':
        sys.exit(decode_report(sys.argv[2]))
    if len(sys.argv) != 2:
        sys.exit('usage: census.py LOG | --file BIN | --report BIN | --check')
    sys.exit(report(sys.argv[1]))
