<script lang="ts">
  import { open } from '@tauri-apps/plugin-dialog';
  import { onMount, untrack } from 'svelte';
  import { defaultRunName } from '../lib/format';
  import {
    baudProblem,
    changes,
    defaultRate,
    emptySettings,
    gpioPinProblem,
    hasOverrides,
    parsePin,
    parseRate,
    rateProblem,
    supportedBauds,
    targetCfgProblem,
  } from '../lib/settings';
  import type { Sidecar } from '../lib/sidecar';
  import type { Device, ProbeTargetOption, ProjectMeta, RunPlan, RunSettings } from '../lib/types';

  interface Props {
    sidecar: Sidecar;
    project: ProjectMeta;
    device: string;
    mode: 'attach' | 'new_run' | 'no_flash';
    boardLine: string; // "Silicon Labs CP210x | USB 3-3", for the sentence that names the board
    serialDevices?: Device[];
    busy?: boolean;
    onStart(args: { projectName: string; runName: string; settings: RunSettings }): void;
    onCancel(): void;
  }
  let { sidecar, project, device, mode, boardLine, serialDevices = [], busy = false, onStart, onCancel }: Props = $props();

  // The panel is shown before every run: it starts from what the project used last time (else what was detected) and every
  // field can be changed. What it sends is stored with the run.
  let plan = $state<RunPlan | null>(null);
  let loadError = $state('');
  let projectName = $state(untrack(() => project.name));
  let runName = $state(untrack(() => defaultRunName(project.name)));
  let env = $state('');
  let rateText = $state('');
  let checkMemory = $state(false);
  let elf = $state('');
  let elfHint = $state('');
  let targetCfg = $state('');
  let telemetryTransport = $state('');
  let telemetryBaud = $state(0);
  let telemetryTxPinText = $state('');
  let telemetryRxPinText = $state('');
  let telemetryDevice = $state('');
  let probeTargets = $state<ProbeTargetOption[]>([]);
  let probeRateHint = $state('');
  let probeNote = $state('');
  let extraArgs = $state('');
  let buildFlags = $state('');
  let buildCommand = $state(''); // empty: the detected command (typing one makes it an override)
  let uploadCommand = $state('');
  let autoBuild = $state(''); // the commands for the fields as they are now, when no override replaces them
  let autoUpload = $state('');
  let autoOpenOcd = $state('');
  let openocdPkg = $state('');
  let openocdIface = $state('');
  let envVars = $state<string[]>([]);
  let engineError = $state('');
  let warning = $state('');
  let asked = 0;

  const targetListId = 'probe-target-options';
  const detectedRate = $derived(plan?.detected.rate_hz || defaultRate);
  const rate = $derived(parseRate(rateText));
  const rateError = $derived(mode === 'new_run' ? rateProblem(rate) : null);
  const targetCfgError = $derived(mode === 'no_flash' ? targetCfgProblem(targetCfg) : null);
  const telemetryOptions = $derived(plan?.telemetry_options ?? []);
  const baudChoices = $derived(plan?.supported_bauds ?? [...supportedBauds]);
  const selectedTransport = $derived(
    telemetryOptions.find((opt) => opt.id === (telemetryTransport || plan?.detected.telemetry_transport || '')) ?? null
  );
  const txPin = $derived(parsePin(telemetryTxPinText));
  const rxPin = $derived(parsePin(telemetryRxPinText));
  const txPinError = $derived(
    mode === 'new_run' && selectedTransport?.supports_pins ? gpioPinProblem(txPin, selectedTransport.max_gpio) : null
  );
  const rxPinError = $derived(
    mode === 'new_run' && selectedTransport?.supports_pins ? gpioPinProblem(rxPin, selectedTransport.max_gpio) : null
  );
  const pinCollisionError = $derived(
    mode === 'new_run' &&
      selectedTransport?.supports_pins &&
      !txPinError &&
      !rxPinError &&
      txPin >= 0 &&
      rxPin >= 0 &&
      txPin === rxPin
      ? 'TX and RX pins must be different.'
      : null
  );
  const baudError = $derived(
    mode === 'attach' || (mode === 'new_run' && (selectedTransport?.supports_baud ?? true))
      ? baudProblem(telemetryBaud, baudChoices)
      : null
  );

  const targetCfgSetting = $derived.by(() => {
    if (mode !== 'no_flash') return '';
    if (targetCfgError) return targetCfg;
    const trimmed = targetCfg.trim();
    return trimmed === (plan?.detected.target_cfg ?? '') ? '' : trimmed;
  });

  const settings = $derived<RunSettings>({
    env: env === (plan?.detected.env ?? '') ? '' : env,
    extra_args: extraArgs,
    build_flags: buildFlags,
    rate_hz: mode === 'new_run' ? (Number.isNaN(rate) || rate === detectedRate ? 0 : rate) : 0, // the default is sent as "not set"
    check_memory: mode === 'new_run' && !!plan?.caps?.memcheck ? checkMemory : false,
    elf,
    build_command: buildCommand,
    upload_command: uploadCommand,
    target_cfg: targetCfgSetting,
    telemetry_transport:
      mode === 'new_run' && telemetryTransport !== (plan?.detected.telemetry_transport ?? '') ? telemetryTransport : '',
    telemetry_baud:
      mode === 'attach'
        ? telemetryBaud
        : mode === 'new_run' && (selectedTransport?.supports_baud ?? true)
          ? telemetryBaud === (plan?.detected.telemetry_baud ?? 0)
            ? 0
            : telemetryBaud
          : 0,
    telemetry_tx_pin:
      mode === 'new_run' && selectedTransport?.supports_pins && !Number.isNaN(txPin) ? txPin : -1,
    telemetry_rx_pin:
      mode === 'new_run' && selectedTransport?.supports_pins && !Number.isNaN(rxPin) ? rxPin : -1,
    telemetry_device: mode === 'new_run' ? telemetryDevice : '',
  });

  function fill(s: RunSettings, detected: RunSettings) {
    env = s.env || detected.env;
    rateText = String(s.rate_hz || detected.rate_hz || defaultRate);
    checkMemory = Boolean(s.check_memory ?? detected.check_memory);
    elf = s.elf;
    targetCfg = s.target_cfg || detected.target_cfg || '';
    telemetryTransport = s.telemetry_transport || detected.telemetry_transport || '';
    telemetryBaud = mode === 'attach' ? (s.telemetry_baud ?? 0) : (s.telemetry_baud || detected.telemetry_baud || 0);
    telemetryTxPinText = s.telemetry_tx_pin !== undefined && s.telemetry_tx_pin >= 0 ? String(s.telemetry_tx_pin) : '';
    telemetryRxPinText = s.telemetry_rx_pin !== undefined && s.telemetry_rx_pin >= 0 ? String(s.telemetry_rx_pin) : '';
    telemetryDevice = s.telemetry_device ?? '';
    extraArgs = s.extra_args;
    buildFlags = s.build_flags;
    buildCommand = s.build_command;
    uploadCommand = s.upload_command;
  }

  function applyProbePlan(answer: RunPlan) {
    probeTargets = answer.probe_targets ?? [];
    probeRateHint = answer.probe_rate_hint ?? '';
    probeNote = answer.note ?? '';
    elfHint = answer.elf_hint ?? '';
    autoOpenOcd = answer.commands?.openocd ?? '';
    openocdPkg = answer.commands?.package ?? answer.openocd?.package ?? '';
    openocdIface = answer.commands?.interface ?? answer.probe_config?.interface_desc ?? '';
  }

  onMount(async () => {
    try {
      plan = await sidecar.call<RunPlan>('run_plan', { project: project.id, device, mode });
      fill(plan.last ?? plan.detected, plan.detected);
      if (mode === 'attach' && !elf) elf = plan.detected.elf;
      if (mode === 'no_flash' && !elf && plan.detected.elf) elf = plan.detected.elf;
      elfHint = plan.elf_hint ?? '';
      if (mode === 'no_flash') applyProbePlan(plan);
      engineError = plan.error;
    } catch (e) {
      loadError = String(e instanceof Error ? e.message : e);
    }
  });

  // The commands follow the fields: the engine builds the preview with the same function the run uses.
  $effect(() => {
    if (!plan || mode === 'attach') return;
    const sent = settings;
    const timer = setTimeout(async () => {
      const mine = ++asked;
      try {
        const answer = await sidecar.call<RunPlan>('run_plan', { project: project.id, device, mode, settings: sent });
        if (mine !== asked) return; // an older answer
        engineError = answer.error;
        warning = answer.warning ?? '';
        envVars = answer.commands?.env ?? [];
        if (mode === 'no_flash') {
          applyProbePlan(answer);
        } else if (answer.commands) {
          if (!sent.build_command && answer.commands.build) autoBuild = answer.commands.build;
          if (!sent.upload_command && answer.commands.upload) autoUpload = answer.commands.upload;
        }
      } catch (e) {
        engineError = String(e instanceof Error ? e.message : e);
      }
    }, 250);
    return () => clearTimeout(timer);
  });

  async function chooseElf() {
    const picked = await open({ multiple: false, title: 'Firmware ELF (gives function names)', filters: [{ name: 'ELF', extensions: ['elf'] }] });
    if (typeof picked === 'string') elf = picked;
  }

  function reset() {
    if (!plan) return;
    fill(emptySettings(), plan.detected);
    if ((mode === 'attach' || mode === 'no_flash') && plan.detected.elf) elf = plan.detected.elf;
  }

  const changed = $derived(plan ? changes(settings, plan.detected) : []);
  const canStart = $derived(
    !!plan &&
      !busy &&
      !rateError &&
      !targetCfgError &&
      !baudError &&
      !txPinError &&
      !rxPinError &&
      !pinCollisionError &&
      !engineError &&
      runName.trim() !== '' &&
      projectName.trim() !== ''
  );

  const panelLabel = $derived(
    mode === 'attach' ? 'Attach settings' : mode === 'no_flash' ? 'Debug probe settings' : 'Run settings'
  );
  const heading = $derived(
    mode === 'attach'
      ? `Attach to ${boardLine}`
      : mode === 'no_flash'
        ? `Debug probe on ${boardLine}`
        : `Build & flash on ${boardLine}`
  );
  const startLabel = $derived(
    busy ? 'Starting...' : mode === 'attach' ? 'Attach' : mode === 'no_flash' ? 'Start probe' : 'Flash this board'
  );
