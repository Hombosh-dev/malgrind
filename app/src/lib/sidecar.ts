// The client of `malgrind-cli serve`: one JSON object per line on stdin/stdout (protocol: host/src/serve.hpp).
import { resolveResource } from '@tauri-apps/api/path';
import { Command } from '@tauri-apps/plugin-shell';

export const MAX_STDERR_CHARS = 8192;

export interface SidecarExit {
  code: number | null;
  stderr: string;
  error?: string;
  message: string;
}

export interface Transport {
  write(line: string): Promise<void>;
  // Whatever the sidecar printed: whole lines, or arbitrary pieces of them; the client does the framing.
  onData(cb: (chunk: string) => void): void;
  onStderr?(cb: (chunk: string) => void): void;
  onExit(cb: (code: number | null, error?: string) => void): void;
}

export interface SpawnableCommand {
  stdout: { on(event: 'data', cb: (chunk: string) => void): unknown };
  stderr: { on(event: 'data', cb: (chunk: string) => void): unknown };
  on(event: 'close', cb: (payload: { code: number | null; signal?: number | null }) => void): unknown;
  on(event: 'error', cb: (error: string) => void): unknown;
  spawn(): Promise<{ write(data: string): Promise<void> }>;
}

interface Pending {
  resolve(value: unknown): void;
  reject(error: Error): void;
}

function appendBounded(buf: string, chunk: string, limit = MAX_STDERR_CHARS): string {
  if (!chunk) return buf;
  const next = buf + chunk;
  return next.length > limit ? next.slice(-limit) : next;
}

function endsWithClosingBrace(text: string): boolean {
  for (let i = text.length - 1; i >= 0; i -= 1) {
    const ch = text.charCodeAt(i);
    if (ch === 32 || ch === 9 || ch === 10 || ch === 13) continue;
    return ch === 125; // '}'
  }
  return false;
}

export class Sidecar {
  #nextId = 1;
  #pending = new Map<number, Pending>();
  #listeners = new Map<string, Set<(event: any) => void>>();
  #exitListeners = new Set<(info: SidecarExit) => void>();
  #buffer = '';
  #stderr = '';
  #exitInfo: SidecarExit | null = null;

