#!/usr/bin/env python3
"""Visual Studio solutions for the drivers: one .sln next to every project, one for the parts of Woa64Gpu, and
Woa64.sln for all of them. Projects built by a build.sh get a Makefile project that lists their sources (so they
open, browse and search in Visual Studio) and whose Build runs ak, as every build of this repository does.
Run again after adding a driver: python3 tools/mksln.py (from the repository's root). Files are only rewritten when
their content changes; project GUIDs come from the project's name."""
import os, re, sys, uuid

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'akita'))
CPP = '{8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942}'
NS = uuid.UUID('6f1d3c7a-52e4-4b0e-9a8d-3c5b7e9f1a20')

# projects with a build.sh: directory, project name, ak's name, include directories, sources
SCRIPTED = [
    ('Woa64Gpu/compiler', 'w64gpucc', None, ['.', 'mesa/src', 'mesa/include', 'mesa/src/compiler/nir',
                                                       'mesa/src/panfrost', 'mesa/src/util']),
    ('Woa64Gpu/test', 'Woa64GpuTest', 'Woa64GpuTest', ['.', '../kmd', '../compiler']),
    ('Woa64Arm32', 'Woa64Arm32', 'Woa64Arm32', ['.', 'core', 'backend', 'guest']),
]
GROUPS = {'Woa64Gpu': ['Woa64Gpu/kmd/Woa64Gpu.vcxproj', 'Woa64Gpu/compiler/w64gpucc.vcxproj',
                       'Woa64Gpu/test/Woa64GpuTest.vcxproj']}


def write(path, text):
    data = text.replace('\n', '\r\n').encode('utf-8')
    if path.endswith('.sln'):
        data = b'\xef\xbb\xbf' + data
    if os.path.exists(path) and open(path, 'rb').read() == data:
        return
    open(path, 'wb').write(data)
    print('wrote', os.path.relpath(path, ROOT))


def guid(name):
    return '{%s}' % str(uuid.uuid5(NS, name)).upper()


def makefile_project(d, name, akname, incs):
    # (the compiler is a library of the test program: its own Build runs its host self-test)
    cmd = ('wsl -e bash -lc "cd ~/akios &amp;&amp; python3 -m tools.ak --target woa64 drivers %s"' % akname if akname
           else 'wsl -e bash -lc "bash ~/akios/woa64/%s/%s/build.sh test"' % (os.path.basename(ROOT), d))
    inc = ';'.join('$(ProjectDir)' + i.replace('/', '\\') for i in incs)
    return f'''<?xml version="1.0" encoding="utf-8"?>
<!-- For Visual Studio only (tools/mksln.py): the sources of a project that build.sh builds. Build runs ak. -->
<Project DefaultTargets="Build" ToolsVersion="15.0" xmlns="http://schemas.microsoft.com/developer/msbuild/2003">
  <ItemGroup Label="ProjectConfigurations">
    <ProjectConfiguration Include="Release|ARM64">
      <Configuration>Release</Configuration>
      <Platform>ARM64</Platform>
    </ProjectConfiguration>
  </ItemGroup>
  <PropertyGroup Label="Globals">
    <ProjectGuid>{guid(name)}</ProjectGuid>
    <Keyword>MakeFileProj</Keyword>
    <RootNamespace>{name}</RootNamespace>
    <WindowsTargetPlatformVersion>10.0.16299.0</WindowsTargetPlatformVersion>
    <Configuration Condition="'$(Configuration)' == ''">Release</Configuration>
    <Platform Condition="'$(Platform)' == ''">ARM64</Platform>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.Default.props" />
  <PropertyGroup Label="Configuration">
    <ConfigurationType>Makefile</ConfigurationType>
    <PlatformToolset>v141</PlatformToolset>
  </PropertyGroup>
  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.props" />
  <PropertyGroup>
    <OutDir>$(SolutionDir)build\\$(Platform)\\$(Configuration)\\</OutDir>
    <IntDir>$(SolutionDir)build\\obj\\$(Platform)\\$(Configuration)\\$(ProjectName)\\</IntDir>
    <NMakeBuildCommandLine>{cmd}</NMakeBuildCommandLine>
    <NMakeReBuildCommandLine>$(NMakeBuildCommandLine)</NMakeReBuildCommandLine>
    <NMakeCleanCommandLine>echo nothing to clean</NMakeCleanCommandLine>
    <NMakeIncludeSearchPath>{inc};$(NMakeIncludeSearchPath)</NMakeIncludeSearchPath>
    <NMakePreprocessorDefinitions>_ARM64_;_WIN32_WINNT=0x0A00;$(NMakePreprocessorDefinitions)</NMakePreprocessorDefinitions>
  </PropertyGroup>
  <ItemGroup>
    <ClCompile Include="**\\*.c" Exclude="build\\**" />
    <ClInclude Include="**\\*.h" Exclude="build\\**" />
    <None Include="**\\*.sh;**\\*.md;**\\*.S;**\\*.asm;**\\*.txt" Exclude="build\\**" />
  </ItemGroup>
  <Import Project="$(VCTargetsPath)\\Microsoft.Cpp.targets" />
</Project>
'''


