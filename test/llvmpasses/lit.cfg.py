import os
import sys
import re
import platform
import shutil
import subprocess

import lit.util
import lit.formats

config.name = 'Julia'
config.suffixes = ['.ll','.jl']
config.test_source_root = os.path.dirname(__file__)
config.test_format = lit.formats.ShTest(False)
config.substitutions.append(('%{shlibext}', '.dylib' if platform.system() == 'Darwin' else '.dll' if
    platform.system() == 'Windows' else '.so'))

config.environment['HOME'] = "/tmp"
# Always compile instead of reusing native code from the object cache in the
# depot under HOME, which is shared with earlier runs and other builds.
config.environment['JULIA_OBJCACHE'] = "0"

if platform.machine() == "x86_64":
    config.available_features.add('x86_64')
elif platform.machine() in ("aarch64", "arm64"):
    config.available_features.add('aarch64')
elif platform.machine() == "riscv64":
    config.available_features.add('riscv64')

# Use the tools on lit's PATH, which is set by the build running these tests.
tool_path = config.environment['PATH']
llc = shutil.which('llc', path=tool_path)
if llc:
    try:
        targets = subprocess.check_output([llc, '--version'], env=config.environment,
                                          text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        targets = ''
    if re.search(r'^\s+wasm32\s+-', targets, re.MULTILINE) and re.search(
            r'^\s+wasm64\s+-', targets, re.MULTILINE):
        config.available_features.add('webassembly')

if all(shutil.which(tool, path=tool_path) for tool in (
        'sed', 'not', 'opt', 'FileCheck', 'llvm-readobj', 'llvm-objdump', 'llvm-dis')):
    config.available_features.add('runtime-layout-tools')
