#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""appspkg.py KIT OEMINPUT APPS OUT PKGXML FM...
   appspkg.py --stubs KIT OEMINPUT APPS FM...

The kit's image has most of its applications as stubs that the Store was to replace with the application, and the
others in their 2016-2017 versions. The Store no longer serves this system. This makes one OEM package source,
PKGXML with its files under OUT\\Woa64Apps, that installs at first boot

  - the framework packages of the archive APPS (the woa64-apps repository: packages/ and index.json),
  - for every application the kit provisions: the archive's version of it; or, for a stub the archive has nothing
    for, the full application of the kit's own *FullAppOnData* package,

through the system's own preinstall mechanism, without changing a file of the kit's packages.

A stub that gets its application this way is not installed first: --stubs prints the kit packages (file names) that
only bring such a stub, for the image build to leave out of the feature manifest. Their licence files, which the
application needs as the stub did, are then taken into this package (the Xaps copy the provisioning file names, and
the one for the licence service's install directory). AppPreInstaller.exe
(started by the setup experience) applies MPAP_*_*.provxml from a fixed list of directories in order, one package per
file; the ones used here:

  \\Programs\\CommonFiles\\Provisioning\\OEM       before every application: the frameworks (a framework has to be
                                                registered before a package that depends on it is installed)
  \\Windows\\SysARM32\\Provisioning\\Microsoft     the kit's applications and stubs
  \\Windows\\SysARM32\\Provisioning\\OEM           after them: our versions; over an application of the kit's that
                                                stays in the image this is an update (the other order would put
                                                the kit's older version back)

A file here carries only ProductID, AppXPath, LicensePath, FullyPreInstall and UninstallDisabled: an error in a
file's parameters ends the whole run, a package that fails to install does not. ProductID and the licence are the
kit's for that application (the licence is matched by package family, and the start screen pins by ProductID).

KIT is the adaptation kit, OEMINPUT the image's OEMInput.xml, FM... the kit's feature manifests as they are.
"""
import html
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import uuid
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import secpolicy                                        # image_cabs(): the kit packages the image gets

XAPS = 'C:\\Programs\\CommonFiles\\Xaps\\Woa64Apps\\'
MPAP = re.compile(r'(^|/)provisioning/microsoft/mpap_[^/]*\.provxml$', re.I)


def listing(cab):
    out = subprocess.run(['cabextract', '-q', '-l', cab], capture_output=True).stdout.decode('utf-8', 'replace')
    return [m.group(1) for m in (re.match(r'\s*\d+ \| [\d.]+ [\d:]+ \| (.+)$', l) for l in out.splitlines()) if m]


def extract(cab, member, to):
    with tempfile.TemporaryDirectory() as t:
        subprocess.run(['cabextract', '-q', '-d', t, '-F', member, cab], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        shutil.copy(os.path.join(t, member), to)
    return to


def identity(path):
    """the Name of the package's (or bundle's) identity"""
    with zipfile.ZipFile(path) as z:
        for n in ('AppxMetadata/AppxBundleManifest.xml', 'AppxManifest.xml'):
            if n in z.namelist():
                m = re.search(r'<Identity\b[^>]*?\bName="([^"]+)"', z.read(n).decode('utf-8-sig', 'replace'), re.S)
                return m.group(1) if m else None
    return None


def member(files, base):
    """the cab's file of that name"""
    hit = [f for f in files if f.replace('\\', '/').rsplit('/', 1)[-1].lower() == base.lower()]
    return hit[0] if hit else None


def kit_apps(kit, selected, tmp):
    """what the kit provisions: identity name (lower case) -> its MPAP's parameters and where it is"""
    root = os.path.join(kit, 'MSPackages', 'wow')
    cabs = sorted(os.path.join(r, f) for r, _, fs in os.walk(root) for f in fs if f.lower().endswith('.cab'))
    lists = {c: listing(c) for c in cabs}
    sel = {os.path.basename(c).lower() for c in selected}
    apps = {}
    for cab, files in lists.items():
        for f in files:
            if not MPAP.search(f):
                continue
            text = open(extract(cab, f, os.path.join(tmp, 'p.xml')), 'rb').read().decode('utf-8-sig', 'replace')
            text = re.sub(r'<!--.*?-->', '', text, flags=re.S)
            if not re.search(r'characteristic\s+type="appxpackage"', text, re.I):
                continue
            parm = {m.group(1).lower(): m.group(2) for m in re.finditer(r'<parm\s+name="([^"]+)"\s+value="([^"]*)"', text)}
            base = parm.get('appxpath', '').replace('/', '\\').rsplit('\\', 1)[-1]
            pkg = member(files, base)
            if not pkg or 'productid' not in parm:
                continue
            name = identity(extract(cab, pkg, os.path.join(tmp, 'p.zip')))
            if not name:
                continue
            e = {'cab': cab, 'files': files, 'parm': parm, 'provxml': f.rsplit('/', 1)[-1],
                 'selected': os.path.basename(cab).lower() in sel}
            if name.lower() not in apps or e['selected']:
                apps[name.lower()] = e
    return apps, lists


def provxml(kind, parms):
    x = ['<?xml version="1.0" encoding="UTF-8"?>', '<wap-provisioningdoc>', '  <characteristic type="AppInstall">',
         '    <characteristic type="%s">' % kind]
    x += ['      <parm name="%s" value="%s"/>' % (k, html.escape(v, quote=True)) for k, v in parms]
    x += ['    </characteristic>', '  </characteristic>', '</wap-provisioningdoc>', '']
    return '\r\n'.join(x).encode()


def main(kit, oeminput, apps, out, pkgxml, fms, dry=False):
    """dry: nothing is written; returns the kit packages of the stubs that are replaced"""
    import xml.etree.ElementTree as ET
    device = ET.parse(oeminput).getroot().findtext(secpolicy.NS + 'Device').strip()
    index = json.load(open(os.path.join(apps, 'index.json'), encoding='utf-8'))['files']
    dest = os.path.join(out, 'Woa64Apps') if not dry else None
    if not dry:
        shutil.rmtree(dest, ignore_errors=True)
        os.makedirs(dest)
    files, notes, stubs = [], [], []                    # files: (file name, PkgGen destination)

    def archive(e):
        src = os.path.join(apps, 'packages', e['file'])
        if not os.path.isfile(src) or os.path.getsize(src) != e['size']:
            sys.exit('appspkg: %s is not the package index.json lists (a Git LFS pointer? run `git lfs pull` in %s)'
                     % (src, apps))
        ext = '.appxbundle' if src.lower().endswith('bundle') else '.appx'
        name = '%s_%s%s' % (e['name'], e['version'], ext)
        if not dry:
            shutil.copy(src, os.path.join(dest, name))
        files.append((name, '$(runtime.commonfiles)\\Xaps\\Woa64Apps'))
        return name

    def add_provxml(name, where, kind, parms):
        if not dry:
            open(os.path.join(dest, name), 'wb').write(provxml(kind, parms))
        files.append((name, where))

    newest = {}
    for e in index:
        key = (e['kind'], e['name'].lower())
        if key not in newest or [int(n) for n in e['version'].split('.')] > [int(n) for n in newest[key]['version'].split('.')]:
            newest[key] = e
    for (kind, _), e in sorted(newest.items()):
        if kind == 'framework':
            add_provxml('MPAP_Woa64Fw.%s_001.provxml' % e['name'], '$(runtime.appProvxmlOEM)', 'FrameworkPackage',
                        [('ProductID', '{%s}' % uuid.uuid5(uuid.NAMESPACE_URL, 'woa64-apps/' + e['name'].lower())),
                         ('AppXPath', XAPS + archive(e))])
    with tempfile.TemporaryDirectory() as tmp:
        kitapps, lists = kit_apps(kit, secpolicy.image_cabs(kit, oeminput, fms), tmp)
        for name, k in sorted(kitapps.items()):
            p, e = k['parm'], newest.get(('app', name))
            if e:
                pkg, what = archive(e), 'archive %s' % e['version']
            elif p.get('altpackagepathondata') and k['selected']:
                base = p['altpackagepathondata'].replace('/', '\\').rsplit('\\', 1)[-1]
                full = [(c, member(fl, base)) for c, fl in lists.items()
                        if member(fl, base) and '/tempxaps/' in member(fl, base).lower().replace('\\', '/')]
                if not full:
                    notes.append('%s: a stub, and neither the archive nor the kit has the application' % name)
                    continue
                pkg = 'kit.' + base
                if not dry:
                    extract(full[0][0], full[0][1], os.path.join(dest, pkg))
                files.append((pkg, '$(runtime.commonfiles)\\Xaps\\Woa64Apps'))
                what = 'kit %s' % os.path.basename(full[0][0])
            else:
                if k['selected']:
                    notes.append('%s: the kit\'s version stays' % name)
                continue
            lic = p.get('licensepath')
            stub = k['selected'] and bool(p.get('altpackagepathondata') or p.get('altpackagepathonsystem'))
            if stub:
                stubs.append(os.path.basename(k['cab']))
            if lic and (stub or not k['selected']):     # the kit's package is not in the image: its licence too
                base = lic.replace('/', '\\').rsplit('\\', 1)[-1]
                m = member(k['files'], base)
                lic = None
                if m:
                    if not dry:
                        extract(k['cab'], m, os.path.join(dest, base))
                    files.append((base, '$(runtime.commonfiles)\\Xaps\\Woa64Apps'))
                    files.append((base, '$(runtime.clipAppLicenseInstall)'))
                    lic = XAPS + base
            parms = [('ProductID', p['productid']), ('AppXPath', XAPS + pkg)]
            if lic:
                parms.append(('LicensePath', lic))
            parms += [('FullyPreInstall', 'true'), ('UninstallDisabled', p.get('uninstalldisabled', 'false').lower())]
            add_provxml('MPAP_Woa64App.%s_001.provxml' % name, '$(runtime.windows)\\SysARM32\\Provisioning\\OEM',
                        'AppXPackage', parms)
            notes.append('%s: %s%s' % (name, what, ' (instead of the stub)' if stub else
                                       '' if k['selected'] else ' (not in the kit\'s image)'))
        for (kind, name), e in sorted(newest.items()):
            if kind == 'app' and name not in kitapps:
                notes.append('%s: in the archive, not provisioned by the kit: left out' % name)
    if dry:
        return stubs
    x = ['<?xml version="1.0" encoding="utf-8"?>',
         '<!-- Woa64Apps: applications and frameworks installed at first boot over the kit\'s stubs and older versions.',
         '     Generated by tools/appspkg.py from the apps archive and the kit; that file says how. -->',
         '<Package xmlns="urn:Microsoft.WindowsPhone/PackageSchema.v8.00" Owner="AkiWP" OwnerType="OEM" '
         'ReleaseType="Production" Platform="%s" Component="%s" SubComponent="Woa64Apps">' % (device, device),
         '  <Components>', '    <OSComponent>', '      <Files>']
    for name, where in files:
        x.append('        <File Source="Woa64Apps\\%s" DestinationDir="%s"/>' % (html.escape(name, quote=True), where))
    x += ['      </Files>', '    </OSComponent>', '  </Components>', '</Package>', '']
    open(pkgxml, 'w', newline='\r\n').write('\n'.join(x))
    for n in notes:
        print('appspkg:', n)
    size = sum(os.path.getsize(os.path.join(dest, f)) for f in {f for f, _ in files})
    print('appspkg: %d files, %d MiB' % (len(files), size >> 20))


if __name__ == '__main__':
    if len(sys.argv) >= 6 and sys.argv[1] == '--stubs':
        print('\n'.join(main(sys.argv[2], sys.argv[3], sys.argv[4], None, None, sys.argv[5:], dry=True)))
        sys.exit(0)
    if len(sys.argv) < 7:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6:])