def project_guid(path):
    return re.search(r'<ProjectGuid>(\{[^}]+\})</ProjectGuid>', open(path, encoding='utf-8-sig').read()).group(1).upper()


def solution(sln, projects):
    """projects: paths relative to ROOT"""
    base = os.path.dirname(sln)
    out = ['', 'Microsoft Visual Studio Solution File, Format Version 12.00', '# Visual Studio 15',
           'VisualStudioVersion = 15.0.28307.1000', 'MinimumVisualStudioVersion = 10.0.40219.1']
    ids = []
    for p in projects:
        full = os.path.join(ROOT, p)
        g = project_guid(full)
        ids.append(g)
        rel = os.path.relpath(full, base).replace('/', '\\')
        out += ['Project("%s") = "%s", "%s", "%s"' % (CPP, os.path.splitext(os.path.basename(p))[0], rel, g),
                'EndProject']
    out += ['Global', '\tGlobalSection(SolutionConfigurationPlatforms) = preSolution',
            '\t\tRelease|ARM64 = Release|ARM64', '\tEndGlobalSection',
            '\tGlobalSection(ProjectConfigurationPlatforms) = postSolution']
    for g in ids:
        out += ['\t\t%s.Release|ARM64.ActiveCfg = Release|ARM64' % g, '\t\t%s.Release|ARM64.Build.0 = Release|ARM64' % g]
    out += ['\tEndGlobalSection', '\tGlobalSection(SolutionProperties) = preSolution', '\t\tHideSolutionNode = FALSE',
            '\tEndGlobalSection', 'EndGlobal', '']
    write(sln, '\n'.join(out))


def main():
    for d, name, akname, incs in SCRIPTED:
        write(os.path.join(ROOT, d, name + '.vcxproj'), makefile_project(d, name, akname, incs))
    every = []
    for dirpath, dirs, files in os.walk(ROOT):
        dirs[:] = sorted(x for x in dirs if x not in ('build', 'mesa', 'oem', 'tests', 'kshim'))
        for f in sorted(files):
            if f.endswith('.vcxproj'):
                every.append(os.path.relpath(os.path.join(dirpath, f), ROOT).replace(os.sep, '/'))
    grouped = set(p for g in GROUPS.values() for p in g)
    for p in every:
        if p not in grouped:
            solution(os.path.join(ROOT, os.path.splitext(p)[0] + '.sln'), [p])
    for name, ps in GROUPS.items():
        solution(os.path.join(ROOT, name, name + '.sln'), ps)
    solution(os.path.join(ROOT, 'Woa64.sln'), every)


if __name__ == '__main__':
    sys.exit(main())
