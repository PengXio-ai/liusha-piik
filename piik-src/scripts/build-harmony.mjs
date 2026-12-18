#!/usr/bin/env node
/**
 * Builds the HarmonyOS Piik client: the shared Web UI, the Go runtime as
 * libpiikcore.so, and (when the DevEco toolchain is present) the HAP itself.
 *
 * Why this is not `node scripts/build-android.mjs` with a different SDK path:
 * Android uses gomobile bindings and can bundle cloudflared, while HarmonyOS
 * needs a c-shared Go build through the OHOS NDK clang and has no cloudflared
 * port. The Go toolchain used here must therefore be a Go whose c-shared output
 * is loadable by musl, i.e. a build carrying the TLSDESC fix described in
 * tools/golang-tls-gd-1.27.4/README.md.
 *
 * Environment:
 *   PIIK_HARMONY_SDK   Path to the API-level HarmonyOS SDK (e.g. D:\HarmonyOS\sdk\20).
 *                      Must contain native/ (NDK + llvm + sysroot).
 *                      Falls back to $DEVECO_SDK_HOME/<PIIK_HARMONY_API or 20>.
 *   PIIK_HARMONY_GO    Path to the patched Go SDK root (defaults to `go` on PATH).
 *
 * Usage:
 *   node scripts/build-harmony.mjs [--skip-web] [--skip-so] [--skip-hap] [--release]
 */
