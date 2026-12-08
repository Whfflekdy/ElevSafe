'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');
const net = require('node:net');
const { setTimeout: delay } = require('node:timers/promises');
const { scenarios } = require('./scenarios');
const { stageApproved, requestWithRetry, replaceFollowLease, preparation, stopBackend, portReleased } = require('./scenario-runner');

test('serial playback needs its own endpoint and fresh physical chord for the current session and epoch', () => {
  const device = { ready: true, radarConnected: true, radarSession: 8, aligned: '8 33 OPEN' };
  const state = { count: 1, phase: 'waiting', epoch: '33', selectionEpoch: '33' };
  const accepted = (patch, selection = state) =>
    stageApproved({ ...device, ...patch }, selection, '33', 'OPEN', '33', false);
  assert.equal(accepted({}), false); // A valid virtual keyboard confirmation cannot start Serial.
  for (const pressed of ['7 33 OPEN', '8 32 OPEN', '8 33 CLOSED']) assert.equal(accepted({ pressed }), false);
  const chord = { pressed: '8 33 OPEN' };
  assert.equal(accepted(chord), true);
  for (const invalid of [{ ready: false }, { deviceLost: true }, { done: true }, { aligned: undefined }])
    assert.equal(accepted({ ...chord, ...invalid }), false);
  assert.equal(accepted(chord, { ...state, epoch: '34', selectionEpoch: '34' }), false);
  assert.equal(accepted(chord, { ...state, phase: 'streaming' }), false);
});

async function fixture(t) {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'ElevSafe 테스트 '));
  t.after(() => fs.rm(root, { recursive: true, force: true }));
  const entry = { id: 'r03/demo', name: 'Demo', round: 3, pcr: 'recordings/r03/demo.pcr',
    cfg: 'config/demo.cfg', background: 'config/map.csv' };
  for (const [field, data] of Object.entries({ pcr: 'pcr fixture', cfg: 'background.map_path=map.csv # map\n', background: 'map fixture' })) {
    const file = path.join(root, entry[field]);
    await fs.mkdir(path.dirname(file), { recursive: true });
    await fs.writeFile(file, data);
    entry[field + 'Sha256'] = crypto.createHash('sha256').update(data).digest('hex');
  }
  const save = entries => fs.writeFile(path.join(root, 'scenario-map.json'), JSON.stringify({ version: 1, scenarios: entries }));
  await save([entry]);
  return { root, entry, save };
}

test('maps an approved PCR under a relocated Unicode path and rejects an unknown round', async t => {
  const { root, entry, save } = await fixture(t);
  const second = { ...entry, id: 'r04/demo', round: 4, pcr: 'recordings/r04/demo.pcr' };
  await fs.mkdir(path.join(root, 'recordings/r04'));
  await fs.copyFile(path.join(root, entry.pcr), path.join(root, second.pcr));
  await save([entry, second]);
  const resolve = await scenarios(root);
  assert.equal((await resolve('r03/demo.pcr')).id, 'r03/demo');
  assert.equal((await resolve('r04/demo.pcr')).id, 'r04/demo');
  await assert.rejects(resolve('r05/demo.pcr'), /Unregistered/);
});

test('rejects duplicate scenario IDs and paths independently', async t => {
  const { root, entry, save } = await fixture(t);
  await save([entry, { ...entry, pcr: 'recordings/r04/demo.pcr' }]);
  await assert.rejects(scenarios(root), /Duplicate/);
  await save([entry, { ...entry, id: 'r04/demo' }]);
  await assert.rejects(scenarios(root), /Duplicate/);
});

for (const field of ['pcr', 'cfg', 'background']) {
  test('rejects wrong ' + field + ' digest and missing file', async t => {
    const { root, entry } = await fixture(t);
    const resolve = await scenarios(root);
    await fs.appendFile(path.join(root, entry[field]), 'altered');
    await assert.rejects(resolve('r03/demo.pcr'), /SHA-256 mismatch/);
    await fs.unlink(path.join(root, entry[field]));
    await assert.rejects(resolve('r03/demo.pcr'), /Missing or out-of-package/);
  });
}

