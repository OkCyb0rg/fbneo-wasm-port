import { readdir, readFile, writeFile } from 'node:fs/promises';
import path from 'node:path';

const root = new URL('../', import.meta.url);
const drvRoot = new URL('../fbneo/src/burn/drv/', import.meta.url);
const output = new URL('../driver-index.js', import.meta.url);
const ignoredRomNames = new Set([
  // Shared by many CPS2 Phoenix sets; useful at runtime, but too generic for
  // identifying a game from zip contents.
  'phoenix.key',
]);

async function walk(dir) {
  const entries = await readdir(dir, { withFileTypes: true });
  const files = [];
  for (const entry of entries) {
    const fullPath = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      files.push(...await walk(fullPath));
    } else if (entry.isFile() && entry.name.endsWith('.cpp')) {
      files.push(fullPath);
    }
  }
  return files;
}

function decodeCString(value) {
  return value
    .replace(/\\0/g, '')
    .replace(/\\"/g, '"')
    .replace(/\\\\/g, '\\')
    .trim();
}

function uniqueSorted(values) {
  return [...new Set(values)].sort();
}

function parseRomDescs(source, romDescs) {
  const romDescRe = /static\s+struct\s+BurnRomInfo\s+([A-Za-z0-9_]+)RomDesc\[\]\s*=\s*\{([\s\S]*?)\n\};/g;
  for (const match of source.matchAll(romDescRe)) {
    const [, id, body] = match;
    const roms = [];
    const entryRe = /\{\s*"((?:\\.|[^"\\])*)"\s*,\s*(?:0x[0-9a-fA-F]+|\d+)\s*,\s*0x([0-9a-fA-F]+)\s*,([^}]*)\}/g;
    for (const entry of body.matchAll(entryRe)) {
      const [, rawName, rawCrc, flags] = entry;
      if (/BRF_NODUMP/.test(flags) || /BRF_OPT/.test(flags)) continue;
      const crc = Number.parseInt(rawCrc, 16) >>> 0;
      if (!crc) continue;
      const name = decodeCString(rawName).toLowerCase();
      if (ignoredRomNames.has(name)) continue;
      roms.push({
        name,
        crc,
      });
    }
    if (roms.length) romDescs.set(id, roms);
  }
}

function parseDrivers(source, romDescs, drivers) {
  const driverRe = /struct\s+BurnDriver\s+\w+\s*=\s*\{([\s\S]*?)\n\};/g;
  for (const match of source.matchAll(driverRe)) {
    const block = match[1];
    const firstLine = block.split('\n').find((line) => line.includes('"'));
    if (!firstLine) continue;
    const head = firstLine.match(/^\s*"((?:\\.|[^"\\])*)"\s*,\s*(?:"((?:\\.|[^"\\])*)"|NULL)/);
    if (!head) continue;

    const romInfo = block.match(/\b([A-Za-z0-9_]+)RomInfo\s*,\s*([A-Za-z0-9_]+)RomName\b/);
    if (!romInfo) continue;
    const romBase = romInfo[1];
    const roms = romDescs.get(romBase);
    if (!roms?.length) continue;

    const name = decodeCString(head[1]).toLowerCase();
    const parent = head[2] ? decodeCString(head[2]).toLowerCase() : '';
    drivers.push({
      n: name,
      p: parent || undefined,
      c: uniqueSorted(roms.map((rom) => rom.crc)),
      f: uniqueSorted(roms.map((rom) => rom.name)),
    });
  }
}

const files = await walk(drvRoot.pathname);
const sources = await Promise.all(files.map(async (file) => [file, await readFile(file, 'utf8')]));
const romDescs = new Map();
for (const [, source] of sources) parseRomDescs(source, romDescs);

const drivers = [];
for (const [, source] of sources) parseDrivers(source, romDescs, drivers);

drivers.sort((a, b) => a.n.localeCompare(b.n));

const moduleText = [
  '// Generated from fbneo/src/burn/drv by tools/build-driver-index.mjs.',
  '// Used by the standalone loader to identify renamed ROM zips by contents.',
  `export const DRIVER_INDEX = ${JSON.stringify(drivers)};`,
  '',
].join('\n');

await writeFile(output, moduleText);
console.log(`Wrote ${path.relative(root.pathname, output.pathname)} with ${drivers.length} drivers.`);
