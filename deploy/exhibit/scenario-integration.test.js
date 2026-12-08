'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const path = require('node:path');
const os = require('node:os');
const { createHash } = require('node:crypto');
const { spawn } = require('node:child_process');
const { once } = require('node:events');
const { setTimeout: delay } = require('node:timers/promises');
const test = require('node:test');

const backend = process.env.ELEVSAFE_TEST_BACKEND;
const emulator = process.env.ELEVSAFE_TEST_EXHIBIT_PROBE;
const assets = process.env.ELEVSAFE_TEST_EXHIBIT_ASSETS;
const enabled = backend && emulator && assets && process.platform !== 'win32';

test('real Backend reuses a profile, gates an undeclared replay, and restarts for a different profile',
  { skip: !enabled, timeout: 30000 }, async t => {
    const root = await fs.mkdtemp(path.join(os.tmpdir(), 'ElevSafe 전환 fixture '));
    t.after(() => fs.rm(root, { recursive: true, force: true }));
    async function copy(source, target) {
      const destination = path.join(root, target);
      await fs.mkdir(path.dirname(destination), { recursive: true });
      await fs.copyFile(source, destination);
      return destination;
    }
    for (const [source, target] of [[backend, 'backend/elevsafe_backend.exe'],
      [emulator, 'emulator/bin/radar-emulator/radar-emulator.exe']]) {
      await fs.chmod(await copy(source, target), 0o755);
    }
    const map = JSON.parse(await fs.readFile(path.join(assets, 'scenario-map.json'), 'utf8'));
    for (const item of map.scenarios) {
      for (const field of ['pcr', 'cfg', 'background']) await copy(path.join(assets, item[field]), item[field]);
    }
    const [first, second] = map.scenarios;
    const third = { ...second, id: 'test/different-profile', name: 'Different profile fixture',
      pcr: 'recordings/test/fixture.pcr', cfg: 'config/r03/fixture.cfg' };
    await copy(path.join(assets, second.pcr), third.pcr);
    const alternate = await copy(path.join(assets, second.cfg), third.cfg);
    await fs.appendFile(alternate, '\n# Different profile for the regression test.\n');
    third.cfgSha256 = createHash('sha256').update(await fs.readFile(alternate)).digest('hex');
    map.scenarios.push(third);
    await fs.writeFile(path.join(root, 'scenario-map.json'), JSON.stringify(map));

    const control = path.join(root, 'test-selection');
    async function select(scenario) {
      await fs.writeFile(control + '.new', scenario.pcr.slice('recordings/'.length) + '\n');
      await fs.rename(control + '.new', control);
    }
    await select(first);
    const program = 'require(process.argv[1]).main(process.argv[2],{virtual:true,virtualReplay:false})' +
      '.catch(e=>{console.error(e.message);process.exitCode=1})';
    const child = spawn(process.execPath, ['-e', program, path.join(__dirname, 'scenario-runner.js'), root],
      { stdio: ['ignore', 'pipe', 'pipe'], env: { ...process.env, ELEVSAFE_EXHIBIT_TEST_SELECTION: control } });
    const exit = once(child, 'exit');
    let output = '';
    for (const stream of [child.stdout, child.stderr]) stream.on('data', chunk => { output += chunk; });
    async function waitFor(condition) {
      const deadline = Date.now() + 8000;
      while (!condition()) {
        if (child.exitCode !== null || Date.now() >= deadline) assert.fail(output);
        await delay(50);
      }
    }
    try {
      await waitFor(() => output.includes('Playback approved for ' + first.id));
      await waitFor(() => output.includes('C-input session=1'));
      await select(second);
      await waitFor(() => output.includes('waiting for CLOSED declaration between replays') &&
        output.includes('INHIBIT confirmed'));
      assert.equal((output.match(/^Backend PID /gm) || []).length, 1);
      assert.ok(!output.includes('Playback approved for ' + second.id));
      await select(third);
      await waitFor(() => output.includes('Playback approved for ' + third.id));
      const pids = [...output.matchAll(/Playback approved for \S+ on Backend PID (\d+)/g)].map(match => match[1]);
      assert.equal(pids.length, 2);
      assert.notEqual(pids[0], pids[1]);
      assert.match(output, /shutdown requested[\s\S]*INHIBIT confirmed[\s\S]*Playback approved for test\/different-profile/);
    } finally {
      if (child.exitCode === null) child.kill('SIGINT');
      const [code] = await exit;
      if (code !== 0) t.diagnostic(output);
    }
    assert.match(output, /shutdown requested[\s\S]*INHIBIT confirmed[\s\S]*Exhibit launcher stopped/);
  });
