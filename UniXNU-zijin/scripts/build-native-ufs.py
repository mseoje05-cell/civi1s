#!/usr/bin/env python3
"""Compile the UFS root driver and the RAM Data disk, and bind both to the original IOStorageFamily classes."""
import argparse
import json
import subprocess
import sys
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--bindings', type=Path, required=True, help='Directory with a prelinked kernel.macho and its kernel.json')
args = parser.parse_args()
tree = Path.cwd()
recipes = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'


def compile_like(recipe, source, output, extra=()):
    """Compile source with the command XNU used for one of its own files."""
    record = json.loads((recipes / recipe).read_text().strip().rstrip(','))
    command, arguments = [], iter(record['arguments'])
    for value in arguments:
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            next(arguments)
            command += ['-o', str(output)]
        elif value == '-Xclang':
            flag = next(arguments)
            if not flag.startswith('-W'):
                command += [value, flag]
        elif not value.startswith('-W'):
            command.append(value)
    command += ['-Wall', '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
                '-I', str(tree / '.cache/xnu-work/osfmk'), '-I', str(tree / 'build/storage-abi/include'), *extra]
    subprocess.run(command, cwd=record['directory'], check=True)


def compile_cxx(source, output, extra=()):
    compile_like('iokit/DEVELOPMENT/IOPlatformExpert.cpo.json', source, output, extra)


def bind(obj, class_name, output):
    subprocess.run([sys.executable, tree / 'scripts/build-native-storage-bindings.py', '--kernel', args.bindings / 'kernel.macho',
                    '--layout', args.bindings / 'kernel.json', '--object', obj, '--class-name', class_name,
                    '--archive-name', class_name, '--output', output], check=True)
    return json.loads((output / 'bindings.json').read_text())['bindings']


def archive(path, *objects):
    path.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', path, *objects], check=True)


ufs, ram = tree / 'build/native-ufs', tree / 'build/ram-block'
for directory in (ufs, ram):
    directory.mkdir(parents=True, exist_ok=True)
compile_cxx(tree / 'drivers/NativeUfs/NativeUfs.cpp', ufs / 'NativeUfs.o',
            ['-DNATIVE_VERIFIED_BLOCK=1', '-DNATIVE_UFS_OWNER_ROOT_API=1', '-I', str(tree / 'kits/VerifiedRoot/include')])
compile_cxx(tree / 'drivers/NativeUfs/AbsentHooks.cpp', ufs / 'AbsentHooks.o')
compile_like('bsd/DEVELOPMENT/bsd_init.o.json', tree / 'kits/zijin/BootJobPolicy.c', ufs / 'BootJobPolicy.o')
compile_cxx(tree / 'drivers/RamBlock/NativeRamBlock.cpp', ram / 'NativeRamBlock.o')
shared = bind(ufs / 'NativeUfs.o', 'NativeUfsBlock', ufs)
own = bind(ram / 'NativeRamBlock.o', 'NativeRamBlock', ram)
if any(shared.get(name, value) != value for name, value in own.items()):
    raise SystemExit('The two block drivers bind different IOStorageFamily addresses')
# Each absolute symbol may be defined once in the kernel link.
extra = ram / 'extra-bindings.S'
extra.write_text(''.join(f'.globl {name}\n.set {name}, {value}\n' for name, value in sorted(own.items()) if name not in shared))
subprocess.run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-Wno-incompatible-sysroot', '-c', extra,
                '-o', ram / 'extra-bindings.o'], check=True)
archive(ufs / 'libNativeUfs.a', ufs / 'NativeUfs.o', ufs / 'AbsentHooks.o', ufs / 'BootJobPolicy.o', ufs / 'original-storage-bindings.o')
archive(ram / 'libRamBlock.a', ram / 'NativeRamBlock.o', ram / 'extra-bindings.o')
