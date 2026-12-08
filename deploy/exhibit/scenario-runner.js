'use strict';

const fs = require('node:fs/promises');
const path = require('node:path');
const { spawn, execFile } = require('node:child_process');
const { promisify } = require('node:util');
const net = require('node:net');
const crypto = require('node:crypto');
const { createInterface } = require('node:readline');
const { setTimeout: delay } = require('node:timers/promises');
const { asset, scenarios } = require('./scenarios');
const { prepareFolderScenarios } = require('./folder-scenarios');

const runFile = promisify(execFile);

function monitor(exe, args, options) {
  const child = spawn(exe, args, { detached: true, windowsHide: true, ...options });
  const state = { child, done: false, ready: false, closed: false, inhibit: 0, replay: 0, lines: 0 };
  child.once('error', () => { state.done = true; });
  child.once('exit', () => { state.done = true; });
  for (const stream of [child.stdout, child.stderr].filter(Boolean)) {
    createInterface({ input: stream }).on('line', line => {
      console.log(line);
      state.lines++;
      const session = /^\[radar\] session=(\d+) begin /.exec(line);
      if (session) state.radarSession = Number(session[1]);
      const aligned = /^\[preplay\] aligned (\d+) (\d+) (OPEN|CLOSED)$/.exec(line);
      if (aligned) state.aligned = aligned.slice(1).join(' ');
      const pressed = /^\[preplay\] pressed (\d+) (\d+) (OPEN|CLOSED)$/.exec(line);
      if (pressed) state.pressed = pressed.slice(1).join(' ');
      const handoff = /^\[preplay\] handoff (\d+) (\d+) (\d+)$/.exec(line);
      if (handoff && state.shutdown) state.handoff = handoff.slice(1).join(' ');
      const release = /^\[preplay\] released (\d+) (OPEN|CLOSED|UNKNOWN)$/.exec(line);
      if (release) state.lastRelease = { session: Number(release[1]), endpoint: release[2] };
      if (line === '[exhibit-launcher] motion_ready=1') state.ready = true;
      if (line === '[exhibit-launcher] motion_ready=0') state.ready = false;
      if (line.startsWith('[model] STATUS ')) {
        state.closed = /\bstate=CLOSED active=0\b/.test(line) && /\bstop=0 fault=0\b/.test(line);
      }
      if (line.startsWith('[model] disconnected')) {
        state.ready = state.closed = false;
        if (state.used) state.deviceLost = true;
      }
      if (/^Connected to 127\.0\.0\.1:29172\b/.test(line)) state.radarConnected = true;
      if (/^\[radar\] session=\d+ end /.test(line)) state.radarConnected = false;
      if (line === '[exhibit-launcher] shutdown requested') state.shutdown = state.lines;
      if (line.startsWith('[model] INHIBIT confirmed id=')) state.inhibit = state.lines;
      if (line === '[initial-sync] ready for next replay') state.replay = state.lines;
    });
  }
  return state;
}

async function portReleased(port) {
  const probe = () => new Promise((resolve, reject) => {
    const socket = net.createConnection({ host: '127.0.0.1', port });
    socket.once('connect', () => {
      socket.destroy();
      reject(Error('Backend WebSocket port is still occupied.'));
    });
    socket.once('error', error => {
      if (error.code === 'ECONNREFUSED') resolve();
      else reject(Error('Cannot confirm WebSocket port access: ' + error.code, { cause: error }));
    });
    socket.setTimeout(1500, () => {
      socket.destroy();
      reject(Error('Timed out checking the Backend WebSocket port.'));
    });
  });
  try {
    await probe();
  } catch (error) {
    if (error.cause?.code !== 'EFAULT' || error.cause.syscall !== 'connect') throw error;
    await delay(100);
    await probe();
  }
}