import { spawnSync } from 'node:child_process';
import { copyFileSync, existsSync, mkdirSync, readdirSync, statSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const harmony = join(root, 'mobile', 'harmony');
const goPackage = './mobile/harmonycore';
const libDir = join(harmony, 'entry', 'libs', 'arm64-v8a');
const libName = 'libpiikcore.so';
const distDir = join(root, 'dist', 'harmony');

const flags = new Set(process.argv.slice(2));
for (const flag of flags) {
  if (!['--skip-web', '--skip-so', '--skip-hap', '--release', '--help'].includes(flag)) {
    throw new Error(`Unknown option: ${flag}`);
  }
}
if (flags.has('--help')) {
  console.log('See the comment block at the top of scripts/build-harmony.mjs for usage.');
  process.exit(0);
}

function fail(message) {
  console.error(`\n[build-harmony] ${message}\n`);
  process.exit(1);
}

function run(command, args, options = {}) {
  console.log(`\n$ ${command} ${args.join(' ')}`);
  const result = spawnSync(command, args, {
    cwd: root,
    stdio: 'inherit',
    windowsHide: true,
    env: { ...process.env, ...(options.env ?? {}) },
  });
  if (result.error) {
    fail(`${command} could not start: ${result.error.message}`);
  }
  if (result.status !== 0) {
    fail(`${command} exited with ${result.status}`);
  }
}

function firstExisting(candidates) {
  for (const candidate of candidates) {
    if (candidate && existsSync(candidate)) {
      return candidate;
    }
  }
  return '';
}

// 1. HarmonyOS SDK (NDK + sysroot).
const sdk = firstExisting([
  process.env.PIIK_HARMONY_SDK,
  process.env.DEVECO_SDK_HOME ? join(process.env.DEVECO_SDK_HOME, process.env.PIIK_HARMONY_API || '20') : '',
]);
if (!sdk) {
  fail(
    'Set PIIK_HARMONY_SDK to the API-level SDK directory that contains native/ (for example D:\\HarmonyOS\\sdk\\20).\n' +
      'Install DevEco Studio and its SDK Manager first: the NDK is what produces libpiikcore.so.',
  );
}
const nativeRoot = join(sdk, 'native');
const clang = firstExisting([
  join(nativeRoot, 'llvm', 'bin', 'clang.exe'),
  join(nativeRoot, 'llvm', 'bin', 'clang'),
]);
const sysroot = join(nativeRoot, 'sysroot');
if (!clang || !existsSync(sysroot)) {
  fail(
    `The HarmonyOS NDK is missing from ${sdk}.\n` +
      `Expected ${join(nativeRoot, 'llvm', 'bin', 'clang(.exe)')} and ${sysroot}.\n` +
      'Open DevEco Studio > SDK Manager and install the Native (NDK) component for this API level.',
  );
}

// 2. Patched Go toolchain.
const goRoot = process.env.PIIK_HARMONY_GO || '';
const go = goRoot ? join(goRoot, 'bin', process.platform === 'win32' ? 'go.exe' : 'go') : 'go';
const version = spawnSync(go, ['version'], { encoding: 'utf8', windowsHide: true });
if (version.error || version.status !== 0) {
  fail('A Go 1.27 toolchain is required. Set PIIK_HARMONY_GO to the patched SDK root.');
}
console.log(`[build-harmony] ${version.stdout.trim()}`);

// 3. Web assets. The Go runtime embeds them, so they must exist before the .so.
if (!flags.has('--skip-web')) {
  if (!existsSync(join(root, 'internal', 'server', 'webassets', 'dist', 'index.html'))) {
    run(process.platform === 'win32' ? 'npm.cmd' : 'npm', ['run', 'build:web']);
  } else {
    console.log('[build-harmony] Web assets already built');
  }
} else if (!existsSync(join(root, 'internal', 'server', 'webassets', 'dist', 'index.html'))) {
  fail('--skip-web was given but internal/server/webassets/dist/index.html is missing.');
}

// 4. libpiikcore.so. GOOS stays linux: HarmonyOS user space is musl-based and the
// patched toolchain emits TLSDESC relocations, which is what musl's dlopen needs
// for a Go c-shared object. -trimpath keeps build-host paths out of the ELF.
if (!flags.has('--skip-so')) {
  mkdirSync(libDir, { recursive: true });
  const target = '--target=aarch64-linux-ohos';
  run(go, [
    'build',
    '-buildmode=c-shared',
    '-tags=harmony',
    '-trimpath',
    '-buildvcs=false',
    '-ldflags=-s -w',
    '-o',
    join(libDir, libName),
    goPackage,
  ], {
    env: {
      GOOS: 'linux',
      GOARCH: 'arm64',
      // A dedicated cache is not an optimisation. Two Go 1.27.4 toolchains (the
      // patched one and a stock one) share a version string but not a compiler,
      // and reusing a cache across them makes cmd/link panic with
      // `symbol "type:string" is not an interface` on arm64 targets. Keep the
      // patched toolchain's cache to itself.
      GOCACHE: process.env.PIIK_HARMONY_GOCACHE || join(root, 'build', 'harmony-gocache'),
      CGO_ENABLED: '1',
      CGO_CFLAGS: `${target} --sysroot=${sysroot} -D__MUSL__ -O2`,
      CGO_LDFLAGS: `${target} --sysroot=${sysroot}`,
      CC: clang,
      CXX: firstExisting([join(nativeRoot, 'llvm', 'bin', 'clang++.exe'), join(nativeRoot, 'llvm', 'bin', 'clang++'), clang]),
      GOTOOLCHAIN: 'local',
      GOFLAGS: '-mod=mod',
    },
  });
  const size = statSync(join(libDir, libName)).size;
  console.log(`[build-harmony] ${libName}: ${(size / (1024 * 1024)).toFixed(2)} MiB`);
  run(process.platform === 'win32' ? 'python' : 'python3', [
    join(root, 'tools', 'verify-elf-tls.py'),
    join(libDir, libName),
  ]);
}

// 5. HAP. hvigorw is generated by DevEco Studio the first time a project is
// opened; without it only the .so is produced.
if (!flags.has('--skip-hap')) {
  const wrapper = firstExisting([
    join(harmony, 'hvigorw.bat'),
    join(harmony, 'hvigorw'),
  ]);
  if (!wrapper) {
    console.warn(
      '\n[build-harmony] hvigorw was not found next to mobile/harmony.\n' +
        'Open mobile/harmony in DevEco Studio once (it generates the wrapper and the signing\n' +
        'material), then re-run this script, or build the HAP from the IDE.',
    );
    process.exit(0);
  }
  const mode = flags.has('--release') ? 'release' : 'debug';
  run(wrapper, ['assembleHap', '--mode', 'module', '-p', `product=default`, '-p', `buildMode=${mode}`], {
    cwd: harmony,
    env: { DEVECO_SDK_HOME: dirname(sdk) },
  });
  mkdirSync(distDir, { recursive: true });
  const outputs = join(harmony, 'entry', 'build', 'default', 'outputs', 'default');
  if (existsSync(outputs)) {
    for (const name of readdirSync(outputs)) {
      if (name.endsWith('.hap')) {
        copyFileSync(join(outputs, name), join(distDir, name));
        console.log(`[build-harmony] ${join(distDir, name)}`);
      }
    }
  }
}

console.log('\n[build-harmony] done');
