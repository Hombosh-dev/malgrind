<script lang="ts">
  import { onMount } from 'svelte';
  import { isProbeDeviceId } from './lib/format';
  import { startSidecar, type Sidecar, type SidecarExit } from './lib/sidecar';
  import { installMenu } from './lib/menu';
  import type { Hello, ProjectMeta, RunMeta } from './lib/types';
  import RemoveAgent from './components/RemoveAgent.svelte';
  import Diff from './screens/Diff.svelte';
  import NewProject from './screens/NewProject.svelte';
  import Profile from './screens/Profile.svelte';
  import Project from './screens/Project.svelte';
  import Run from './screens/Run.svelte';
  import Start from './screens/Start.svelte';

  // Where the user is. A run remembers the project it was opened from, so "close" goes back to it.
  type Route =
    | { name: 'start' }
    | { name: 'newproject' }
    | { name: 'project'; id: string }
    | { name: 'profile'; project: ProjectMeta }
    | { name: 'run'; run: RunMeta; live: boolean }
    | { name: 'diff'; a: RunMeta; b: RunMeta; back: Route };

  let sidecar = $state<Sidecar | null>(null);
  let hello = $state<Hello | null>(null);
  let fatal = $state('');
  let crashed = $state<SidecarExit | null>(null);
  let restarting = $state(false);
  let route = $state<Route>({ name: 'start' });
  let removingDevice = $state<string | null>(null);

  let offExit: (() => void) | null = null;
  let menuInstalled = false;

  // `recording`: attached or built just now; otherwise opened from the history
  const show = (run: RunMeta, recording: boolean) => (route = { name: 'run', run, live: recording });
  const home = (run?: RunMeta): Route => (run?.project_id ? { name: 'project', id: run.project_id } : { name: 'start' });

  async function boot() {
    restarting = true;
    fatal = '';
    crashed = null;
    removingDevice = null;
    offExit?.();
    offExit = null;
    sidecar = null;
    hello = null;
    try {
      const sc = await startSidecar();
      offExit = sc.onExit((info) => {
        if (sidecar === sc) crashed = info;
      });
      sidecar = sc;
      hello = await sc.call<Hello>('hello');
      if (!menuInstalled) {
        menuInstalled = true;
        await installMenu({
          // a run being recorded (or shown) is closed first: the engine refuses a new run while one is live
          newProject: async () => {
            if (route.name === 'newproject') return;
            await sidecar?.call('stop').catch(() => {});
            route = { name: 'newproject' };
          },
          stop: () => {
            if (route.name !== 'run') return;
            const back = home(route.run);
            sidecar?.call('stop').finally(() => (route = back));
          },
          removeAgent: () =>
            (removingDevice =
              route.name === 'run' && route.live && !isProbeDeviceId(route.run.device_id)
                ? (route.run.device_id || route.run.port || '')
                : ''), // '' = the dialog picks the device
        });
      }
    } catch (e) {
      fatal = String(e instanceof Error ? e.message : e);
    } finally {
      restarting = false;
    }
  }

  function restart() {
    if (restarting) return;
    route = { name: 'start' };
    void boot();
  }

  onMount(() => {
    void boot();
    return () => offExit?.();
  });
</script>

{#if crashed && !fatal}
  <div class="crash-banner" role="alert">
    <div class="crash-head">
      <div>
        <strong>Engine stopped unexpectedly</strong>
        {#if crashed.code !== null}<span class="muted"> (code {crashed.code})</span>{/if}
        {#if crashed.error}<span class="muted"> — {crashed.error}</span>{/if}
      </div>
      <button class="btn small" type="button" disabled={restarting} onclick={restart}>
        {restarting ? 'Restarting...' : 'Restart'}
      </button>
    </div>
    {#if crashed.stderr}
      <pre class="crash-stderr">{crashed.stderr}</pre>
    {/if}
  </div>
{/if}

{#if fatal}
  <main class="fatal">
    <h1>malgrind could not start its engine</h1>
    <pre class="fatal-detail">{fatal}</pre>
    <button class="btn" type="button" disabled={restarting} onclick={restart}>
      {restarting ? 'Restarting...' : 'Restart'}
    </button>
  </main>
{:else if !sidecar || !hello}
  <main class="fatal"><p class="muted">Starting...</p></main>
{:else if route.name === 'start'}
  <Start
    {sidecar}
    onNewProject={() => (route = { name: 'newproject' })}
    onProject={(id) => (route = { name: 'project', id })}
    onRun={(run) => show(run, false)}
    onCompare={(a, b) => (route = { name: 'diff', a, b, back: { name: 'start' } })}
  />
{:else if route.name === 'newproject'}
  <NewProject {sidecar} onCancel={() => (route = { name: 'start' })} onCreated={(project) => (route = { name: 'project', id: project.id })} />
{:else if route.name === 'project'}
  {@const projectId = route.id}
  {#key projectId}
    <Project
      {sidecar}
      id={projectId}
      onBack={() => (route = { name: 'start' })}
      onProfile={(project) => (route = { name: 'profile', project })}
      onRun={(run) => show(run, false)}
      onCompare={(a, b) => (route = { name: 'diff', a, b, back: { name: 'project', id: projectId } })}
    />
  {/key}
{:else if route.name === 'profile'}
  {@const project = route.project}
  <Profile {sidecar} {project} onBack={() => (route = { name: 'project', id: project.id })} onRun={show} />
{:else if route.name === 'diff'}
  {@const back = route.back}
  {#key `${route.a.id}|${route.b.id}`}
    <Diff {sidecar} a={route.a} b={route.b} onBack={() => (route = back)} />
  {/key}
{:else}
  {#key route.run.id}
    <Run
      {sidecar}
      run={route.run}
      live={route.live}
      onClose={() => (route = home(route.name === 'run' ? route.run : undefined))}
      onRemoveAgent={(device) => (removingDevice = device)}
    />
  {/key}
{/if}

{#if sidecar && removingDevice !== null}
  <RemoveAgent
    {sidecar}
    device={removingDevice}
    onCancel={() => (removingDevice = null)}
    onDone={() => ((removingDevice = null), (route = { name: 'start' }))}
  />
{/if}

<style>
  .fatal { padding: 48px 24px; text-align: center; display: flex; flex-direction: column; align-items: center; gap: 14px; }
  .fatal-detail {
    max-width: 640px;
    width: 100%;
    margin: 0;
    padding: 12px 14px;
    text-align: left;
    font: 12px/1.45 var(--mono);
    color: var(--muted);
    background: var(--panel);
    border: 1px solid var(--line);
    border-radius: 8px;
    white-space: pre-wrap;
    word-break: break-word;
    max-height: 220px;
    overflow: auto;
  }
  .crash-banner {
    padding: 10px 18px;
    background: color-mix(in srgb, var(--danger) 14%, var(--panel));
    border-bottom: 1px solid var(--danger);
    display: flex;
    flex-direction: column;
    gap: 8px;
  }
  .crash-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: 12px;
    font-size: 13px;
    color: var(--danger);
  }
  .crash-stderr {
    margin: 0;
    padding: 8px 10px;
    font: 12px/1.4 var(--mono);
    color: var(--fg);
    background: var(--bg);
    border: 1px solid var(--line);
    border-radius: 6px;
    white-space: pre-wrap;
    word-break: break-word;
    max-height: 160px;
    overflow: auto;
  }
</style>