</script>

<div class="panel" role="group" aria-label={panelLabel}>
  <h2>{heading}</h2>

  {#if loadError}
    <p class="error" role="alert">{loadError}</p>
    <div class="actions"><button class="btn ghost" onclick={onCancel}>Back</button></div>
  {:else if !plan}
    <p class="muted">Looking at the project...</p>
  {:else}
    <div class="grid">
      <label>Project name <input bind:value={projectName} aria-label="Project name" /></label>
      <label>Run name <input bind:value={runName} aria-label="Run name" /></label>

      {#if (mode === 'new_run' || (mode === 'no_flash' && (plan.envs?.length ?? 0) > 0))}
        <label>Environment
          <select bind:value={env}>{#each plan.envs ?? [] as e}<option>{e}</option>{/each}</select>
          <span class="hint">detected: {plan.detected.env}</span>
        </label>
      {/if}

      {#if mode === 'new_run'}
        <label>Sampling rate (Hz per core)
          <input bind:value={rateText} inputmode="numeric" aria-label="Sampling rate" aria-invalid={!!rateError} />
          <span class="hint" class:bad={!!rateError}>{rateError ?? `detected: ${detectedRate}. About 1.5 % of a core per 1000 Hz.`}</span>
        </label>
      {/if}

      {#if mode === 'attach'}
        <label>Baud rate
          <select bind:value={telemetryBaud} aria-label="Attach baud rate">
            <option value={0}>Auto (try default)</option>
            {#each baudChoices as b}
              <option value={b}>{b}</option>
            {/each}
          </select>
          <span class="hint" class:bad={!!baudError}>{baudError ?? 'Choose a custom baud rate if the target agent uses a non-default speed.'}</span>
        </label>
      {/if}

      {#if mode === 'new_run' && telemetryOptions.length > 0}
        <label>Telemetry transport
          <select bind:value={telemetryTransport} aria-label="Telemetry transport">
            {#each telemetryOptions as opt (opt.id)}
              <option value={opt.id}>{opt.label}</option>
            {/each}
          </select>
          {#if plan.detected.telemetry_transport}
            <span class="hint">detected: {plan.detected.telemetry_transport}</span>
          {/if}
        </label>

        {#if selectedTransport?.supports_baud ?? true}
          <label>Telemetry baud
            <select bind:value={telemetryBaud} aria-label="Telemetry baud">
              {#each baudChoices as b}
                <option value={b}>{b}</option>
              {/each}
            </select>
            <span class="hint" class:bad={!!baudError}>
              {baudError ?? (plan.detected.telemetry_baud ? `detected: ${plan.detected.telemetry_baud}` : 'Serial speed for telemetry frames.')}
            </span>
          </label>
        {/if}

        {#if selectedTransport?.supports_pins}
          <label>Telemetry TX GPIO
            <input
              bind:value={telemetryTxPinText}
              inputmode="numeric"
              placeholder="default"
              aria-label="Telemetry TX GPIO"
              aria-invalid={!!txPinError || !!pinCollisionError}
            />
            <span class="hint" class:bad={!!txPinError || !!pinCollisionError}>
              {txPinError ?? pinCollisionError ?? `Leave blank for default (0..${selectedTransport.max_gpio}).`}
            </span>
          </label>

          <label>Telemetry RX GPIO
            <input
              bind:value={telemetryRxPinText}
              inputmode="numeric"
              placeholder="default"
              aria-label="Telemetry RX GPIO"
              aria-invalid={!!rxPinError || !!pinCollisionError}
            />
            <span class="hint" class:bad={!!rxPinError || !!pinCollisionError}>
              {rxPinError ?? pinCollisionError ?? `Leave blank for default (0..${selectedTransport.max_gpio}).`}
            </span>
          </label>
        {/if}

        {#if serialDevices.length > 0}
          <label class="wide">Telemetry port
            <select bind:value={telemetryDevice} aria-label="Telemetry port">
              <option value="">Same as flash port</option>
              {#each serialDevices as d (d.id)}
                <option value={d.id}>{d.title || d.name} ({d.name})</option>
              {/each}
            </select>
            <span class="hint">Pick a second serial adapter when flashing on one port and reading telemetry from another.</span>
          </label>
        {/if}
      {/if}

      {#if mode === 'no_flash'}
        <label class="wide">OpenOCD target config
          <input
            bind:value={targetCfg}
            list={targetListId}
            placeholder={plan.detected.target_cfg || 'target/<chip>.cfg or board/<board>.cfg'}
            aria-label="OpenOCD target config"
            aria-invalid={!!targetCfgError}
          />
          <datalist id={targetListId}>
            {#each probeTargets as opt (opt.cfg)}
              <option value={opt.cfg}>{opt.label}</option>
            {/each}
          </datalist>
          <span class="hint" class:bad={!!targetCfgError}>
            {targetCfgError ??
              `${plan.detected.target_cfg ? `detected: ${plan.detected.target_cfg}. ` : ''}Choose from suggestions or type any OpenOCD target/*.cfg or board/*.cfg.`}
          </span>
        </label>
      {/if}

      <label class="wide">Firmware ELF (for function names)
        <span class="row">
          <input
            bind:value={elf}
            placeholder={mode === 'attach'
              ? 'found automatically'
              : mode === 'no_flash'
                ? (elfHint ? `found automatically: ${elfHint}` : 'optional: choose .elf for function names')
                : `found after the build: ${plan.elf_hint ?? ''}`}
            aria-label="Firmware ELF"
          />
          <button class="btn ghost small" onclick={chooseElf}>Choose...</button>
        </span>
      </label>

      {#if mode === 'new_run'}
        <label>Extra pio arguments <input bind:value={extraArgs} placeholder="--disable-auto-clean" aria-label="Extra pio arguments" /></label>
        <label>Extra build flags <input bind:value={buildFlags} placeholder="-DMY_FLAG=1" aria-label="Extra build flags" /></label>
      {/if}
      {#if mode === 'new_run' && !!plan?.caps?.memcheck}
        <div class="wide check-field">
          <label class="check-row">
            <input type="checkbox" bind:checked={checkMemory} />
            <span>Check memory errors (slower, more RAM)</span>
          </label>
          <span class="hint">Traces heap allocations and frees, and checks for heap corruption and stack overflows. Adds per-allocation overhead and extra target RAM.</span>
        </div>
      {/if}
    </div>

    {#if mode === 'no_flash'}
      {#if probeRateHint}
        <p class="hint probe-note"><b>Sampling:</b> {probeRateHint}</p>
      {/if}
      <p class="hint probe-note">{probeNote || 'No firmware will be modified or flashed. Profiles flat (depth-1) PCs via debug probe.'}</p>
      {#if autoOpenOcd || openocdPkg}
        <details class="advanced">
          <summary>Advanced: OpenOCD configuration</summary>
          {#if openocdPkg || openocdIface}
            <p class="hint">{[openocdPkg && `Package: ${openocdPkg}`, openocdIface && `Interface: ${openocdIface}`].filter(Boolean).join(' | ')}</p>
          {/if}
          {#if autoOpenOcd}
            <pre class="env">{autoOpenOcd}</pre>
          {/if}
        </details>
      {/if}
    {/if}

    {#if mode === 'new_run'}
      <details class="advanced">
        <summary>Advanced: the exact commands{hasOverrides({ build_command: buildCommand, upload_command: uploadCommand }) ? ' (edited)' : ''}</summary>
        <label>Build
          <textarea rows="2" spellcheck="false" aria-label="Build command" class:custom={!!buildCommand}
            value={buildCommand || autoBuild}
            oninput={(e) => (buildCommand = e.currentTarget.value === autoBuild ? '' : e.currentTarget.value)}></textarea>
          {#if buildCommand}<button class="link" onclick={() => (buildCommand = '')}>Use detected</button>{/if}
        </label>
        <label>Upload (after the backup)
          <textarea rows="2" spellcheck="false" aria-label="Upload command" class:custom={!!uploadCommand}
            value={uploadCommand || autoUpload}
            oninput={(e) => (uploadCommand = e.currentTarget.value === autoUpload ? '' : e.currentTarget.value)}></textarea>
          {#if uploadCommand}<button class="link" onclick={() => (uploadCommand = '')}>Use detected</button>{/if}
        </label>
        <p class="hint">No shell is used: the line is split into words and run as it is. These are also set for the run (they carry the agent):</p>
        <pre class="env">{envVars.join('\n')}</pre>
      </details>
    {/if}

    {#if engineError}<p class="error" role="alert">{engineError}</p>{/if}
    {#if warning}<p class="warning" role="status">{warning}</p>{/if}
    {#if changed.length > 0}<p class="hint">Changed from detected: {changed.join(', ')}.</p>{/if}
    {#if mode === 'new_run'}<p class="hint">The firmware on the board is saved first and can be restored.</p>{/if}

    <div class="actions">
      <button class="btn" disabled={!canStart} onclick={() => onStart({ projectName: projectName.trim(), runName: runName.trim(), settings })}>
        {startLabel}
      </button>
      <button class="btn ghost" disabled={busy} onclick={reset}>Reset to detected</button>
      <button class="btn ghost" disabled={busy} onclick={onCancel}>Cancel</button>
    </div>
  {/if}
</div>

<style>
  .panel { margin-top: 18px; padding: 16px 18px; border: 1.5px solid var(--accent); border-radius: 12px; background: color-mix(in srgb, var(--accent) 6%, var(--panel)); }
  h2 { margin: 0 0 12px; font-size: 15px; }
  .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(240px, 1fr)); gap: 12px 16px; }
  label { display: flex; flex-direction: column; gap: 4px; font-size: 12.5px; color: var(--muted); }
  .wide { grid-column: 1 / -1; }
  .row { display: flex; gap: 8px; }
  input, select, textarea { min-width: 0; padding: 7px 10px; font: 13px var(--mono); color: var(--fg); background: var(--bg); border: 1px solid var(--line); border-radius: 6px; }
  .row input { flex: 1; }
  input:focus, textarea:focus, select:focus { outline: none; border-color: var(--accent); }
  input[aria-invalid='true'] { border-color: var(--danger); }
  textarea { resize: vertical; width: 100%; }
  textarea.custom { border-color: var(--accent); }
  .hint { font: 12px var(--font); color: var(--muted); }
  .probe-note { margin: 10px 0 0; }
  .hint.bad, .error { color: var(--danger); }
  .check-field { display: flex; flex-direction: column; gap: 4px; }
  .check-row { flex-direction: row; align-items: center; gap: 8px; color: var(--fg); font-size: 13px; cursor: pointer; }
  .check-row input[type='checkbox'] { width: auto; margin: 0; padding: 0; accent-color: var(--accent); cursor: pointer; }
  .warning { margin: 10px 0 0; color: var(--accent); font-size: 13px; }
  .advanced { margin-top: 14px; }
  .advanced summary { cursor: pointer; color: var(--muted); font-size: 13px; }
  .advanced label { margin-top: 10px; }
  .env { margin: 0; padding: 8px 10px; font: 11.5px var(--mono); color: var(--muted); background: var(--bg); border-radius: 6px; white-space: pre-wrap; word-break: break-all; }
  .link { align-self: flex-start; background: none; border: 0; padding: 0; color: var(--accent); font-size: 12px; text-decoration: underline; }
  .actions { display: flex; gap: 10px; margin-top: 14px; }
  .error { white-space: pre-wrap; margin: 10px 0 0; }
</style>
