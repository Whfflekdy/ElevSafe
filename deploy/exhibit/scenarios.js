'use strict';

const fs = require('node:fs/promises');
const path = require('node:path');
const crypto = require('node:crypto');

function inside(root, target) {
  const relative = path.relative(root, target);
  return relative && relative !== '..' && !relative.startsWith('..' + path.sep) && !path.isAbsolute(relative);
}

async function asset(root, relative) {
  if (typeof relative !== 'string' || !/^[a-zA-Z0-9_.\/-]+$/.test(relative) ||
      relative.split('/').some(part => !part || part === '.' || part === '..')) {
    throw Error('A package asset path is not a supported relative path.');
  }
  const resolved = await fs.realpath(path.join(root, relative)).catch(() => null);
  if (!resolved || !inside(root, resolved) || !(await fs.stat(resolved)).isFile()) {
    throw Error('Missing or out-of-package asset: ' + relative);
  }
  return resolved;
}

async function scenarios(root) {
  const map = JSON.parse(await fs.readFile(path.join(root, 'scenario-map.json'), 'utf8'));
  if (map.version !== 1 || !Array.isArray(map.scenarios) || !map.scenarios.length) {
    throw Error('Unsupported or empty scenario map.');
  }
  const byPath = new Map();
  const ids = new Set();
  for (const entry of map.scenarios) {
    if (!entry || typeof entry.id !== 'string' || !entry.id ||
        typeof entry.name !== 'string' || !entry.name ||
        !Number.isInteger(entry.round) || entry.round < 1 ||
        typeof entry.pcr !== 'string' || !/^recordings\/.+\.pcr$/i.test(entry.pcr)) {
      throw Error('Invalid scenario map entry.');
    }
    const key = entry.pcr.slice('recordings/'.length);
    if (ids.has(entry.id.toLowerCase()) || byPath.has(key.toLowerCase())) {
      throw Error('Duplicate scenario ID or PCR path.');
    }
    ids.add(entry.id.toLowerCase());
    byPath.set(key.toLowerCase(), entry);
  }
  return async selected => {
    const entry = byPath.get(selected.toLowerCase());
    if (!entry) throw Error('Unregistered PCR. Select a registered scenario.');
    const files = await Promise.all(['pcr', 'cfg', 'background'].map(async field => {
      const file = await asset(root, entry[field]);
      const hash = crypto.createHash('sha256').update(await fs.readFile(file)).digest('hex');
      if (hash !== String(entry[field + 'Sha256']).toLowerCase()) {
        throw Error('SHA-256 mismatch for ' + field + ' in ' + entry.id);
      }
      return file;
    }));
    const references = [...(await fs.readFile(files[1], 'utf8')).matchAll(/^\s*background\.map_path\s*=\s*([^#\r\n]+)(?:#[^\r\n]*)?$/gm)];
    if (references.length !== 1) throw Error('The cfg must name exactly one background map.');
    const background = await fs.realpath(path.resolve(path.dirname(files[1]), references[0][1].trim()))
      .catch(() => null);
    if (background !== files[2]) throw Error('The cfg background map differs from the registered map.');
    return {
      id: entry.id,
      cfg: entry.cfg,
      profile: entry.cfgSha256.toLowerCase() + ':' + entry.backgroundSha256.toLowerCase(),
    };
  };
}

module.exports = { asset, scenarios };
