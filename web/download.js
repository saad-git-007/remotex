// RemoteX: downloads from the remote computer, shown in the transfers list.
//
// Up to IN_PAGE_LIMIT the page fetches the file itself, so the bar counts exactly what has
// arrived, then hands the finished file to the browser to save. Anything bigger goes to
// the browser's own downloader, which writes to disk as it goes. A page can't watch that,
// so the host reports how far it has got. Folders arrive as ZIP files the host makes while
// sending; their final size isn't known in advance, so the bar counts the folder's files.
import { api } from './api.js';
import { t } from './i18n.js';

export const IN_PAGE_LIMIT = 64 * 1024 * 1024;
const POLL_MS = 400;
const WAITING_AFTER_MS = 1500;
const LOST_CONTACT_MS = 20000;
const INFO_MAX_AGE_MS = 5 * 60 * 1000;
const MAX_PREPARED = 32; // the host remembers 64 links at a time

// How much of a download has arrived, from 0 to 1. The host's report gives the share of the
// files it has read (read of total) and how much of what it sent is still on its way.
// received is what this page has counted itself, when it can.
export function downloadFraction({ total, read, sent, queued = 0 }, received = sent - queued) {
  if (!(total > 0) || !(sent > 0)) return 0;
  return Math.max(0, Math.min(1, (read / total) * Math.min(1, received / sent)));
}

export function downloadInfoIsFresh(item, preparedCount, now) {
  return Boolean(item.info) && preparedCount <= MAX_PREPARED && now - item.infoAt < INFO_MAX_AGE_MS;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const stopped = () => new Error(t('transfer.downloadStopped'));
const tokenUrl = (path, token) => `${path}?token=${encodeURIComponent(token)}`;
// Makes a prepared link useless on the host at once, rather than when it expires.
const cancelLink = (info) => {
  if (info?.token) api('/api/files/cancel', 'POST', { token: info.token }).catch(() => {});
};

function clickLink(href, name) {
  const link = document.createElement('a');
  link.href = href;
  link.download = name;
  document.body.append(link);
  link.click();
  link.remove();
}

async function fetchInPage(info, zip, { signal, onFraction }) {
  const response = await fetch(tokenUrl('/api/files/download', info.token), { cache: 'no-store', signal });
  if (!response.ok || !response.body) {
    const data = await response.json().catch(() => ({}));
    throw new Error(data.error || t('files.downloadFailed'));
  }
  const total = Number(response.headers.get('content-length')) || info.bytes;
  const chunks = [];
  let received = 0;
  let report = null;
  let reading = true;
  if (zip) {
    (async () => {
      while (reading) {
        report = await api(tokenUrl('/api/files/progress', info.token)).catch(() => report);
        if (reading && report) onFraction(downloadFraction(report, received));
        await sleep(POLL_MS);
      }
    })();
  }
  const reader = response.body.getReader();
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(value);
      received += value.length;
      if (!zip && total > 0) onFraction(Math.min(1, received / total));
      else if (report) onFraction(downloadFraction(report, received));
    }
  } catch {
    throw stopped();
  } finally {
    reading = false;
  }
  const url = URL.createObjectURL(new Blob(chunks, { type: zip ? 'application/zip' : 'application/octet-stream' }));
  clickLink(url, info.name);
  setTimeout(() => URL.revokeObjectURL(url), 60000);
}

async function leaveToBrowser(info, { signal, onFraction, onWaiting }) {
  clickLink(tokenUrl('/api/files/download', info.token), info.name);
  const started = performance.now();
  let heardAt = started;
  while (!signal.aborted) {
    await sleep(POLL_MS);
    let report;
    try {
      report = await api(tokenUrl('/api/files/progress', info.token));
      heardAt = performance.now();
    } catch (err) {
      if (err.status === 404 || performance.now() - heardAt > LOST_CONTACT_MS) throw stopped();
      continue;
    }
    if (signal.aborted) return;
    if (report.state === 'done') return;
    if (report.state === 'failed' || report.state === 'cancelled') throw stopped();
    const waiting = report.state === 'waiting';
    onWaiting(waiting && performance.now() - started > WAITING_AFTER_MS);
    if (!waiting) onFraction(downloadFraction(report));
  }
}

// queue is the transfers list. Returns start(items), where each item is
// { name, path, dir, size } and path is relative to the remote home folder.
export function createDownloader(queue) {
  async function prepare(item, signal) {
    const info = await api('/api/files/fetch', 'POST', item.dir ? { path: item.path, zip: true } : { path: item.path });
    cancelLink(item.info); // a link prepared earlier and now replaced
    item.info = info;
    item.infoAt = performance.now();
    item.size = Number(info.bytes) || 0;
    if (signal.aborted) cancelLink(info); // cancelled while this one was being prepared
  }

  return async function start(list) {
    const items = list.map((item) => ({ ...item, size: Number(item.size) || 0 }));
    if (!items.length) return 'done';
    const abort = new AbortController();
    const job = queue.track({
      kind: 'download',
      status: 'preparing',
      items,
      topLevelNames: items.map(({ name, dir }) => ({ name: dir ? `${name}.zip` : name, isDir: dir })),
      // Every link prepared for this job stops working, whether its download has started,
      // finished in the page or not begun yet.
      onCancel: () => {
        abort.abort();
        for (const item of items) cancelLink(item.info);
      },
    });
    const { signal } = abort;
    const fail = (item, err) => {
      item.failed = true;
      job.failedFiles++;
      job.errorMessage ||= err.message;
    };
    const addUp = () => {
      job.totalBytes = items.reduce((sum, item) => sum + (item.failed ? 0 : item.size), 0);
    };

    // Folders first need counting, so the bar has a total from the start.
    const folders = items.filter((item) => item.dir);
    for (const item of folders) {
      if (signal.aborted) return 'cancelled';
      try {
        await prepare(item, signal);
        job.leftOut += Number(item.info.skipped) || 0;
      } catch (err) {
        fail(item, err);
      }
    }
    if (signal.aborted) return 'cancelled';
    addUp();
    queue.setStatus(job, 'running');

    let before = 0;
    for (const item of items) {
      if (item.failed) continue;
      try {
        if (!downloadInfoIsFresh(item, folders.length, performance.now())) await prepare(item, signal);
        if (signal.aborted) return 'cancelled';
        addUp();
        const hooks = {
          signal,
          onFraction: (f) => {
            if (!signal.aborted) queue.progress(job, before + item.size * f);
          },
          onWaiting: (waiting) => {
            if (!signal.aborted) queue.setStatus(job, waiting ? 'waiting' : 'running');
          },
        };
        if (item.size <= IN_PAGE_LIMIT) {
          await fetchInPage(item.info, item.dir, hooks);
        } else {
          job.handedOver = true;
          await leaveToBrowser(item.info, hooks);
        }
        if (signal.aborted) return 'cancelled';
        before += item.size;
        job.completedFiles++;
        queue.setStatus(job, 'running');
        queue.progress(job, before);
        // Browsers drop downloads that follow each other too quickly.
        if (items.length > 1) await sleep(300);
      } catch (err) {
        if (signal.aborted) return 'cancelled';
        fail(item, err);
        addUp();
      }
    }
    queue.finish(job, job.failedFiles > 0 ? 'error' : 'done');
    return job.status;
  };
}
