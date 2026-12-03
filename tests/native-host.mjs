// Run with node tests/native-host.mjs after python3 build.py node.
import assert from 'node:assert/strict';
import {mkdtempSync, rmSync, writeFileSync} from 'node:fs';
import {createRequire} from 'node:module';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {fileURLToPath} from 'node:url';

const addon = createRequire(import.meta.url)('../build/wika-node.node');
const std = fileURLToPath(new URL('../std', import.meta.url));
const directory = mkdtempSync(join(tmpdir(), 'wika-native-host-'));
try {
  const source = join(directory, 'host.wika');
  writeFileSync(source, `
var saved = u32s(0)

pub fn write(bytes: u8s, word: u32, recover: num): num {
  saved = bytes.as(u32s, 4, 1)
  saved[0] = word
  expect recover == 0
  return word
}

pub fn readAlias(bytes: u8s): num {
  return len(saved)
}
`);
  addon.load(source, std);
  const bytes = new ArrayBuffer(12);
  const words = new Uint32Array(bytes);
  assert.equal(addon.callWithBuffer('write', bytes, 0x87654321, 0), 0x87654321);
  assert.deepEqual([...words], [0, 0x87654321, 0]);
  assert.throws(() => addon.callWithBuffer('readAlias', bytes), /host call has ended/);
  assert.throws(() => addon.callWithBuffer('write', bytes, 42, 1));
  assert.throws(() => addon.callWithBuffer('readAlias', bytes), /host call has ended/);
  assert.equal(addon.callWithBuffer('write', bytes, 43, 0), 43);
  assert.deepEqual([...words], [0, 43, 0]);
  const detached = new ArrayBuffer(12);
  structuredClone(detached, {transfer: [detached]});
  assert.throws(() => addon.callWithBuffer('readAlias', detached), /live ArrayBuffer/);
} finally {
  rmSync(directory, {recursive: true, force: true});
}
