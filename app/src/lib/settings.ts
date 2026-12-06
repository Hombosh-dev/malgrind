// Small pure helpers of the run settings panel (the engine checks every value; this is for instant feedback).
import type { RunSettings } from './types';

export const defaultRate = 997;

export const supportedBauds = [
  9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 1500000, 2000000,
] as const;

// Settings that change nothing: every field empty, 0, or -1 (for pins).
export function emptySettings(): RunSettings {
  return {
    env: '',
    extra_args: '',
    build_flags: '',
    rate_hz: 0,
    check_memory: false,
    elf: '',
    build_command: '',
    upload_command: '',
    target_cfg: '',
    telemetry_transport: '',
    telemetry_baud: 0,
    telemetry_tx_pin: -1,
    telemetry_rx_pin: -1,
    telemetry_device: '',
  };
}

// A message when a serial baud rate is unsupported, else null. 0 means "use the default".
export function baudProblem(baud: number, allowed: readonly number[] = supportedBauds): string | null {
  if (Number.isNaN(baud) || !Number.isInteger(baud)) return 'The baud rate must be a whole number.';
  if (baud !== 0 && !allowed.includes(baud)) return 'Choose a supported baud rate.';
  return null;
}

// Parses a GPIO pin field: empty -> -1 (default), integer -> number, anything else -> NaN.
export function parsePin(text: string): number {
  const t = text.trim();
  if (t === '') return -1;
  return /^-?\d+$/.test(t) ? Number(t) : NaN;
}

// A message when a GPIO pin number is out of range, else null. -1 means "use the default".
export function gpioPinProblem(pin: number, maxGpio: number): string | null {
  if (Number.isNaN(pin) || !Number.isInteger(pin)) return 'GPIO pin must be a whole number (or blank for default).';
  if (pin === -1) return null;
  if (pin < 0 || (maxGpio >= 0 && pin > maxGpio)) {
    return maxGpio >= 0 ? `GPIO pin must be between 0 and ${maxGpio}.` : 'GPIO pin must be non-negative.';
  }
  return null;
}

// A message when the OpenOCD target config path is invalid, else null. Mirrors sanitize_target_cfg (host/src/settings.cpp).
export function targetCfgProblem(targetCfg: string): string | null {
  if (targetCfg === '') return null;
  for (let i = 0; i < targetCfg.length; i++) {
    const code = targetCfg.charCodeAt(i);
    if (code < 0x20 || code === 0x7f) return 'Target config must not contain control characters.';
  }
  const trimmed = targetCfg.trim();
  if (trimmed === '') return 'Target config must not be blank.';
  if (trimmed.startsWith('-')) return 'Target config must not start with "-".';
  if (trimmed.startsWith('/') || trimmed.startsWith('\\') || /^[A-Za-z]:/.test(trimmed)) {
    return 'Target config must be a relative path.';
  }
  if (trimmed.split(/[\\/]/).some((seg) => seg === '..')) {
    return 'Target config must not contain ".." path segments.';
  }
  return null;
}

// The value of the rate field as a number: a whole number from the field, 0 for "use the default" (an empty field).
// NaN for text that is not a number, so the panel can say so.
export function parseRate(text: string): number {
  const t = text.trim();
  if (t === '') return 0;
  return /^\d+$/.test(t) ? Number(t) : NaN;
}

// A message when the rate cannot be right, else null. The limits are the engine's (host/src/settings.hpp).
export function rateProblem(rate: number): string | null {
  if (Number.isNaN(rate)) return 'The rate must be a whole number.';
  if (rate !== 0 && (rate < 10 || rate > 5000)) return 'The rate must be between 10 and 5000 Hz.';
  return null;
}

// Whether the user typed their own command lines (they replace the detected ones).
export function hasOverrides(s: Pick<RunSettings, 'build_command' | 'upload_command'>): boolean {
  return s.build_command.trim() !== '' || s.upload_command.trim() !== '';
}

// What differs from the detected values, for a short "you changed: ..." line. Order follows the panel.
export function changes(s: RunSettings, detected: RunSettings): string[] {
  const out: string[] = [];
  if (s.env && s.env !== detected.env) out.push('environment');
  if ((s.target_cfg ?? '').trim() && (s.target_cfg ?? '').trim() !== (detected.target_cfg ?? '').trim()) {
    out.push('target config');
  }
  if (s.rate_hz && s.rate_hz !== (detected.rate_hz || defaultRate)) out.push('sampling rate');
  if ((s.telemetry_transport ?? '') && s.telemetry_transport !== (detected.telemetry_transport ?? '')) {
    out.push('telemetry transport');
  }
  if ((s.telemetry_baud ?? 0) && s.telemetry_baud !== (detected.telemetry_baud ?? 0)) {
    out.push('telemetry baud');
  }
  if ((s.telemetry_tx_pin ?? -1) >= 0 || (s.telemetry_rx_pin ?? -1) >= 0) {
    out.push('telemetry pins');
  }
  if ((s.telemetry_device ?? '').trim()) {
    out.push('telemetry port');
  }
  if (s.elf && s.elf !== detected.elf) out.push('firmware ELF');
  if (s.extra_args.trim()) out.push('extra arguments');
  if (s.build_flags.trim()) out.push('build flags');
  if (!!s.check_memory !== !!detected.check_memory) out.push('memory checks');
  if (s.build_command.trim()) out.push('build command');
  if (s.upload_command.trim()) out.push('upload command');
  return out;
}
