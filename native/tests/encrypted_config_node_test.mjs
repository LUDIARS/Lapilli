import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { pathToFileURL } from 'node:url';

const [emitter, legacySource, jsonFixture] = process.argv.slice(2);
const { decryptJson } = await import(pathToFileURL(legacySource));
const blob = JSON.parse(execFileSync(emitter, { encoding: 'utf8' }));
assert.equal(blob.v, 1);
assert.deepEqual(decryptJson(blob, 'test-master-合成'), {
  kind: 'synthetic',
  values: ['日本語', '', 42],
});

// Old Node's direct helper does not inspect the version field.
assert.deepEqual(decryptJson({ ...blob, v: 2 }, 'test-master-合成'), {
  kind: 'synthetic',
  values: ['日本語', '', 42],
});

if (jsonFixture) {
  const cases = JSON.parse(readFileSync(jsonFixture, 'utf8'));
  const secret = 'synthetic-json-boundary';
  for (const name of ['bom', 'raw_nul']) {
    assert.throws(() => decryptJson(cases[name], secret), SyntaxError);
  }
  const value = decryptJson(cases.valid, secret);
  assert.equal(value.nul, 'a\u0000b');
  assert.equal(value.duplicate, 2);
  assert.ok(Object.is(value.negative_zero, -0));
}
