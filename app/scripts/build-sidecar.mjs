// Builds the C++ sidecar and puts it where Tauri expects an external binary: binaries/malgrind-cli-<target triple>[.exe].
import { execFileSync } from 'node:child_process';
import { copyFileSync, existsSync, mkdirSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

export const MACOS_DEPLOYMENT_TARGET = '13.3';

export function sidecarBinaryName(triple) {
  const ext = triple.includes('windows') ? '.exe' : '';
  return `malgrind-cli-${triple}${ext}`;
}

export function parseTargetOptions(argv = process.argv.slice(2), env = process.env) {
  let targetTriple = null;
  let arch = null;
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '--target' && i + 1 < argv.length) {
      targetTriple = argv[++i];
    } else if (arg.startsWith('--target=')) {
      targetTriple = arg.slice('--target='.length);
    } else if (arg === '--arch' && i + 1 < argv.length) {
      arch = argv[++i];
    } else if (arg.startsWith('--arch=')) {
      arch = arg.slice('--arch='.length);
    }
  }
  return {
    targetTriple: targetTriple || env.TAURI_ENV_TARGET_TRIPLE || env.MALGRIND_TARGET_TRIPLE || null,
    arch: arch || env.MALGRIND_TARGET_ARCH || null,
  };
}

export function normalizeTripleArch(arch) {
  if (!arch) return null;
  const lower = String(arch).trim().toLowerCase();
  if (lower === 'arm64' || lower === 'aarch64') return 'aarch64';
  if (lower === 'x64' || lower === 'x86_64' || lower === 'amd64') return 'x86_64';
  return lower;
}

export function resolveTargetTriple(hostTriple, { targetTriple = null, arch = null } = {}) {
  if (targetTriple) return targetTriple.trim();
  const norm = normalizeTripleArch(arch);
  if (!norm) return hostTriple;
  const dash = hostTriple.indexOf('-');
  return dash > 0 ? `${norm}${hostTriple.slice(dash)}` : hostTriple;
}

export function cmakeOsxArchForTriple(triple) {
  if (!triple) return null;
  if (triple.startsWith('aarch64-')) return 'arm64';
  if (triple.startsWith('x86_64-')) return 'x86_64';
  return null;
}

export function buildCmakeConfigureArgs({
  platform = process.platform,
  targetTriple = '',
  osxDeploymentTarget = MACOS_DEPLOYMENT_TARGET,
  osxArch = null,
  buildDir = 'build-app',
} = {}) {
  const args = [
    '-B',
    buildDir,
    '-DCMAKE_BUILD_TYPE=Release',
    '-DMALGRIND_DEFAULT_AGENT_DIR=',
  ];
  const isMac = platform === 'darwin' || targetTriple.includes('apple-darwin');
  if (isMac) {
    args.push(`-DCMAKE_OSX_DEPLOYMENT_TARGET=${osxDeploymentTarget}`);
    const resolvedArch = osxArch || cmakeOsxArchForTriple(targetTriple);
    if (resolvedArch) {
      args.push(`-DCMAKE_OSX_ARCHITECTURES=${resolvedArch}`);
    }
  }
  return args;
}

export function buildCmakeBuildArgs({ buildDir = 'build-app', target = 'malgrind-cli' } = {}) {
  return ['--build', buildDir, '--target', target, '--config', 'Release', '-j'];
}

export function findBuiltSidecar(repo, exists = existsSync) {
  const hostDir = join(repo, 'build-app', 'host');
  const candidates = [
    join(hostDir, 'Release', 'malgrind-cli.exe'),
    join(hostDir, 'malgrind-cli.exe'),
    join(hostDir, 'Release', 'malgrind-cli'),
    join(hostDir, 'malgrind-cli'),
  ];
  for (const candidate of candidates) {
    if (exists(candidate)) return candidate;
  }
  throw new Error(`Built sidecar binary not found; searched: ${candidates.join(', ')}`);
}

export function main() {
  const app = join(dirname(fileURLToPath(import.meta.url)), '..');
  const repo = join(app, '..');
  const run = (cmd, args, cwd = repo) => execFileSync(cmd, args, { cwd, stdio: 'inherit' });

  const hostTriple = execFileSync('rustc', ['--print', 'host-tuple']).toString().trim();
  const targetOpts = parseTargetOptions();
  const triple = resolveTargetTriple(hostTriple, targetOpts);

  // A separate build tree for the package: no repository path baked into the binary as the agent directory
  // (it finds the app's resources next to itself at run time).
  run('cmake', buildCmakeConfigureArgs({ platform: process.platform, targetTriple: triple }));
  run('cmake', buildCmakeBuildArgs());

  const src = findBuiltSidecar(repo);
  const name = sidecarBinaryName(triple);
  const dest = join(app, 'src-tauri', 'binaries');
  mkdirSync(dest, { recursive: true });
  copyFileSync(src, join(dest, name));
  console.log(`sidecar: binaries/${name}`);
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  main();
}
