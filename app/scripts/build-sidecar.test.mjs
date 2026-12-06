import test from 'node:test';
import assert from 'node:assert/strict';
import { join } from 'node:path';
import {
  buildCmakeBuildArgs,
  buildCmakeConfigureArgs,
  cmakeOsxArchForTriple,
  findBuiltSidecar,
  parseTargetOptions,
  resolveTargetTriple,
  sidecarBinaryName,
} from './build-sidecar.mjs';

test('sidecarBinaryName appends .exe only on Windows target triples', () => {
  assert.equal(sidecarBinaryName('x86_64-pc-windows-msvc'), 'malgrind-cli-x86_64-pc-windows-msvc.exe');
  assert.equal(sidecarBinaryName('aarch64-pc-windows-msvc'), 'malgrind-cli-aarch64-pc-windows-msvc.exe');
  assert.equal(sidecarBinaryName('x86_64-unknown-linux-gnu'), 'malgrind-cli-x86_64-unknown-linux-gnu');
  assert.equal(sidecarBinaryName('aarch64-apple-darwin'), 'malgrind-cli-aarch64-apple-darwin');
});

test('parseTargetOptions reads CLI flags with env fallbacks', () => {
  assert.deepEqual(parseTargetOptions(['--target', 'x86_64-apple-darwin'], {}), {
    targetTriple: 'x86_64-apple-darwin',
    arch: null,
  });
  assert.deepEqual(parseTargetOptions(['--target=aarch64-apple-darwin', '--arch=arm64'], {}), {
    targetTriple: 'aarch64-apple-darwin',
    arch: 'arm64',
  });
  assert.deepEqual(parseTargetOptions([], { TAURI_ENV_TARGET_TRIPLE: 'x86_64-apple-darwin' }), {
    targetTriple: 'x86_64-apple-darwin',
    arch: null,
  });
  assert.deepEqual(parseTargetOptions([], { MALGRIND_TARGET_ARCH: 'x86_64' }), {
    targetTriple: null,
    arch: 'x86_64',
  });
});

test('resolveTargetTriple applies explicit target triple or arch override', () => {
  assert.equal(resolveTargetTriple('aarch64-apple-darwin', {}), 'aarch64-apple-darwin');
  assert.equal(
    resolveTargetTriple('aarch64-apple-darwin', { targetTriple: 'x86_64-apple-darwin' }),
    'x86_64-apple-darwin',
  );
  assert.equal(resolveTargetTriple('aarch64-apple-darwin', { arch: 'x64' }), 'x86_64-apple-darwin');
  assert.equal(resolveTargetTriple('x86_64-apple-darwin', { arch: 'arm64' }), 'aarch64-apple-darwin');
});

test('buildCmakeConfigureArgs adds macOS deployment target and architecture only on macOS', () => {
  assert.deepEqual(
    buildCmakeConfigureArgs({ platform: 'linux', targetTriple: 'x86_64-unknown-linux-gnu' }),
    ['-B', 'build-app', '-DCMAKE_BUILD_TYPE=Release', '-DMALGRIND_DEFAULT_AGENT_DIR='],
  );
  assert.deepEqual(
    buildCmakeConfigureArgs({ platform: 'win32', targetTriple: 'x86_64-pc-windows-msvc' }),
    ['-B', 'build-app', '-DCMAKE_BUILD_TYPE=Release', '-DMALGRIND_DEFAULT_AGENT_DIR='],
  );
  assert.deepEqual(
    buildCmakeConfigureArgs({ platform: 'darwin', targetTriple: 'aarch64-apple-darwin' }),
    [
      '-B',
      'build-app',
      '-DCMAKE_BUILD_TYPE=Release',
      '-DMALGRIND_DEFAULT_AGENT_DIR=',
      '-DCMAKE_OSX_DEPLOYMENT_TARGET=13.3',
      '-DCMAKE_OSX_ARCHITECTURES=arm64',
    ],
  );
  assert.deepEqual(
    buildCmakeConfigureArgs({ platform: 'darwin', targetTriple: 'x86_64-apple-darwin' }),
    [
      '-B',
      'build-app',
      '-DCMAKE_BUILD_TYPE=Release',
      '-DMALGRIND_DEFAULT_AGENT_DIR=',
      '-DCMAKE_OSX_DEPLOYMENT_TARGET=13.3',
      '-DCMAKE_OSX_ARCHITECTURES=x86_64',
    ],
  );
  assert.equal(cmakeOsxArchForTriple('aarch64-apple-darwin'), 'arm64');
  assert.equal(cmakeOsxArchForTriple('x86_64-apple-darwin'), 'x86_64');
  assert.deepEqual(buildCmakeBuildArgs(), ['--build', 'build-app', '--target', 'malgrind-cli', '--config', 'Release', '-j']);
});

test('findBuiltSidecar resolves multi-config and single-config paths in priority order', () => {
  const repo = join('/tmp', 'repo');
  const host = join(repo, 'build-app', 'host');
  const winRelease = join(host, 'Release', 'malgrind-cli.exe');
  const winSingle = join(host, 'malgrind-cli.exe');
  const unixRelease = join(host, 'Release', 'malgrind-cli');
  const unixSingle = join(host, 'malgrind-cli');

  assert.equal(findBuiltSidecar(repo, (p) => p === winRelease || p === unixSingle), winRelease);
  assert.equal(findBuiltSidecar(repo, (p) => p === winSingle), winSingle);
  assert.equal(findBuiltSidecar(repo, (p) => p === unixRelease), unixRelease);
  assert.equal(findBuiltSidecar(repo, (p) => p === unixSingle), unixSingle);
  assert.throws(() => findBuiltSidecar(repo, () => false), /Built sidecar binary not found/);
});