test('rejects a cfg that points to a different map even if configured hashes match', async t => {
  const { root, entry, save } = await fixture(t);
  const cfg = 'background.map_path=other.csv\n';
  await fs.writeFile(path.join(root, entry.cfg), cfg);
  entry.cfgSha256 = crypto.createHash('sha256').update(cfg).digest('hex');
  await save([entry]);
  await assert.rejects((await scenarios(root))('r03/demo.pcr'), /differs/);
});

test('initial and same-profile approval requires the correct session and current CLOSED readiness', () => {
  const scenario = { profile: 'a' };
  const state = { phase: 'waiting', count: 1 };
  const backend = { profile: 'a', ready: true, closed: true, radarConnected: true,
    used: true, approvedAt: 11, inhibit: 12, replay: 13 };
  assert.equal(preparation(null, scenario, state), 'start');
  assert.equal(preparation(backend, scenario, state), 'approve');
  for (const missing of [{ ready: false }, { closed: false }, { radarConnected: false },
    { inhibit: 10 }, { replay: 9 }, { done: true }, { deviceLost: true }]) {
    assert.equal(preparation({ ...backend, ...missing }, scenario, state), 'wait');
  }
  assert.equal(preparation(backend, scenario, { ...state, phase: 'cutting' }), 'wait');
  assert.equal(preparation(backend, scenario, { ...state, count: 0 }), 'wait');
  assert.equal(preparation(backend, null, state), 'wait');
});

test('profile change waits for a fresh INHIBIT when the old profile was used', () => {
  const backend = { profile: 'a', used: true, approvedAt: 3, inhibit: 2 };
  const scenario = { profile: 'b' };
  const state = { phase: 'waiting', count: 0 };
  assert.equal(preparation(backend, scenario, state), 'wait');
  assert.equal(preparation({ ...backend, inhibit: 4 }, scenario, state), 'replace');
});

test('shutdown refuses a stale acknowledgement and a running process', async t => {
  const { root } = await fixture(t);
  for (const sample of [
    { name: 'old-ack', exited: true, inhibit: 6, expect: false },
    { name: 'still-running', exited: false, inhibit: 9, expect: false },
    { name: 'clean', exited: true, inhibit: 9, expect: true }
  ]) {
    const state = { done: false, lines: 7, stopFile: path.join(root, sample.name),
      child: { stderr: { readableEnded: false } } };
    const update = setTimeout(() => {
      state.shutdown = 8;
      state.inhibit = sample.inhibit;
      state.done = state.child.stderr.readableEnded = sample.exited;
    }, 10);
    try {
      if (sample.expect) await stopBackend(state, 300);
      else await assert.rejects(stopBackend(state, 130), /not confirmed/);
    } finally { clearTimeout(update); }
  }
});

test('does not treat an occupied WebSocket port as released', async t => {
  const server = net.createServer();
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', resolve);
  });
  t.after(() => server.close());
  await assert.rejects(portReleased(server.address().port), /still occupied/);
});

function winsockFault(syscall) {
  return new Error('fetch failed', { cause: { code: 'EFAULT', syscall } });
}

test('state and renewal retry up to five times using one request deadline', async () => {
  for (const [route, method] of [['state', 'GET'], ['renew/17', 'POST']]) {
    const signals = [];
    const log = [];
    await assert.rejects(requestWithRetry(route, method, async signal => {
      signals.push(signal);
      throw winsockFault('read');
    }, message => log.push(message)), /fetch failed/);
    assert.equal(signals.length, 5);
    assert.ok(signals.every(signal => signal === signals[0]));
    assert.equal(log.length, 4);
  }
});

test('approve and shutdown are repeated only after a connect fault', async () => {
  for (const route of ['approve/17', 'shutdown']) {
    let calls = 0;
    const run = syscall => requestWithRetry(route, 'POST', async () => {
      if (++calls === 1) throw winsockFault(syscall);
      return 'ok';
    }, () => {});
    await assert.rejects(run('read'), /fetch failed/);
    assert.equal(calls, 1);
    calls = 0;
    assert.equal(await run('connect'), 'ok');
    assert.equal(calls, 2);
  }
});