async function serialReleased(com) {
  try {
    await runFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command',
      "$ErrorActionPreference='Stop'; $p=[IO.Ports.SerialPort]::new('" + com +
      "'); try { $p.DtrEnable=$false; $p.RtsEnable=$false; $p.Open() } finally { $p.Dispose() }"],
    { windowsHide: true, timeout: 5000 });
  } catch { throw Error('Cannot confirm exclusive access to the selected COM port.'); }
}

async function selectCom(configured) {
  if (configured) {
    if (!/^COM[1-9][0-9]{0,4}$/i.test(configured)) throw Error('Invalid COM port.');
    return configured.toUpperCase();
  }
  const { stdout } = await runFile('powershell.exe', ['-NoProfile', '-NonInteractive', '-Command',
    "Get-CimInstance Win32_SerialPort | Where-Object { $_.PNPDeviceID -match 'VID_10C4' } | ForEach-Object DeviceID"],
  { windowsHide: true, timeout: 5000 });
  const devices = stdout.trim().split(/\s+/).filter(name => /^COM[1-9][0-9]{0,4}$/.test(name));
  if (devices.length !== 1) throw Error('Set comPort in config.local.json to the ESP32 COM port shown in Device Manager.');
  return devices[0];
}

async function stopBackend(state, timeout = 8000, handoff = false) {
  if (state.done) throw Error('Backend exited before an orderly shutdown could be verified.');
  const before = state.lines;
  if (handoff) await fs.writeFile(state.stopFile + '.handoff', '', { flag: 'wx' });
  await fs.writeFile(state.stopFile, '', { flag: 'wx' });
  const deadline = Date.now() + timeout;
  while (!(state.done && state.child.stderr.readableEnded) && Date.now() < deadline) await delay(100);
  if (!state.done || !(state.shutdown > before && state.inhibit > state.shutdown)) {
    throw Error('Backend shutdown or its new INHIBIT response was not confirmed. Disconnect servo power before recovery.');
  }
  await fs.unlink(state.stopFile);
  if (handoff) await fs.unlink(state.stopFile + '.handoff');
  await fs.rm(state.stopFile + '.transition', { force: true });
  await fs.rm(state.stopFile + '.stage', { force: true });
}

function preparation(backend, scenario, state) {
  if (!scenario || state.phase === 'cutting') return 'wait';
  if (!backend) return 'start';
  if (backend.done || backend.deviceLost) return 'wait';
  const freshInhibit = backend.inhibit > backend.approvedAt;
  if (backend.profile !== scenario.profile) return !backend.used || freshInhibit ? 'replace' : 'wait';
  if (state.count === 1 && state.phase === 'waiting' && backend.radarConnected &&
      backend.ready && backend.closed && (!backend.used || (freshInhibit && backend.replay > backend.inhibit))) {
    return 'approve';
  }
  return 'wait';
}

function stageApproved(backend, state, epoch, target, virtualConfirmation, virtual) {
  const selection = [backend.radarSession, epoch, target].join(' ');
  return backend.ready && !backend.done && !backend.deviceLost && backend.radarConnected &&
    state.count === 1 && state.phase === 'waiting' && state.epoch === epoch && state.selectionEpoch === epoch &&
    backend.aligned === selection && (virtual ? virtualConfirmation === epoch : backend.pressed === selection);
}

function explicitTransition(previous, current) {
  return !!current.selected && current.selectionEpoch === current.epoch &&
    BigInt(current.epoch) > BigInt(previous) && ['waiting', 'cutting'].includes(current.phase);
}

async function requestWithRetry(route, method, send, log = console.warn) {
  const signal = AbortSignal.timeout(700);
  const backoff = [25, 50, 100, 200];
  const safeToRepeat = method === 'GET' || route.startsWith('renew/');
  for (let attempt = 0; ; ++attempt) {
    signal.throwIfAborted();
    try {
      return await send(signal);
    } catch (error) {
      const cause = error.cause;
      const code = cause?.code;
      const retryable = (code === 'EFAULT' && (safeToRepeat || cause.syscall === 'connect')) ||
        (safeToRepeat && (code === 'UND_ERR_SOCKET' || code === 'ECONNRESET'));
      if (signal.aborted || attempt >= backoff.length || !retryable) throw error;
      log('[exhibit] ' + code + ' on ' + method + ' ' + route + ', retry ' + (attempt + 1));
      await delay(backoff[attempt], undefined, { signal });
    }
  }
}