  constructor(private readonly transport: Transport) {
    transport.onStderr?.((chunk) => this.#appendStderr(chunk));
    transport.onData((chunk) => this.#feed(chunk));
    transport.onExit((code, error) => this.#exit(code, error));
  }

  call<T = unknown>(cmd: string, args: Record<string, unknown> = {}): Promise<T> {
    if (this.#exitInfo) return Promise.reject(new Error(this.#exitInfo.message));
    const id = this.#nextId++;
    return new Promise<T>((resolve, reject) => {
      this.#pending.set(id, { resolve: resolve as (v: unknown) => void, reject });
      this.transport.write(JSON.stringify({ ...args, id, cmd })).catch((e) => {
        this.#pending.delete(id);
        reject(e instanceof Error ? e : new Error(String(e)));
      });
    });
  }

  // Subscribes to events such as `build`, `target`, `notice`, `ended`; returns the unsubscribe function.
  on(event: string, cb: (event: any) => void): () => void {
    const set = this.#listeners.get(event) ?? new Set();
    set.add(cb);
    this.#listeners.set(event, set);
    return () => set.delete(cb);
  }

  // Subscribes to sidecar exit/crash; if already exited, invokes `cb` immediately.
  onExit(cb: (info: SidecarExit) => void): () => void {
    this.#exitListeners.add(cb);
    if (this.#exitInfo) cb(this.#exitInfo);
    return () => this.#exitListeners.delete(cb);
  }

  #appendStderr(chunk: string) {
    this.#stderr = appendBounded(this.#stderr, chunk);
  }

  #feed(chunk: string) {
    if (!chunk) return;
    const searchFrom = this.#buffer.length;
    this.#buffer += chunk;
    let nl = this.#buffer.indexOf('\n', searchFrom);
    if (nl >= 0) {
      let lineStart = 0;
      while (nl >= 0) {
        this.#dispatch(this.#buffer.slice(lineStart, nl));
        lineStart = nl + 1;
        nl = this.#buffer.indexOf('\n', lineStart);
      }
      this.#buffer = this.#buffer.slice(lineStart);
    }
    // The plugin may hand over a whole line without its newline; a complete JSON object is never a prefix of another.
    if (endsWithClosingBrace(this.#buffer) && this.#dispatch(this.#buffer)) this.#buffer = '';
  }

  #dispatch(line: string): boolean {
    let msg: any;
    try {
      msg = JSON.parse(line);
    } catch {
      return false; // not JSON: a stray log line, or an incomplete one
    }
    if (typeof msg !== 'object' || msg === null) return false;
    if (typeof msg.event === 'string') {
      this.#listeners.get(msg.event)?.forEach((cb) => cb(msg));
    } else if (typeof msg.id === 'number') {
      const pending = this.#pending.get(msg.id);
      this.#pending.delete(msg.id);
      if (msg.ok) pending?.resolve(msg.result);
      else pending?.reject(new Error(msg.error ?? 'unknown error'));
    }
    return true;
  }

  #exit(code: number | null, error?: string) {
    if (this.#exitInfo) return;
    const stderr = this.#stderr.trim();
    let base = code !== null ? `sidecar exited (code ${code})` : 'sidecar exited';
    if (error) base += `: ${error}`;
    const message = stderr ? `${base}\n${stderr}` : base;
    const info: SidecarExit = { code, stderr, ...(error ? { error } : {}), message };
    this.#exitInfo = info;
    for (const p of this.#pending.values()) p.reject(new Error(message));
    this.#pending.clear();
    for (const cb of this.#exitListeners) cb(info);
  }
}

// Attaches all listeners before `spawn()` so immediate stderr/stdout/exit events cannot be lost.
export async function spawnSidecar(command: SpawnableCommand): Promise<Sidecar> {
  let child: { write(data: string): Promise<void> } | null = null;
  let dataCb: ((chunk: string) => void) | null = null;
  let stderrCb: ((chunk: string) => void) | null = null;
  let exitCb: ((code: number | null, error?: string) => void) | null = null;
  const queuedStdout: string[] = [];
  let queuedStderr = '';
  let earlyExit: { code: number | null; error?: string } | null = null;

  const fireExit = (code: number | null, error?: string) => {
    if (earlyExit) return;
    earlyExit = { code, error };
    exitCb?.(code, error);
  };

  command.stdout.on('data', (chunk) => {
    if (dataCb) dataCb(chunk);
    else queuedStdout.push(chunk);
  });
  command.stderr.on('data', (line) => {
    console.warn('[malgrind-cli]', line);
    const text = line.endsWith('\n') ? line : `${line}\n`;
    if (stderrCb) stderrCb(text);
    else queuedStderr = appendBounded(queuedStderr, text);
  });
  command.on('close', ({ code }) => fireExit(code));
  command.on('error', (error) => {
    console.error('[malgrind-cli]', error);
    fireExit(null, String(error));
  });

  child = await command.spawn();

  return new Sidecar({
    write: (line) => {
      if (!child) return Promise.reject(new Error('sidecar not started'));
      return child.write(line + '\n');
    },
    onData: (cb) => {
      dataCb = cb;
      for (const chunk of queuedStdout.splice(0)) cb(chunk);
    },
    onStderr: (cb) => {
      stderrCb = cb;
      if (queuedStderr) {
        const chunk = queuedStderr;
        queuedStderr = '';
        cb(chunk);
      }
    },
    onExit: (cb) => {
      exitCb = cb;
      if (earlyExit) cb(earlyExit.code, earlyExit.error);
    },
  });
}

// Spawns the bundled sidecar. The agent sources travel with the app as a resource.
export async function startSidecar(): Promise<Sidecar> {
  const agentDir = await resolveResource('agent-src');
  const command = Command.sidecar('binaries/malgrind-cli', ['serve', '--agent-dir', agentDir]);
  return spawnSidecar(command);
}