test('700 ms deadline aborts a renewal during backoff without another send', async () => {
  let calls = 0;
  await assert.rejects(requestWithRetry('renew/17', 'POST', async signal => {
    ++calls;
    await delay(680, undefined, { signal });
    throw winsockFault('connect');
  }, () => {}), error => error.name === 'AbortError' || error.name === 'TimeoutError');
  assert.equal(calls, 1);
});

test('Windows lease replacement retries a temporary EPERM without removing the old approval', async t => {
  const { root } = await fixture(t);
  const file = path.join(root, 'approval');
  const pending = file + '.new';
  await fs.writeFile(file, 'old');
  await fs.writeFile(pending, 'new');
  let attempts = 0;
  await replaceFollowLease(pending, file, Date.now() + 1500, async (from, to) => {
    assert.equal(await fs.readFile(to, 'utf8'), 'old');
    if (++attempts < 3) throw Object.assign(new Error('locked'), { code: 'EPERM' });
    await fs.rename(from, to);
  }, 'win32');
  assert.equal(attempts, 3);
  assert.equal(await fs.readFile(file, 'utf8'), 'new');
  await assert.rejects(fs.stat(pending), { code: 'ENOENT' });
});

test('lease replacement fails closed on persistent, expired or unrelated errors', async () => {
  const locked = Object.assign(new Error('locked'), { code: 'EPERM' });
  for (const [platform, error, expected] of [
    ['win32', locked, 4],
    ['linux', locked, 1],
    ['win32', Object.assign(new Error('missing'), { code: 'ENOENT' }), 1]
  ]) {
    let attempts = 0;
    await assert.rejects(replaceFollowLease('staged', 'published', Date.now() + 1500,
      async () => { ++attempts; throw error; }, platform), error);
    assert.equal(attempts, expected);
  }
  await assert.rejects(replaceFollowLease('staged', 'published', Date.now(),
    async () => assert.fail('cannot publish an expired lease'), 'win32'), /expired/);
  const deadline = Date.now() + 1500;
  let attempts = 0;
  await assert.rejects(replaceFollowLease('staged', 'published', deadline, async () => {
    ++attempts;
    await delay(1500);
    throw locked;
  }, 'win32'), locked);
  assert.equal(attempts, 1);
});

test('only a newer explicit GUI selection or replay can explain readiness loss', () => {
  const { explicitTransition } = require('./scenario-runner');
  const selected = { selected: 'r05/a.pcr', epoch: '11', selectionEpoch: '11', phase: 'waiting' };
  assert.ok(explicitTransition('10', selected));
  assert.ok(explicitTransition('10', { ...selected, phase: 'cutting' }));
  for (const other of [
    { selectionEpoch: '10' }, { selectionEpoch: undefined }, { selected: '' },
    { epoch: '10', selectionEpoch: '10' }, { epoch: '9', selectionEpoch: '9' },
    { phase: 'completed' }, { phase: 'streaming' },
  ]) assert.equal(explicitTransition('10', { ...selected, ...other }), false);
});

test('dropped local HTTP socket recovers GET without repeating ambiguous approval', async t => {
  const http = require('node:http');
  let reads = 0;
  let approvals = 0;
  const server = http.createServer((req, res) => {
    if (req.method === 'POST') ++approvals;
    if (req.method === 'POST' || ++reads === 1) req.socket.destroy();
    else res.end('waiting');
  });
  await new Promise((resolve, reject) => server.once('error', reject).listen(0, '127.0.0.1', resolve));
  t.after(() => { server.closeAllConnections(); return new Promise(resolve => server.close(resolve)); });
  const send = (route, method) => requestWithRetry(route, method, signal =>
    fetch('http://127.0.0.1:' + server.address().port + '/' + route, { signal, method }), () => {});
  assert.equal(await (await send('state', 'GET')).text(), 'waiting');
  assert.equal(reads, 2);
  await assert.rejects(send('approve/17', 'POST'));
  assert.equal(approvals, 1);
});