async function replaceFollowLease(pending, target, deadline, rename = fs.rename, platform = process.platform) {
  const backoff = [10, 20, 40];
  for (let attempt = 0; ; ++attempt) {
    if (Date.now() >= deadline) throw Error('Replay approval expired before the lease could be published.');
    try {
      await rename(pending, target);
      return;
    } catch (error) {
      // A Windows reader without FILE_SHARE_DELETE can briefly prevent replacement.
      const wait = backoff[attempt];
      if (platform !== 'win32' || error.code !== 'EPERM' || wait === undefined ||
          Date.now() + wait >= deadline) throw error;
      await delay(wait);
    }
  }
}

async function main(root, { virtual = false, virtualReplay = virtual, measuredDoorFollow = false, preplay = false, buttonInput = process.stdin } = {}) {
  if (preplay && (!measuredDoorFollow || (virtual && !virtualReplay)))
    throw Error('Preplay requires managed measured door follow.');
  const starts = preplay ? JSON.parse(await fs.readFile(path.join(root, 'scene-starts.json'), 'utf8')) : null;
  if (measuredDoorFollow && virtual && !virtualReplay) throw Error('Virtual measured door follow requires managed replay.');
  const hasMap = await fs.lstat(path.join(root, 'scenario-map.json')).then(() => true, error => {
    if (error.code === 'ENOENT') return false;
    throw error;
  });
  const fixedResolver = hasMap ? await scenarios(root) : null;
  const settings = await fs.readFile(path.join(root, 'config.local.json'), 'utf8')
    .then(text => { try { return JSON.parse(text.replace(/^\uFEFF/, '')); } catch { throw Error('Invalid local settings JSON.'); } },
      error => { if (error.code === 'ENOENT') return {}; throw Error('Cannot read local settings.'); });
  const backendExe = await asset(root, 'backend/elevsafe_backend.exe');
  const emulatorExe = await asset(root, 'emulator/bin/radar-emulator/radar-emulator.exe');
  const com = virtual ? null : await selectCom(settings.comPort);
  const remoteControl = settings.remoteControl === true;
  if (remoteControl && !/^[A-Za-z0-9_-]{32,256}$/.test(settings.controlLocalToken || '')) {
    throw Error('Missing or invalid local control token.');
  }
  const token = crypto.randomBytes(32).toString('hex');
  const authority = 'http://127.0.0.1:19800';
  function request(route, method = 'GET') {
    return requestWithRetry(route, method, signal => fetch(authority + '/v1/' + route, {
      method, redirect: 'error', headers: { 'X-ElevSafe-Exhibit': token }, signal
    }));
  }
  async function readSelection() {
    const response = await request('state');
    if (!response.ok) throw Error('Emulator control refused.');
    const [epoch, selected, phase, count, selectionEpoch] = (await response.text()).split('\n');
    if (!/^\d+$/.test(epoch) || !['waiting', 'cutting', 'approved', 'streaming', 'completed'].includes(phase) ||
        !/^[01]$/.test(count)) throw Error('Invalid Emulator state response.');
    if (selectionEpoch && !/^\d+$/.test(selectionEpoch)) throw Error('Invalid Emulator selection epoch.');
    return { epoch, selected, phase, count: Number(count), selectionEpoch };
  }

  await portReleased(8080);
  const runtime = path.join(root, '.runtime');
  await fs.mkdir(runtime, { recursive: true });
  const folder = hasMap ? null : await prepareFolderScenarios(root, runtime);
  const recordings = folder?.recordings ?? await fs.realpath(path.join(root, 'recordings'));
  if (!(await fs.stat(recordings)).isDirectory()) throw Error('Missing recordings directory.');
  const resolveScenario = folder?.resolve ?? fixedResolver;
  const emulator = monitor(emulatorExe, ['--exhibit'], {
    cwd: path.dirname(emulatorExe), stdio: 'ignore',
    env: { ...process.env, ELEVSAFE_EXHIBIT_TOKEN: token, ELEVSAFE_EXHIBIT_RECORDINGS: recordings }
  });
  let stopping = false, backend, epoch, scenario, approved = false, completed = false;
  let initialPosition = 'CLOSED', handoffProof, prompt, confirmed, target;
  // Virtual equivalent of a fresh two-button chord, addressed to the displayed selection.
  const buttons = virtual && preplay ? createInterface({ input: buttonInput, terminal: false }) : null;
  buttons?.on('line', line => {
    if (prompt && line.trim() === 'OPEN+CLOSE ' + prompt) confirmed = prompt;
  });
  async function clearFollowLease() {
    if (backend?.followLease) {
      await fs.rm(backend.followLease, { force: true });
      backend.followLeaseExpires = undefined;
    }
  }
  async function writeFollowLease(issued) {
    if (!backend.followLease) return;
    const pending = backend.followLease + '.new';
    const expires = issued + 1500;
    const deadline = Math.min(expires, backend.followLeaseExpires ?? expires);
    try {
      await fs.writeFile(pending, epoch + ' ' + issued + ' ' + expires + '\n');
      await replaceFollowLease(pending, backend.followLease, deadline);
      backend.followLeaseExpires = expires;
    } finally {
      await fs.rm(pending, { force: true });
    }
  }
  const interrupt = () => { stopping = true; };
  process.on('SIGINT', interrupt);
  try {
    const deadline = Date.now() + 10000;
    while (true) {
      if (stopping) return;
      if (emulator.done || Date.now() >= deadline) throw Error('Emulator exhibit control did not start.');
      if (await readSelection().then(() => true, () => false)) break;
      await delay(200);
    }
    console.log(preplay && !virtual ? 'First session requires local CLOSED. Select a scene and wait for alignment.' : virtual ? 'Virtual door only. Close the door and release administrator control before choosing a new PCR.'
      : 'Close the physical door and release administrator control before choosing a new PCR in Radar Emulator.');
    while (!stopping) {
      if (emulator.done) throw Error('Emulator exited.');
      if (backend?.done) throw Error('Backend exited. Playback approval has been withdrawn.');
      if (backend?.deviceLost) throw Error('Exhibit device disconnected during playback.');
      const state = await readSelection();
      if (epoch !== state.epoch) {
        await clearFollowLease();
        const previous = epoch;
        const radarSession = backend?.radarSession;
        if (state.selected && state.selectionEpoch && state.selectionEpoch !== state.epoch)
          throw Error('Playback epoch changed without an explicit selection.');
        epoch = state.epoch;
        approved = false;
        completed = false;
        scenario = null;
        prompt = confirmed = target = undefined;
        if (state.selected) {
          try { scenario = await resolveScenario(state.selected); }
          catch (error) { console.error(error.message); }
          if (preplay && scenario) {
            if (state.selectionEpoch !== epoch) throw Error('Preplay requires explicit selection epochs.');
            const entry = Object.hasOwn(starts, state.selected) && starts[state.selected];
            if (entry && (virtual || entry.purpose !== 'virtual test fixture') && entry.pcrSha256 === scenario.pcrHash && entry.profile === scenario.profile &&
                ['OPEN', 'CLOSED'].includes(entry.endpoint)) target = entry.endpoint;
            else console.warn('No verified starting endpoint for ' + state.selected + '. Playback is paused.');
          }
          if (backend && scenario?.profile === backend.profile && radarSession && previous &&
              explicitTransition(previous, state)) {
            const file = backend.stopFile + '.transition';
            const expires = Date.now() + 1000;
            try {
              await fs.writeFile(file + '.new', [radarSession, epoch, expires].join(' '));
              await replaceFollowLease(file + '.new', file, expires);
            } finally { await fs.rm(file + '.new', { force: true }); }
          }
          if (scenario) console.log('Selected ' + scenario.id + '. Waiting for door readiness.');
        }
      }
      if (scenario && state.phase !== 'cutting') {
        let action = preparation(backend, scenario, state);
        if (preplay && !target) { await delay(200); continue; }
        if (preplay && backend && backend.profile === scenario.profile && !approved) {
          action = 'wait';
          const session = backend.radarSession;
          const freshSession = !backend.stage || (backend.stage.epoch !== epoch &&
            session > backend.stage.session && backend.inhibit > backend.stage.marker && (!virtual || backend.replay > backend.inhibit));
          if (session && (backend.ready || !virtual) && !backend.done && !backend.deviceLost && backend.radarConnected &&
              state.phase === 'waiting' && state.count === 1) {
            if (freshSession) {
              const file = backend.stopFile + '.stage';
              await fs.writeFile(file + '.new', [session, epoch, target].join(' '));
              await replaceFollowLease(file + '.new', file, Date.now() + 1000);
              backend.stage = { session, epoch, marker: backend.lines };
            }
            const selectedStage = [session, epoch, target].join(' ');
            if (backend.ready && backend.aligned === selectedStage) {
              if (prompt !== epoch) {
                prompt = epoch;
                console.log(virtual ? 'Virtual door aligned ' + target + '. Enter OPEN+CLOSE ' + epoch + ' to start.' :
                  'Device estimated ' + target + '. Release both buttons, then hold OPEN+CLOSE together for 1 second to start.');
              }
              if (!virtual && backend.pressed === selectedStage) confirmed = epoch;
              if (confirmed === epoch) action = 'approve';
            }
          }
        }
        if (action === 'replace') {
          if (preplay && backend.stage) {
            if (backend.lastRelease?.session !== backend.stage.session ||
                !['CLOSED','OPEN'].includes(backend.lastRelease.endpoint) || backend.inhibit <= backend.stage.marker) {
              if (!virtual && backend.inhibit > backend.stage.marker &&
                  backend.lastRelease?.session === backend.stage.session && backend.lastRelease.endpoint === 'UNKNOWN') {
                await stopBackend(backend);
                backend = null;
                await portReleased(8080);
                await serialReleased(com);
                console.warn('Position unavailable. Confirm physical CLOSED locally on the next Backend.');
                continue;
              }
              console.warn('Waiting for a settled endpoint and INHIBIT before switching profiles.');
              await delay(200); continue;
            }
            initialPosition = backend.lastRelease.endpoint;
          }
          const transfer = preplay && !virtual && !!backend.stage;
          await stopBackend(backend, 8000, transfer);
          handoffProof = transfer && backend.handoff ? backend.handoff + ' ' + initialPosition : undefined;
          backend = null;
          await portReleased(8080);
          if (com) await serialReleased(com);
          continue; // Read the current selection again before starting a replacement.
        }
        if (action === 'start') {
          const stopFile = path.join('.runtime', crypto.randomUUID() + '.stop');
          const args = ['127.0.0.1', '29172', '--signal-config', scenario.cfg,
            '--websocket', '--ws-bind', '127.0.0.1', '--ws-port', '8080', '--ws-periodic-snapshot',
            '--radar-reconnect', '--radar-reconnect-eof', '--emulator-door-sim',
            '--exhibit-initial-sync', '--lost-display', '--danger-display-stabilization'];
          if (virtual) args.push('--model-exhibit-virtual');
          else args.push('--model-exhibit-serial', com);
          const followLease = measuredDoorFollow ? stopFile + '.follow' : null;
          if (followLease) args.push('--exhibit-measured-door-follow');
          if (remoteControl) args.push('--ws-remote-control');
          backend = monitor(backendExe, args, { cwd: root, stdio: ['ignore', 'pipe', 'pipe'],
            env: { ...process.env, ELEVSAFE_EXHIBIT_STOP_FILE: stopFile,
              ...(preplay && virtual ? { ELEVSAFE_VIRTUAL_PREPLAY: initialPosition } : {}),
              ...(preplay && !virtual ? { ELEVSAFE_SERIAL_PREPLAY: '1', ELEVSAFE_STAGE_HANDOFF: handoffProof || '' } : {}),
              ...(state.selectionEpoch ? { ELEVSAFE_EXHIBIT_SELECTION_EVENTS: '1' } : {}),
              ...(followLease ? { ELEVSAFE_EXHIBIT_FOLLOW_LEASE: followLease } : {}),
              ...(virtual && virtualReplay ? { ELEVSAFE_EXHIBIT_VIRTUAL_REPLAY: '1' } : {}),
              CONTROL_LOCAL_TOKEN: remoteControl ? settings.controlLocalToken : '' } });
          handoffProof = undefined;
          backend.profile = scenario.profile;
          backend.followLease = followLease && path.join(root, followLease);
          backend.stopFile = path.join(root, stopFile);
          console.log('Backend PID ' + backend.child.pid + (virtual ? '. Virtual door readying.'
            : '. Declare physical CLOSED with both buttons when the door is closed.'));
        }
        if (approved) {
          if (state.phase === "completed" && !completed) {
            completed = true;
            await clearFollowLease();
            console.log("Playback completed for " + scenario.id + ".");
          }
          if (!backend.ready) {
            await clearFollowLease();
            const latest = await readSelection();
            if (!backend.deviceLost && explicitTransition(epoch, latest)) continue;
            throw Error('Hardware readiness was lost during playback.');
          }
          const issued = Date.now();
          if (!(await request('renew/' + epoch, 'POST')).ok) {
            await clearFollowLease();
            // An intervening GUI selection invalidates the old epoch server-side.
            if ((await readSelection()).epoch === epoch) throw Error('Emulator approval renewal failed.');
          } else if (!completed && !stopping) await writeFollowLease(issued);
        } else if (!stopping && action === 'approve') {
          if (folder) {
            try { await folder.resolve(state.selected); }
            catch (error) { console.error(error.message); scenario = null; continue; }
          }
          if (stopping) break;
          // Asset hashing can outlast a selection or device readiness change.
          const latest = await readSelection();
          if (stopping || latest.epoch !== epoch || latest.selected !== state.selected ||
              (preplay ? !stageApproved(backend, latest, epoch, target, confirmed, virtual) :
                preparation(backend, scenario, latest) !== 'approve')) continue;
          const marker = backend.lines;
          const issued = Date.now();
          if ((await request('approve/' + epoch, 'POST')).ok) {
            if (!stopping) await writeFollowLease(issued);
            approved = backend.used = true;
            backend.approvedAt = marker;
            console.log('Playback approved for ' + scenario.id + ' on Backend PID ' + backend.child.pid + '.');
          }
        }
      }
      await delay(200);
    }
  } finally {
    buttons?.close();
    // Revoke the only playback lease and close Radar before stopping the Backend.
    await clearFollowLease().catch(error => console.warn(error.message));
    await request('shutdown', 'POST').catch(() => {});
    try { if (backend) await stopBackend(backend); }
    finally { process.removeListener('SIGINT', interrupt); }
    if (folder) {
      const deadline = Date.now() + 3000;
      while (!emulator.done && Date.now() < deadline) await delay(100);
      if (emulator.done) await folder.close();
      else console.warn('Emulator exit was not confirmed. Retaining its folder snapshot.');
    }
    console.log('Exhibit launcher stopped.');
  }
}

if (require.main === module) {
  main(__dirname, { virtual: process.argv.includes("--virtual"), measuredDoorFollow: process.argv.includes("--measured-door-follow"), preplay: process.argv.includes("--preplay") }).catch(error => { console.error('[exhibit] ' + error.message); process.exitCode = 1; });
}
module.exports = { stageApproved, explicitTransition, requestWithRetry, replaceFollowLease, main, monitor, stopBackend, portReleased, preparation };
