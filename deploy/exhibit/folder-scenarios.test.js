'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');
const test = require('node:test');
const { prepareFolderScenarios } = require('./folder-scenarios');

async function fixture(t) {
  const parent = await fs.mkdtemp(path.join(os.tmpdir(), 'folder-scenarios-'));
  t.after(() => fs.rm(parent, { recursive: true, force: true }));
  const root = path.join(parent, 'package');
  const runtime = path.join(root, '.runtime');
  await fs.mkdir(runtime, { recursive: true });
  async function put(relative, text) {
    const file = path.join(root, relative);
    await fs.mkdir(path.dirname(file), { recursive: true });
    await fs.writeFile(file, text);
  }
  async function profile(folder, settings = '') {
    await put('recordings/' + folder + '/round.cfg', 'background.map_path = background.csv\n' + settings);
    await put('recordings/' + folder + '/background.csv', 'verified background');
  }
  const prepare = () => prepareFolderScenarios(root, runtime);
  await profile('r03');
  await profile('r05', 'some other setting\n');
  await put('recordings/r03/s3-7_t01/s3-7_t01.pcr', 'third round');
  await put('recordings/r03/s4-4.pcr', 'same profile');
  await put('recordings/r05/s4-4.pcr', 'fifth round has the same basename');
  return { parent, root, runtime, put, profile, prepare };
}

test('resolves nested and same-name PCRs without a map and compares content-based profiles', async t => {
  const { root, profile, put, prepare } = await fixture(t);
  await profile('r09');
  await put('recordings/r09/s4-4.pcr', 'identical settings in a different folder');
  await profile('r03/alternate', 'alternate settings\n');
  await put('recordings/r03/alternate/x.pcr', 'alternate');
  const session = await prepare();
  const first = await session.resolve('r03/s3-7_t01/s3-7_t01.pcr');
  assert.match(first.cfg, /^\.runtime\/folder-[^/]+\/recordings\/r03\/round\.cfg$/);
  assert.equal(first.profile, (await session.resolve('r03/s4-4.pcr')).profile);
  assert.equal(first.profile, (await session.resolve('r09/s4-4.pcr')).profile);
  assert.notEqual(first.profile, (await session.resolve('r05/s4-4.pcr')).profile);
  assert.notEqual(first.profile, (await session.resolve('r03/alternate/x.pcr')).profile);
  assert.equal(await fs.readFile(path.join(root, first.cfg), 'utf8'), 'background.map_path = background.csv\n');
  assert.notEqual(session.recordings, path.join(root, 'recordings'));
  await session.close();
  await assert.rejects(fs.stat(session.recordings), { code: 'ENOENT' });
});

test('pins copies during execution and picks up additions, deletions, moves and edits on restart', async t => {
  const { root, profile, put, prepare } = await fixture(t);
  const first = await prepare();
  const old = await first.resolve('r03/s4-4.pcr');
  await profile('extra');
  await put('recordings/extra/new.pcr', 'new');
  await fs.rename(path.join(root, 'recordings/r03/s4-4.pcr'), path.join(root, 'recordings/extra/moved.pcr'));
  await fs.unlink(path.join(root, 'recordings/r05/s4-4.pcr'));
  await put('recordings/r03/round.cfg', 'background.map_path = background.csv\nchanged config\n');
  await put('recordings/r03/background.csv', 'changed map');
  assert.deepEqual(await first.resolve('r03/s4-4.pcr'), old);
  assert.equal(await fs.readFile(path.join(first.recordings, 'r03/s4-4.pcr'), 'utf8'), 'same profile');
  await assert.rejects(first.resolve('extra/new.pcr'), /not in this startup snapshot/);
  const second = await prepare();
  await assert.rejects(second.resolve('r03/s4-4.pcr'), /not in this startup snapshot/);
  assert.notEqual((await second.resolve('r03/s3-7_t01/s3-7_t01.pcr')).profile, old.profile);
  assert.equal((await second.resolve('extra/new.pcr')).profile, (await second.resolve('extra/moved.pcr')).profile);
  await first.close();
  await second.close();
});

test('rejects modification of a staged PCR, cfg or background before approval', async t => {
  const { prepare } = await fixture(t);
  for (const name of ['s4-4.pcr', 'round.cfg', 'background.csv']) {
    const session = await prepare();
    await fs.writeFile(path.join(session.recordings, 'r03', name), 'modified');
    await assert.rejects(session.resolve('r03/s4-4.pcr'), /Startup snapshot was modified/);
    await session.close();
  }
});

test('rejects missing or ambiguous cfg and cleans up rejected snapshots', async t => {
  const { root, runtime, put, prepare } = await fixture(t);
  await fs.unlink(path.join(root, 'recordings/r03/round.cfg'));
  await assert.rejects(prepare(), /No cfg found/);
  await put('recordings/r03/round.cfg', 'background.map_path = background.csv\n');
  await put('recordings/r03/another.cfg', 'background.map_path = background.csv\n');
  await assert.rejects(prepare(), /Multiple cfg files/);
  assert.deepEqual(await fs.readdir(runtime), []);
});

test('rejects missing, absolute and escaped map references and preserves valid relative layout', async t => {
  const { put, prepare } = await fixture(t);
  for (const [map, expected] of [
    ['missing.csv', /Missing package asset/],
    ['/tmp/absolute.csv', /requires a relative/],
    ['C:\\absolute.csv', /requires a relative/],
    ['../../../outside.csv', /not a supported relative path/],
  ]) {
    await put('recordings/r03/round.cfg', 'background.map_path = ' + map + '\n');
    await assert.rejects(prepare(), expected);
  }
  await put('config/maps/third.csv', 'external to recordings, within package');
  await put('recordings/r03/round.cfg', 'background.map_path = ../../config/maps/third.csv\n');
  const session = await prepare();
  assert.equal(await fs.readFile(path.resolve(session.recordings, '../config/maps/third.csv'), 'utf8'),
    'external to recordings, within package');
});

test('rejects unsupported paths and link/junction assets', async t => {
  const { parent, root, put, prepare } = await fixture(t);
  await put('recordings/r03/공백 file.pcr', 'not a supported asset path');
  await assert.rejects(prepare(), /not a supported relative path/);
  await fs.unlink(path.join(root, 'recordings/r03/공백 file.pcr'));
  const alias = path.join(root, 'recordings/r05/alias');
  for (const target of [path.join(parent, 'external'), path.join(root, 'recordings/r03')]) {
    await fs.mkdir(target, { recursive: true });
    await fs.symlink(target, alias, process.platform === 'win32' ? 'junction' : 'dir');
    await assert.rejects(prepare(), /Symbolic link or junction/);
    await fs.unlink(alias);
  }
});

test('rejects case-colliding filenames when filesystem permits creating them', async t => {
  const { root, prepare } = await fixture(t);
  try { await fs.writeFile(path.join(root, 'recordings/r05/S4-4.pcr'), 'other case', { flag: 'wx' }); }
  catch (error) {
    if (error.code === 'EEXIST') return t.skip('Filesystem does not permit case-only duplicates');
    throw error;
  }
  await assert.rejects(prepare(), /Case-colliding recording paths/);
});
