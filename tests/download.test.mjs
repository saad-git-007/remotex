import test from 'node:test';
import assert from 'node:assert/strict';
import { IN_PAGE_LIMIT, createDownloader, downloadFraction, downloadInfoIsFresh } from '../web/download.js';
import { jobPercent } from '../web/transfer-queue.js';

test('downloadFraction counts what arrived, not what the host has handed over', () => {
  // A file: everything read has been sent, some of it is still on its way.
  assert.equal(downloadFraction({ total: 1000, read: 600, sent: 600, queued: 100 }), 0.5);
  assert.equal(downloadFraction({ total: 1000, read: 1000, sent: 1000, queued: 0 }), 1);
  // A ZIP: half the folder has been read and packed into 100 bytes, 80 of which are here.
  assert.equal(downloadFraction({ total: 1000, read: 500, sent: 100, queued: 0 }, 80), 0.4);
  // The page can be ahead of the host's last report, never past 100%.
  assert.equal(downloadFraction({ total: 1000, read: 500, sent: 100 }, 150), 0.5);
  assert.equal(downloadFraction({ total: 1000, read: 1200, sent: 100 }, 100), 1);
  // Nothing sent, or an empty folder.
  assert.equal(downloadFraction({ total: 1000, read: 0, sent: 0 }), 0);
  assert.equal(downloadFraction({ total: 0, read: 0, sent: 50 }), 0);
});

test('a prepared link is used only while the host still knows it', () => {
  const item = { info: {}, infoAt: 1000 };
  assert.equal(downloadInfoIsFresh(item, 1, 2000), true);
  assert.equal(downloadInfoIsFresh(item, 1, 1000 + 6 * 60 * 1000), false);
  assert.equal(downloadInfoIsFresh(item, 40, 2000), false);
  assert.equal(downloadInfoIsFresh({}, 1, 2000), false);
});

test('jobPercent reaches 100 only when the job has finished', () => {
  const job = { status: 'running', totalBytes: 1000, uploadedBytes: 1000, completedFiles: 0, items: [1, 2] };
  assert.ok(jobPercent(job) < 100);
  assert.equal(Math.floor(jobPercent(job)), 99);
  assert.equal(jobPercent({ ...job, status: 'done' }), 100);
  assert.equal(jobPercent({ ...job, uploadedBytes: 250 }), 25);
  assert.equal(jobPercent({ ...job, totalBytes: 0, completedFiles: 1 }), 50);
});

// A stand-in for the transfers list that keeps what the rows would show.
function fakeQueue() {
  const log = [];
  return {
    log,
    job: null,
    track(fields) {
      this.job = { totalBytes: 0, uploadedBytes: 0, completedFiles: 0, failedFiles: 0, leftOut: 0, errorMessage: '', ...fields };
      return this.job;
    },
    setStatus(job, status) { job.status = status; log.push(status); },
    progress(job, bytes) { job.uploadedBytes = bytes; log.push(Math.round((bytes / job.totalBytes) * 100)); },
    finish(job, status) { job.status = status; log.push(status); },
  };
}

// Answers the host's API from handlers, and records the links the page clicks.
async function withHost(handlers, run) {
  const saved = { fetch: globalThis.fetch, document: globalThis.document, create: URL.createObjectURL, setTimeout: globalThis.setTimeout };
  const clicks = [];
  const calls = [];
  globalThis.document = {
    body: { append() {} },
    createElement: () => ({ remove() {}, click() { clicks.push([this.href, this.download]); } }),
  };
  globalThis.setTimeout = (fn, ms) => (ms >= 60000 ? 0 : saved.setTimeout(fn, 1));
  URL.createObjectURL = (blob) => { clicks.push(blob); return 'blob:x'; };
  globalThis.fetch = async (url, { method = 'GET', body, signal } = {}) => {
    const [path, query = ''] = url.split('?');
    const args = body ? JSON.parse(body) : Object.fromEntries(new URLSearchParams(query));
    calls.push([method, path, args]);
    const reply = await handlers[path](args, signal);
    if (reply instanceof Response) return reply;
    return new Response(JSON.stringify(reply.body ?? reply), { status: reply.status ?? 200 });
  };
  try {
    return await run({ clicks, calls });
  } finally {
    Object.assign(globalThis, { fetch: saved.fetch, document: saved.document, setTimeout: saved.setTimeout });
    URL.createObjectURL = saved.create;
  }
}

