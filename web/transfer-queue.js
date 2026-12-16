import { api } from './api.js';
import { localizeError, t } from './i18n.js';

const $ = (id) => document.getElementById(id);

const MAX_CONCURRENT_UPLOADS = 2;
const SMALL_FILE_THRESHOLD = 5 * 1024 * 1024;
const TINY_JOB_MAX_BYTES = 10 * 1024 * 1024;
const TINY_JOB_MAX_FILES = 5;
const QUEUE_PROMOTE_MS = 500;
const DONE_AUTO_DISMISS_MS = 4000;
const LEFT_OUT_DISMISS_MS = 15000;

// RemoteX: statuses in which a job is still working and can be cancelled.
const ACTIVE = new Set(['queued', 'preparing', 'waiting', 'running']);
const isActive = (job) => ACTIVE.has(job.status);

// How far a job is, from 0 to 100. Below 100 until it has really finished.
export function jobPercent(job) {
  if (job.status === 'done' || job.status === 'committing') return 100;
  const part = job.totalBytes > 0
    ? job.uploadedBytes / job.totalBytes
    : job.completedFiles / Math.max(1, job.items.length);
  return Math.max(0, Math.min(99.9, part * 100));
}

export function formatBytes(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

function formatSpeed(bps) {
  if (!Number.isFinite(bps) || bps <= 0) return '';
  return formatBytes(bps) + '/s';
}

function formatEta(sec) {
  if (!Number.isFinite(sec) || sec <= 0) return '';
  const s = Math.max(1, Math.round(sec));
  if (s < 60) return t('transfer.etaSeconds', { s });
  return t('transfer.etaMinutes', { m: Math.floor(s / 60), s: s % 60 });
}

function makeTransferId() {
  return `tr-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
}

function sendUploadXhr({ file, isDir = false, name = '', relPath, destination, destPath = '', transferId, onProgress, onRegister }) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    if (onRegister) onRegister(xhr);
    xhr.open('POST', '/api/files/upload');
    const leafName = isDir ? (name || 'folder') : (file?.name || name || 'file');
    xhr.setRequestHeader('X-Filename', encodeURIComponent(leafName));
    if (isDir) xhr.setRequestHeader('X-Entry-Type', 'directory');
    if (relPath) xhr.setRequestHeader('X-Relative-Path', encodeURIComponent(relPath));
    if (transferId) xhr.setRequestHeader('X-Transfer-Id', transferId);
    xhr.setRequestHeader('X-Destination', destination);
    if (destination === 'folder' && destPath) {
      xhr.setRequestHeader('X-Destination-Path', encodeURIComponent(destPath));
    }
    xhr.upload.onprogress = (e) => {
      if (onProgress && e.lengthComputable) onProgress(e.loaded, e.total);
    };
    xhr.onload = () => {
      if (xhr.status >= 200 && xhr.status < 300) {
        try {
          resolve(JSON.parse(xhr.responseText));
        } catch {
          resolve({ name: leafName, path: relPath || leafName });
        }
      } else {
        let message = t('transfer.uploadFailed');
        try {
          const parsed = JSON.parse(xhr.responseText);
          if (parsed?.error) message = localizeError(parsed.error, parsed.code, xhr.status);
        } catch {}
        reject(new Error(message));
      }
    };
    xhr.onerror = () => reject(new Error(t('transfer.networkError')));
    xhr.onabort = () => reject(Object.assign(new Error(t('transfer.cancelled')), { aborted: true }));
    xhr.send(isDir ? null : file);
  });
}

export async function uploadPastedFiles(files) {
  const transferId = makeTransferId();
  const uploadedPaths = [];
  for (const file of files) {
    const res = await sendUploadXhr({
      file,
      relPath: '',
      destination: 'clipboard',
      transferId,
    });
    uploadedPaths.push(res?.path || `${transferId}/${res?.name || file.name}`);
  }
  if (uploadedPaths.length > 0) {
    await api('/api/clipboard', 'POST', { files: uploadedPaths });
  }
}

export function createTransferQueue(showTransferToast, commitDroppedFiles) {
  const jobs = [];
  const rows = new Map(); // job -> its elements in the list
  let nextJobId = 0;
  let activeUploads = 0;
  let queueCollapsed = false;
  let renderScheduled = false;

  const queueEl = $('transferQueue');
  const queueTitleEl = $('transferQueueTitle');
  const queueListEl = $('transferQueueList');
  const queueToggleEl = $('transferQueueToggle');

  if (queueToggleEl) {
    queueToggleEl.onclick = () => {
      queueCollapsed = !queueCollapsed;
      queueEl.classList.toggle('collapsed', queueCollapsed);
      queueToggleEl.setAttribute('aria-expanded', String(!queueCollapsed));
      queueToggleEl.setAttribute('aria-label', queueCollapsed ? t('transfer.expand') : t('transfer.collapse'));
    };
  }

  function destinationBadgeLabel(job) {
    if (job.kind === 'download') return t('transfer.thisDevice');
    if (job.destination === 'folder' && job.targetLabel) return job.targetLabel;
    if (job.destination === 'desktop') return t('drop.desktop.title');
    if (job.destination === 'clipboard') return job.autoPaste?.appLabel || t('drop.clipboard.title');
    return t('drop.downloads.title');
  }

  function destinationDoneLabel(job) {
    if (job.kind === 'download') return t(job.handedOver ? 'transfer.handedOver' : 'transfer.downloaded');
    if (job.destination === 'folder' && job.targetLabel) return t('transfer.savedToFolder', { name: job.targetLabel });
    if (job.destination === 'desktop') return t('transfer.savedToDesktop');
    if (job.destination === 'clipboard') return t('transfer.copiedToClipboard');
    return t('transfer.savedToDownloads');
  }

  function jobSummaryName(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1) {
      return roots[0].isDir ? `${roots[0].name}/` : roots[0].name;
    }
    return t('transfer.fileCount', { count: job.items.length });
  }

  function jobTitle(job) {
    const roots = job.topLevelNames;
    if (job.kind === 'download') {
      return roots.length === 1
        ? roots[0].name
        : t('transfer.itemsProgress', { count: roots.length, done: job.completedFiles });
    }
    if (roots.length === 1 && !roots[0].isDir && job.items.length === 1) {
      return roots[0].name;
    }
    if (roots.length === 1 && roots[0].isDir) {
      return t('transfer.folderProgress', {
        name: roots[0].name,
        done: job.completedFiles,
        total: job.items.length,
      });
    }
    return t('transfer.multiProgress', {
      count: roots.length,
      done: job.completedFiles,
      total: job.items.length,
    });
  }

  function toastDoneMessage(job) {
    const summary = jobSummaryName(job);
    if (job.destination === 'folder' && job.targetLabel) {
      return t('transfer.toastSavedFolder', { name: job.targetLabel, summary });
    }
    if (job.destination === 'desktop') return t('transfer.toastSavedDesktop', { summary });
    if (job.destination === 'clipboard') {
      if (job.autoPaste) {
        if (job.pasted) return t('transfer.toastPastedInto', { name: job.autoPaste.appLabel, summary });
        return t('transfer.toastPasteManual', { shortcut: job.autoPaste.pasteShortcut || 'Ctrl+V' });
      }
      return t('transfer.toastCopiedClipboard', { summary });
    }
    return t('transfer.toastSavedDownloads', { summary });
  }

  // RemoteX: tell the job's owner (the Files panel) once it has finished, failed or been cancelled.
  function settle(job) {
    const cb = job.onSettled;
    job.onSettled = null;
    try { cb?.(job.status); } catch {}
  }

  function removeJob(job) {
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    const idx = jobs.indexOf(job);
    if (idx !== -1) jobs.splice(idx, 1);
    scheduleRenderQueue();
  }

  function cancelJob(job) {
    if (job.status === 'committing') return;
    if (!isActive(job)) {
      removeJob(job);
      return;
    }
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    job.status = 'cancelled';
    for (const item of job.items) {
      if (item.status === 'pending') item.status = 'cancelled';
    }
    for (const xhr of Array.from(job.xhrs)) {
      try { xhr.abort(); } catch {}
    }
    job.xhrs.clear();
    job.onCancel?.();
    settle(job);
    scheduleRenderQueue();
    job.dismissTimer = setTimeout(() => removeJob(job), DONE_AUTO_DISMISS_MS);
    pumpScheduler();
  }

  function scheduleRenderQueue() {
    if (renderScheduled) return;
    renderScheduled = true;
    requestAnimationFrame(() => {
      renderScheduled = false;
      renderQueue();
    });
  }

  function renderQueue() {
    if (!queueEl || !queueListEl) return;
    const visible = jobs.filter((j) => j.showInQueue);
    if (visible.length === 0) {
      queueEl.hidden = true;
      queueListEl.textContent = '';
      rows.clear();
      return;
    }
    queueEl.hidden = false;
    const activeCount = visible.filter((j) => isActive(j) || j.status === 'committing').length;
    queueTitleEl.textContent = activeCount > 0
      ? t('transfer.queueTitle', { active: activeCount })
      : t('transfer.queueDone');

    // Keep each row's elements, so the bar moves from where it was instead of starting over.
    for (const [job, row] of rows) {
      if (visible.includes(job)) continue;
      row.el.remove();
      rows.delete(job);
    }
    for (const job of visible) {
      let row = rows.get(job);
      if (!row) {
        row = createRow(job);
        rows.set(job, row);
        queueListEl.append(row.el);
      }
      updateRow(job, row);
    }
  }

  function createRow(job) {
    const make = (tag, className, ...children) => {
      const node = document.createElement(tag);
      node.className = className;
      node.append(...children);
      return node;
    };
    const arrow = make('span', 'tqArrow', job.kind === 'download' ? '↓' : '↑');
    arrow.setAttribute('aria-hidden', 'true');
    const badge = make('span', `tqBadge dest-${job.kind === 'download' ? 'device' : job.destination}`,
      arrow, destinationBadgeLabel(job));
    const title = make('span', 'tqTitle');
    const btn = make('button', 'tqCancel', '×');
    btn.type = 'button';
    btn.onclick = () => cancelJob(job);
    const fill = make('div', 'tqFill');
    const track = make('div', 'tqTrack', fill);
    track.setAttribute('role', 'progressbar');
    track.setAttribute('aria-valuemin', '0');
    track.setAttribute('aria-valuemax', '100');
    const pct = make('span', 'tqPct');
    const size = make('span', 'tqSize');
    const right = make('span', 'tqMetaRight');
    const el = make('div', 'tqRow', make('div', 'tqTop', badge, title, btn), track,
      make('div', 'tqMeta', make('span', 'tqMetaLeft', pct, size), right));
    return { el, title, btn, fill, track, pct, size, right };
  }

  function updateRow(job, row) {
    const { status } = job;
    const moving = status === 'running' || status === 'committing';
    const unknown = status === 'preparing' || status === 'waiting';
    row.el.className = `tqRow status-${status}${unknown ? ' indeterminate' : ''}`;

    row.title.textContent = jobTitle(job);
    row.title.title = row.title.textContent;
    row.track.setAttribute('aria-label', row.title.textContent);
    row.btn.hidden = status === 'committing';
    row.btn.disabled = status === 'committing';
    row.btn.setAttribute('aria-label', isActive(job) ? t('transfer.cancel') : t('toast.dismiss'));

    const pct = jobPercent(job);
    if (unknown) {
      row.fill.style.transform = '';
      row.track.removeAttribute('aria-valuenow');
    } else {
      row.fill.style.transform = `translateX(${pct - 100}%)`;
      row.track.setAttribute('aria-valuenow', String(Math.floor(pct)));
    }

    const right = [];
    let left = '';
    let help = '';
    row.pct.textContent = moving ? `${Math.floor(pct)}%` : (status === 'done' ? '✓' : '');
    if (moving) {
      left = job.totalBytes > 0
        ? `${formatBytes(job.uploadedBytes)} / ${formatBytes(job.totalBytes)}`
        : `${job.completedFiles}/${job.items.length}`;
      right.push(formatSpeed(job.speedBps), formatEta(job.etaSec));
    } else if (status === 'preparing') {
      left = t('transfer.preparing');
    } else if (status === 'waiting') {
      left = t('transfer.waitingBrowser');
    } else if (status === 'done') {
      left = destinationDoneLabel(job);
      right.push(formatBytes(job.totalBytes));
    } else if (status === 'cancelled') {
      left = t('transfer.cancelled');
    } else {
      left = job.errorMessage || t('transfer.uploadFailed');
      if (job.kind === 'download' && job.items.length > 1) {
        left = t('transfer.someFailed', { failed: job.failedFiles, count: job.items.length, message: left });
      }
    }
    if (job.leftOut > 0 && (status === 'done' || status === 'error')) {
      right.unshift(t('transfer.leftOut', { count: job.leftOut }));
      help = t('transfer.leftOutHelp');
    }
    row.size.textContent = left;
    row.size.title = left;
    row.right.textContent = right.filter(Boolean).join(' · ');
    row.right.title = help;
  }

  function updateJobProgress(job) {
    let uploaded = 0;
    for (const item of job.items) uploaded += item.uploadedBytes;
    setMoved(job, uploaded);
  }

  function setMoved(job, bytes) {
    job.uploadedBytes = Math.min(job.totalBytes, bytes);
    const now = performance.now();
    const dtMs = now - job.lastSampleAt;
    if (dtMs >= 250) {
      const deltaBytes = Math.max(0, job.uploadedBytes - job.lastSampleBytes);
      const instBps = (deltaBytes * 1000) / dtMs;
      job.speedBps = job.speedBps === 0 ? instBps : (job.speedBps * 0.7 + instBps * 0.3);
      job.lastSampleAt = now;
      job.lastSampleBytes = job.uploadedBytes;
      const remaining = Math.max(0, job.totalBytes - job.uploadedBytes);
      job.etaSec = job.speedBps > 0 ? remaining / job.speedBps : null;
    }
    if (job.showInQueue) scheduleRenderQueue();
  }

  async function finalizeJob(job) {
    if (job.status !== 'running') return;
    clearTimeout(job.queueTimer);

    if (job.destination === 'clipboard' && job.failedFiles === 0 && job.clipboardPaths.size > 0) {
      job.status = 'committing';
      if (job.showInQueue) scheduleRenderQueue();
      try {
        job.pasted = await commitDroppedFiles(Array.from(job.clipboardPaths), job.autoPaste);
      } catch (err) {
        job.failedFiles++;
        job.errorMessage = err.message;
      }
    }

    if (job.status !== 'running' && job.status !== 'committing') return;

    if (job.failedFiles > 0) {
      job.status = 'error';
      job.showInQueue = true;
      scheduleRenderQueue();
      settle(job);
      return;
    }

    job.status = 'done';
    job.uploadedBytes = job.totalBytes;
    job.etaSec = 0;
    settle(job);

    if (!job.showInQueue) {
      removeJob(job);
      showTransferToast(toastDoneMessage(job), { autoHideMs: 2500 });
    } else {
      showFinished(job);
    }
  }

  function showFinished(job) {
    scheduleRenderQueue();
    // Leave more time to read that something was left out. Errors stay until dismissed.
    if (job.status === 'done') {
      job.dismissTimer = setTimeout(() => removeJob(job), job.leftOut ? LEFT_OUT_DISMISS_MS : DONE_AUTO_DISMISS_MS);
    }
  }

  function pickNextPendingItem() {
    let best = null;
    for (const job of jobs) {
      if (job.status !== 'running') continue;
      for (const item of job.items) {
        if (item.status !== 'pending') continue;
        if (!best) {
          best = { job, item };
          continue;
        }
        const candSmall = item.size < SMALL_FILE_THRESHOLD;
        const bestSmall = best.item.size < SMALL_FILE_THRESHOLD;
        if (candSmall !== bestSmall) {
          if (candSmall) best = { job, item };
          continue;
        }
        if (item.size < best.item.size) {
          best = { job, item };
        }
      }
    }
    return best;
  }

  function pumpScheduler() {
    while (activeUploads < MAX_CONCURRENT_UPLOADS) {
      const next = pickNextPendingItem();
      if (!next) break;
      const { job, item } = next;
      item.status = 'uploading';
      activeUploads++;

      let xhrRef = null;
      sendUploadXhr({
        file: item.file,
        isDir: Boolean(item.isDir),
        name: item.name,
        relPath: item.relPath,
        destination: job.destination,
        destPath: job.destPath,
        transferId: job.transferId,
        onRegister: (xhr) => {
          xhrRef = xhr;
          job.xhrs.add(xhr);
        },
        onProgress: (loaded) => {
          if (job.status !== 'running') return;
          item.uploadedBytes = item.size > 0 ? Math.min(item.size, loaded) : loaded;
          updateJobProgress(job);
        },
      })
        .then((res) => {
          if (job.status !== 'running') return;
          item.status = 'done';
          item.uploadedBytes = item.size;
          job.completedFiles++;
          if (job.destination === 'clipboard') {
            if (item.isTopDir) {
              job.clipboardPaths.add(`${job.transferId}/${item.topLevel}`);
            } else {
              const stored = res?.path || `${job.transferId}/${res?.name || item.file.name}`;
              job.clipboardPaths.add(stored);
            }
          }
          updateJobProgress(job);
        })
        .catch((err) => {
          if (err?.aborted || job.status !== 'running') return;
          item.status = 'error';
          job.failedFiles++;
          if (!job.errorMessage) job.errorMessage = err.message;
          updateJobProgress(job);
        })
        .finally(() => {
          if (xhrRef) job.xhrs.delete(xhrRef);
          activeUploads = Math.max(0, activeUploads - 1);
          if (job.status === 'running' && job.completedFiles + job.failedFiles >= job.items.length) {
            void finalizeJob(job);
          }
          pumpScheduler();
        });
    }
  }

  function newJob(fields) {
    const now = performance.now();
    return {
      id: ++nextJobId,
      kind: 'upload',
      destination: '',
      onSettled: null,
      onCancel: null,
      pasted: false,
      items: [],
      topLevelNames: [],
      totalBytes: 0,
      uploadedBytes: 0,
      completedFiles: 0,
      failedFiles: 0,
      leftOut: 0,
      handedOver: false,
      status: 'running',
      errorMessage: '',
      startedAt: now,
      lastSampleAt: now,
      lastSampleBytes: 0,
      speedBps: 0,
      etaSec: null,
      xhrs: new Set(),
      clipboardPaths: new Set(),
      showInQueue: false,
      queueTimer: null,
      dismissTimer: null,
      ...fields,
    };
  }

  // RemoteX: show a job that something else runs (a download). Its owner updates the job
  // through these; a cancelled job stays cancelled.
  function track(fields) {
    const job = newJob({ ...fields, showInQueue: true });
    jobs.push(job);
    scheduleRenderQueue();
    return job;
  }

  function setStatus(job, status) {
    if (!isActive(job) || job.status === status) return;
    job.status = status;
    job.lastSampleAt = performance.now(); // waiting doesn't count towards the speed
    scheduleRenderQueue();
  }

  function progress(job, bytes) {
    if (isActive(job)) setMoved(job, Math.max(job.uploadedBytes, bytes));
  }

  function finish(job, status) {
    if (!isActive(job)) return;
    job.status = status;
    if (status === 'done') job.uploadedBytes = job.totalBytes;
    settle(job);
    showFinished(job);
  }

  function enqueueDropJob(items, topLevelNames, destination, { destPath = '', targetLabel = '', autoPaste = null, onSettled = null, showNow = false } = {}) {
    const totalBytes = items.reduce((sum, it) => sum + it.size, 0);
    const isLargeOrMany = showNow || totalBytes >= TINY_JOB_MAX_BYTES || items.length >= TINY_JOB_MAX_FILES;

    const job = newJob({
      transferId: makeTransferId(),
      destination,
      destPath,
      targetLabel,
      autoPaste,
      onSettled,
      items,
      topLevelNames,
      totalBytes,
      showInQueue: isLargeOrMany,
    });

    jobs.push(job);
    if (isLargeOrMany) {
      scheduleRenderQueue();
    } else {
      job.queueTimer = setTimeout(() => {
        if (job.status === 'running') {
          job.showInQueue = true;
          scheduleRenderQueue();
        }
      }, QUEUE_PROMOTE_MS);
    }
    pumpScheduler();
  }

  return { enqueueDropJob, track, setStatus, progress, finish };
}
