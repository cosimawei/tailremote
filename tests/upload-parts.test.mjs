import test from 'node:test';
import assert from 'node:assert/strict';
import { uploadParts } from '../web/upload-parts.js';

test('a lost response repeats only the unacknowledged chunk and resumes with the same id', async (t) => {
  const block = 512 * 1024;
  const file = new File([new Uint8Array(block * 2 + 1)], '测试.bin');
  const item = { uploadedBytes: 0 };
  const requests = [];
  t.mock.method(globalThis, 'fetch', async (url, { headers, body }) => {
    const offset = Number(headers['X-Offset']);
    requests.push([headers['X-Upload-Id'], offset]);
    if (requests.length === 2) throw new TypeError('offline');
    if (requests.length === 3) return Response.json({ error: 'interrupted' }, { status: 503 });
    return Response.json({ offset: offset + body.size });
  });
  const options = {
    file,
    onProgress(bytes) { item.uploadedBytes = bytes; },
    onRegister() {},
  };
  await assert.rejects(uploadParts(item, options), /interrupted/);
  assert.equal(item.uploadedBytes, block);
  await uploadParts(item, options);
  assert.equal(item.uploadedBytes, file.size);
  assert.deepEqual(requests.map((entry) => entry[1]), [0, block, block, block, 2 * block]);
  assert.equal(new Set(requests.map((entry) => entry[0])).size, 1);
});