const bytesResponse = (chunks, headers = {}) => new Response(new ReadableStream({
  start(c) {
    for (const chunk of chunks) {
      if (chunk instanceof Error) c.error(chunk);
      else c.enqueue(new Uint8Array(chunk));
    }
    if (!chunks.some((x) => x instanceof Error)) c.close();
  },
}), { headers });

test('a small file is fetched by the page and saved under its name', async () => {
  await withHost({
    '/api/files/fetch': () => ({ token: 'a b', name: 'notes.txt', bytes: 4 }),
    '/api/files/download': ({ token }) => {
      assert.equal(token, 'a b');
      return bytesResponse([1, 3].map((n) => Array(n).fill(65)), { 'content-length': '4' });
    },
  }, async ({ clicks, calls }) => {
    const queue = fakeQueue();
    const status = await createDownloader(queue)([{ name: 'notes.txt', path: 'Documents/notes.txt', dir: false, size: 4 }]);
    assert.equal(status, 'done');
    assert.deepEqual(calls[0], ['POST', '/api/files/fetch', { path: 'Documents/notes.txt' }]);
    assert.equal(await clicks[0].text(), 'AAAA');
    assert.deepEqual(clicks[1], ['blob:x', 'notes.txt']);
    assert.deepEqual(queue.log.filter(Number.isFinite), [25, 100, 100]);
    assert.equal(queue.job.totalBytes, 4);
  });
});

test('a folder is asked for as a ZIP and reports what was left out', async () => {
  await withHost({
    '/api/files/fetch': () => ({ token: 't', name: 'Photos.zip', bytes: 2000, files: 3, skipped: 2 }),
    '/api/files/progress': () => ({ state: 'done', total: 2000, read: 2000, sent: 100, queued: 0 }),
    '/api/files/download': () => bytesResponse([Array(100).fill(1)]),
  }, async ({ clicks, calls }) => {
    const queue = fakeQueue();
    assert.equal(await createDownloader(queue)([{ name: 'Photos', path: 'Photos', dir: true, size: 0 }]), 'done');
    assert.deepEqual(calls[0][2], { path: 'Photos', zip: true });
    assert.equal(calls.filter((c) => c[1] === '/api/files/fetch').length, 1, 'the folder is counted once');
    assert.deepEqual(queue.job.topLevelNames, [{ name: 'Photos.zip', isDir: true }]);
    assert.equal(queue.job.totalBytes, 2000);
    assert.equal(queue.job.leftOut, 2);
    assert.deepEqual(clicks[1], ['blob:x', 'Photos.zip']);
  });
});

test('a download that is cut off fails and saves nothing; the others still arrive', async () => {
  await withHost({
    '/api/files/fetch': ({ path }) => (path === 'gone.txt'
      ? { status: 404, body: { error: 'That file no longer exists.' } }
      : { token: path, name: path, bytes: 4 }),
    '/api/files/download': ({ token }) => bytesResponse(
      token === 'cut.txt' ? [[65], new Error('reset')] : [[65, 65, 65, 65]], { 'content-length': '4' }),
  }, async ({ clicks }) => {
    const queue = fakeQueue();
    const status = await createDownloader(queue)(['gone.txt', 'cut.txt', 'ok.txt']
      .map((name) => ({ name, path: name, dir: false, size: 4 })));
    assert.equal(status, 'error');
    assert.equal(queue.job.failedFiles, 2);
    assert.equal(queue.job.completedFiles, 1);
    assert.equal(queue.job.errorMessage, 'That file no longer exists.');
    assert.deepEqual(clicks.filter(Array.isArray), [['blob:x', 'ok.txt']]);
  });
});

