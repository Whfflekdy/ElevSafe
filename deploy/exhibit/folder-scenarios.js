'use strict';

const fs = require('node:fs/promises');
const path = require('node:path');
const { assetPath, backgroundReference, sha256 } = require('./scenarios');

const isPcr = name => /\.pcr$/i.test(name);
const isCfg = name => /\.cfg$/i.test(name);
const relativePath = (root, file) => path.relative(root, file).split(path.sep).join('/');

async function checkPath(root, relative) {
  assetPath(root, relative);
  let current = root;
  let info;
  for (const name of relative.split('/')) {
    current = path.join(current, name);
    info = await fs.lstat(current, { bigint: true }).catch(error => {
      if (error.code === 'ENOENT') throw Error('Missing package asset: ' + relative);
      throw error;
    });
    if (info.isSymbolicLink()) throw Error('Symbolic link or junction is not supported: ' + relative);
  }
  if (path.relative(current, await fs.realpath(current))) throw Error('Noncanonical package asset: ' + relative);
  return info;
}

async function recordingsIn(root) {
  const folders = new Map();
  const pcrs = [];
  const keys = new Set();
  const objects = new Set();
  async function scan(folder) {
    const cfgs = [];
    folders.set(folder, cfgs);
    for (const entry of await fs.readdir(path.join(root, folder), { withFileTypes: true })) {
      const relative = folder + '/' + entry.name;
      if (entry.isSymbolicLink()) throw Error('Symbolic link or junction is not supported: ' + relative);
      if (!entry.isDirectory() && !isCfg(entry.name) && !isPcr(entry.name)) continue;
      assetPath(root, relative);
      const key = relative.toLowerCase();
      if (keys.has(key)) throw Error('Case-colliding recording paths: ' + relative);
      keys.add(key);
      if (entry.isDirectory()) await scan(relative);
      else if (!entry.isFile()) throw Error('Not a regular recording or cfg file: ' + relative);
      else if (isCfg(entry.name)) cfgs.push(relative);
      else {
        const info = await checkPath(root, relative);
        const identity = info.ino && info.dev.toString() + ':' + info.ino;
        if (identity && objects.has(identity)) throw Error('PCR file is referenced more than once: ' + relative);
        if (identity) objects.add(identity);
        pcrs.push(relative);
      }
    }
  }
  await scan('recordings');
  if (!pcrs.length) throw Error('No PCR recordings under recordings/.');
  return { folders, pcrs: pcrs.sort() };
}

function cfgFor(pcr, folders) {
  for (let folder = path.posix.dirname(pcr); folder !== '.'; folder = path.posix.dirname(folder)) {
    const cfgs = folders.get(folder);
    if (cfgs.length > 1) throw Error('Multiple cfg files for ' + pcr + ' in ' + folder);
    if (cfgs.length === 1) return cfgs[0];
  }
  throw Error('No cfg found in the recording folder or its ancestors: ' + pcr);
}

function changed(a, b) {
  return a.dev !== b.dev || a.ino !== b.ino || a.size !== b.size ||
    a.mtimeNs !== b.mtimeNs || a.ctimeNs !== b.ctimeNs;
}

async function prepareFolderScenarios(root, runtime) {
  root = await fs.realpath(root);
  for (const dir of ['recordings', relativePath(root, runtime)]) {
    if (!(await checkPath(root, dir)).isDirectory()) throw Error('Not a directory: ' + dir);
  }
  const { folders, pcrs } = await recordingsIn(root);
  // Recordings are read eagerly by the Emulator. Stage before it starts, and
  // send it and the Backend to the same isolated copies for their full lifetime.
  const snapshot = await fs.mkdtemp(path.join(root, relativePath(root, runtime), 'folder-'));
  const copies = new Map();
  const profiles = new Map();
  const entries = new Map();
  const close = () => fs.rm(snapshot, { recursive: true, force: true, maxRetries: 3 });
  async function copy(relative) {
    if (copies.has(relative)) return copies.get(relative);
    const before = await checkPath(root, relative);
    if (!before.isFile()) throw Error('Not a regular package asset: ' + relative);
    const original = path.join(root, relative);
    const target = path.join(snapshot, relative);
    await fs.mkdir(path.dirname(target), { recursive: true });
    await fs.copyFile(original, target);
    const hash = await sha256(target);
    if (await sha256(original) !== hash || changed(before, await checkPath(root, relative)))
      throw Error('Package asset changed during startup: ' + relative);
    const item = { target, hash, before };
    copies.set(relative, item);
    return item;
  }
  try {
    for (const pcr of pcrs) {
      const cfg = cfgFor(pcr, folders);
      let profile = profiles.get(cfg);
      if (!profile) {
        const config = await copy(cfg);
        const reference = await backgroundReference(config.target);
        if (path.isAbsolute(reference) || path.win32.isAbsolute(reference))
          throw Error('Folder mode requires a relative background.map_path: ' + cfg);
        const background = relativePath(snapshot, path.resolve(path.dirname(config.target), reference));
        const map = await copy(background);
        profile = { config, map };
        profiles.set(cfg, profile);
      }
      const recording = await copy(pcr);
      const id = pcr.slice('recordings/'.length);
      entries.set(id, { ...profile, recording, id });
    }
    for (const [relative, item] of copies) {
      if (changed(item.before, await checkPath(root, relative)))
        throw Error('Package asset changed during startup: ' + relative);
    }
  } catch (error) {
    await close();
    throw error;
  }
  return {
    recordings: path.join(snapshot, 'recordings'),
    close,
    async resolve(selected) {
      const entry = entries.get(selected);
      if (!entry) throw Error('PCR is not in this startup snapshot: ' + selected);
      const { id, config, map, recording } = entry;
      for (const item of [config, map, recording]) {
        const relative = relativePath(snapshot, item.target);
        if (!(await checkPath(snapshot, relative)).isFile() || await sha256(item.target) !== item.hash)
          throw Error('Startup snapshot was modified: ' + relative);
      }
      return {
        id,
        cfg: relativePath(root, config.target),
        pcrHash: recording.hash,
        profile: config.hash + ':' + map.hash,
      };
    },
  };
}

module.exports = { prepareFolderScenarios };
