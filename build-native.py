#!/usr/bin/env python3
"""Android NDK 付属の LLVM でモジュールとセルフテストをビルドする。"""
import os, pathlib, platform, re, shutil, subprocess, sys

root = pathlib.Path(__file__).resolve().parent
out = root / 'build'
(out / 'spv').mkdir(parents=True, exist_ok=True)


def ndk_root():
    if os.environ.get('ANDROID_NDK_HOME'):
        return pathlib.Path(os.environ['ANDROID_NDK_HOME'])
    user = pathlib.Path.home()
    for home in [os.environ.get('ANDROID_HOME'), os.environ.get('ANDROID_SDK_ROOT'),
                 user / 'Library/Android/sdk', user / 'Android/Sdk', user / 'android-sdk']:
        if not home:
            continue
        versions = [p for p in (pathlib.Path(home) / 'ndk').glob('[0-9]*') if (p / 'toolchains/llvm/prebuilt').is_dir()]
        if versions:
            return max(versions, key=lambda p: tuple(map(int, re.findall(r'\d+', p.name))))
    sys.exit('NDK not found (set ANDROID_NDK_HOME)')


def run(c):
    print('+', ' '.join(map(str, c[:4])), '...')
    subprocess.run(list(map(str, c)), check=True)


# シェーダーを SPIR-V の配列へ変換する。
glslang = os.environ.get('GLSLANG') or shutil.which('glslangValidator') or sys.exit('glslangValidator not found')
spvopt = os.environ.get('SPIRV_OPT') or shutil.which('spirv-opt')
shaders = sorted(p for p in (root / 'native/shaders').iterdir() if p.suffix in ('.comp', '.vert', '.frag'))
hdr = ['// build-native.py の自動生成ファイル。直接編集しないこと。', '#pragma once', '#include <stdint.h>']
for sh in shaders:
    name = sh.stem + '_' + sh.suffix[1:]
    spv = out / 'spv' / (name + '.spv')
    run([glslang, '-V', '--target-env', 'vulkan1.0', '-o', spv, sh])
    if spvopt:
        run([spvopt, '-O', spv, '-o', spv])
    data = spv.read_bytes()
    words = [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data), 4)]
    body = ',\n'.join(', '.join('0x%08x' % w for w in words[i:i + 8]) for i in range(0, len(words), 8))
    hdr.append(f'static const uint32_t k_{name}[] = {{\n{body}\n}};')
(out / 'shaders_spv.h').write_text('\n'.join(hdr) + '\n')
hdr2 = ['#pragma once', '#include <stdint.h>']
for sh in sorted((root / 'native/selftest').glob('*.frag')):
    name = sh.stem + '_' + sh.suffix[1:]
    spv = out / 'spv' / (name + '.spv')
    run([glslang, '-V', '--target-env', 'vulkan1.0', '-o', spv, sh])
    data = spv.read_bytes()
    words = [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data), 4)]
    hdr2.append(f'static const uint32_t k_{name}[] = {{' + ','.join('0x%08x' % w for w in words) + '};')
(out / 'selftest_spv.h').write_text('\n'.join(hdr2) + '\n')

# Apple Silicon 用の NDK でもディレクトリ名が darwin-x86_64 の場合がある。
prebuilt = ndk_root() / 'toolchains/llvm/prebuilt'
host = platform.system().lower()
candidates = [prebuilt / f'{host}-{arch}' for arch in (platform.machine(), 'x86_64', 'aarch64')]
ndk = next((p for p in candidates if (p / 'bin/clang++').is_file()), None)
if not ndk:
    sys.exit(f'No {host} toolchain in {prebuilt}')
tools = ndk / 'bin'
sysroot = ndk / 'sysroot'
libdir = sysroot / 'usr/lib/aarch64-linux-android'
qnn = root / 'third_party/qairt/include/QNN'
CC = [tools / 'clang++', '--target=aarch64-linux-android31', f'--sysroot={sysroot}',
      '-fuse-ld=lld', '-rtlib=compiler-rt', '--unwindlib=none', '-std=c++17', '-O2', '-fPIC',
      '-fno-exceptions', '-fno-rtti', '-fvisibility=hidden', '-fvisibility-inlines-hidden',
      '-ffunction-sections', '-fdata-sections', '-Wall', '-Wextra', '-Wno-unused-parameter',
      '-Wno-missing-field-initializers', '-Wno-unused-function', f'-I{out}', f'-I{qnn}']
srcs = ['main.cpp', 'config.cpp', 'a64hook.cpp', 'vk_hooks.cpp', 'fg_engine.cpp', 'npu.cpp', 'gl_bridge.cpp', 'game_depth.cpp']
run(CC + ['-shared', '-nostdlib++', '-Wl,-z,defs', *[root / 'native' / s for s in srcs],
          f'{libdir}/libc++_static.a', f'{libdir}/libc++abi.a',
          '-Wl,--gc-sections', '-Wl,--exclude-libs,ALL', '-Wl,-z,max-page-size=16384', '-Wl,--build-id=none',
          '-Wl,-z,now', '-Wl,-z,relro', '-landroid', '-lnativewindow', '-lEGL', '-llog', '-ldl', '-lm',
          '-o', out / 'libkamifg.so'])
shutil.copy(out / 'libkamifg.so', out / 'libkamifg.unstripped.so'); run([tools / 'llvm-strip', '--strip-unneeded', out / 'libkamifg.so'])

# 管理アプリ用のセルフテストも同じエンジンでビルドする。
jni = root / 'app/app/src/main/jniLibs/arm64-v8a'
jni.mkdir(parents=True, exist_ok=True)
st_srcs = ['config.cpp', 'a64hook.cpp', 'vk_hooks.cpp', 'fg_engine.cpp', 'npu.cpp', 'gl_bridge.cpp', 'game_depth.cpp', 'selftest/selftest.cpp', 'selftest/gltest.cpp']
run(CC + ['-shared', '-nostdlib++', '-Wl,-z,defs', *[root / 'native' / s for s in st_srcs],
          f'{libdir}/libc++_static.a', f'{libdir}/libc++abi.a',
          '-Wl,--gc-sections', '-Wl,--exclude-libs,ALL', '-Wl,-z,max-page-size=16384',
          '-landroid', '-lnativewindow', '-lvulkan', '-lEGL', '-lGLESv3', '-llog', '-ldl', '-lm', '-o', jni / 'libkamifg_selftest.so'])
shutil.copy(jni / 'libkamifg_selftest.so', out / 'libkamifg_selftest.unstripped.so'); run([tools / 'llvm-strip', '--strip-unneeded', jni / 'libkamifg_selftest.so'])
# 一部の Zygisk ローダーで TLS 解決時にクラッシュするため、検査自体の失敗もエラーにする。
for lib in (out / 'libkamifg.so', jni / 'libkamifg_selftest.so'):
    elf = subprocess.check_output([tools / 'llvm-readelf', '-lWr', lib], text=True)
    if 'TLS' in elf:
        sys.exit(f'error: {lib.name} has TLS relocations or segments')
    loads = [line.split()[-1] for line in elf.splitlines() if line.lstrip().startswith('LOAD ')]
    if not loads or any(int(align, 16) != 16384 for align in loads):
        sys.exit(f'error: {lib.name} LOAD alignment: {loads}')
    print(f'{lib.name}: LOAD {loads}, TLS 0')
print('ok', out / 'libkamifg.so', (out / 'libkamifg.so').stat().st_size, 'bytes')