test('a big file goes to the browser, with the progress the host reports', async () => {
  const total = IN_PAGE_LIMIT * 4;
  const reports = [
    { state: 'waiting', total, read: 0, sent: 0, queued: 0 },
    { state: 'running', total, read: total / 2, sent: total / 2, queued: total / 4 },
    { state: 'running', total, read: total, sent: total, queued: total / 4 },
    { state: 'done', total, read: total, sent: total, queued: 0 },
  ];
  await withHost({
    '/api/files/fetch': () => ({ token: 'big', name: 'movie.mkv', bytes: total }),
    '/api/files/progress': () => reports.shift(),
  }, async ({ clicks }) => {
    const queue = fakeQueue();
    assert.equal(await createDownloader(queue)([{ name: 'movie.mkv', path: 'movie.mkv', dir: false, size: total }]), 'done');
    assert.deepEqual(clicks, [['/api/files/download?token=big', 'movie.mkv']]);
    assert.deepEqual(queue.log.filter(Number.isFinite), [25, 75, 100]);
    assert.equal(queue.job.handedOver, true);
  });
});

test('cancelling tells the host to stop a download the browser is making', async () => {
  const total = IN_PAGE_LIMIT * 4;
  await withHost({
    '/api/files/fetch': () => ({ token: 'big', name: 'movie.mkv', bytes: total }),
    '/api/files/progress': () => ({ state: 'running', total, read: 1, sent: 1, queued: 0 }),
    '/api/files/cancel': () => ({ state: 'cancelled', total, read: 1, sent: 1, queued: 0 }),
  }, async ({ calls }) => {
    const queue = fakeQueue();
    const done = createDownloader(queue)([{ name: 'movie.mkv', path: 'movie.mkv', dir: false, size: total }]);
    while (!calls.some((c) => c[1] === '/api/files/progress')) await new Promise((r) => setImmediate(r));
    queue.job.onCancel();
    assert.equal(await done, 'cancelled');
    assert.deepEqual(calls.filter((c) => c[1] === '/api/files/cancel'), [['POST', '/api/files/cancel', { token: 'big' }]]);
  });
});

const hangingDownload = (signal) => new Response(new ReadableStream({
  start(c) { signal.addEventListener('abort', () => c.error(new Error('aborted'))); },
}));
const tick = () => new Promise((r) => setImmediate(r));
const cancelled = (calls) => calls.filter((c) => c[1] === '/api/files/cancel').map((c) => c[2].token).sort();

test('cancelling stops the links of downloads the page fetches and of folders not started yet', async () => {
  await withHost({
    '/api/files/fetch': ({ path }) => ({ token: path, name: `${path}.zip`, bytes: 10 }),
    '/api/files/progress': () => ({ state: 'running', total: 10, read: 1, sent: 1, queued: 0 }),
    '/api/files/download': (_args, signal) => hangingDownload(signal),
    '/api/files/cancel': () => ({}),
  }, async ({ calls }) => {
    const queue = fakeQueue();
    const done = createDownloader(queue)(['Photos', 'Music']
      .map((name) => ({ name, path: name, dir: true, size: 0 })));
    while (!calls.some((c) => c[1] === '/api/files/download')) await tick();
    queue.job.onCancel();
    assert.equal(await done, 'cancelled');
    assert.deepEqual(cancelled(calls), ['Music', 'Photos']);
  });
});

test('a link that arrives after the download was cancelled is stopped too', async () => {
  let answer;
  await withHost({
    '/api/files/fetch': ({ path }) => new Promise((resolve) => { answer = () => resolve({ token: path, name: path, bytes: 4 }); }),
    '/api/files/cancel': () => ({}),
  }, async ({ calls }) => {
    const queue = fakeQueue();
    const done = createDownloader(queue)([{ name: 'Photos', path: 'Photos', dir: true, size: 0 }]);
    while (!answer) await tick();
    queue.job.onCancel();
    answer();
    assert.equal(await done, 'cancelled');
    for (let i = 0; i < 200 && !cancelled(calls).length; i++) await tick();
    assert.deepEqual(cancelled(calls), ['Photos']);
  });
});
