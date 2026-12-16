// RemoteX file browser: a Files panel that lists folders on the remote computer, copies
// files from this device into the folder shown, and downloads remote files and folders (as
// ZIP files) to this device. Progress is shown in the transfers list.
import { api } from './api.js';
import { t } from './i18n.js';
import { formatBytes } from './transfer-queue.js';

const PATH_KEY = 'remotex.files.path';
const HIDDEN_KEY = 'remotex.files.hidden';

export function joinPath(dir, name) {
  return dir ? `${dir}/${name}` : name;
}

export function parentPath(path) {
  const i = path.lastIndexOf('/');
  return i < 0 ? '' : path.slice(0, i);
}

// [{ label, path }] from the home folder down to path.
export function breadcrumbs(path, homeLabel) {
  const crumbs = [{ label: homeLabel, path: '' }];
  let acc = '';
  for (const part of path.split('/').filter(Boolean)) {
    acc = joinPath(acc, part);
    crumbs.push({ label: part, path: acc });
  }
  return crumbs;
}

// Folders first, then files, by name with numbers in order; hidden items only on request.
export function sortEntries(entries, showHidden) {
  const collator = new Intl.Collator(undefined, { numeric: true, sensitivity: 'base' });
  return entries
    .filter((e) => showHidden || !e.hidden)
    .sort((a, b) => (a.dir === b.dir ? collator.compare(a.name, b.name) : a.dir ? -1 : 1));
}

function readStore(storage, key, fallback) {
  try {
    const v = storage.getItem(key);
    return v === null ? fallback : v;
  } catch {
    return fallback;
  }
}

function writeStore(storage, key, value) {
  try { storage.setItem(key, value); } catch {}
}

function formatDate(seconds) {
  if (!Number.isFinite(seconds) || seconds <= 0) return '';
  const d = new Date(seconds * 1000);
  const sameYear = d.getFullYear() === new Date().getFullYear();
  return d.toLocaleDateString(undefined, sameYear
    ? { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' }
    : { year: 'numeric', month: 'short', day: 'numeric' });
}

function el(tag, css, text) {
  const n = document.createElement(tag);
  if (css) n.className = css;
  if (text) n.textContent = text;
  return n;
}

const ICON_FOLDER = 'M2 4.5a1.5 1.5 0 0 1 1.5-1.5h2.7l1.3 1.5h5A1.5 1.5 0 0 1 14 6v5.5a1.5 1.5 0 0 1-1.5 1.5h-9A1.5 1.5 0 0 1 2 11.5z';
const ICON_FILE = 'M4 1.75h5l3 3v9.5H4zM9 1.75v3h3';

function icon(pathData) {
  const ns = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(ns, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('aria-hidden', 'true');
  svg.setAttribute('class', 'filesIcon');
  const p = document.createElementNS(ns, 'path');
  p.setAttribute('d', pathData);
  svg.append(p);
  return svg;
}

export function installFiles({ button, panel, content, openPanel, closePanel, uploadToFolder, download, touchViewer, showToast }) {
  if (!button) return { refresh() {} };
  let state = null;       // { path, absPath, home, writable, entries, truncated }
  let selected = new Set();
  let generation = 0;
  let focusName = null;
  let busy = false;
  let showHidden = readStore(localStorage, HIDDEN_KEY, '0') === '1';
  let lastPath = readStore(sessionStorage, PATH_KEY, '');

  const isOpen = () => panel.open && panel.dataset.view === 'files';

  const filePicker = el('input');
  filePicker.type = 'file';
  filePicker.id = 'filesUploadInput';
  filePicker.multiple = true;
  filePicker.hidden = true;
  const folderPicker = el('input');
  folderPicker.type = 'file';
  folderPicker.id = 'filesUploadFolderInput';
  folderPicker.hidden = true;
  folderPicker.webkitdirectory = true;
  document.body.append(filePicker, folderPicker);

  for (const picker of [filePicker, folderPicker]) {
    picker.addEventListener('change', () => {
      const files = Array.from(picker.files || []);
      picker.value = '';
      if (files.length) startUpload([], files);
    });
  }

  function folderLabel() {
    if (!state) return '';
    return state.path ? state.path.split('/').pop() : t('files.home');
  }

  function startUpload(entries, files) {
    if (!state?.writable) {
      showToast?.(t('files.readOnly'), 4000);
      return;
    }
    const target = state.path;
    uploadToFolder({
      entries,
      files,
      destPath: state.absPath,
      label: folderLabel(),
      onSettled: () => {
        if (isOpen() && state && state.path === target) load(target, { keepSelection: true });
      },
    });
  }

  function entryNamed(name) {
    return state?.entries.find((e) => e.name === name);
  }

  function downloadEntries(names) {
    const items = names.map(entryNamed).filter(Boolean)
      .map((e) => ({ name: e.name, path: joinPath(state.path, e.name), dir: e.dir, size: e.size }));
    if (!items.length) return;
    download(items);
    selected = new Set();
    render();
  }

  async function load(path, { keepSelection = false } = {}) {
    const gen = ++generation;
    busy = true;
    if (!keepSelection) selected = new Set();
    render();
    try {
      const res = await api('/api/files/list', 'POST', { path });
      if (gen !== generation) return;
      state = {
        path: res.path || '',
        absPath: res.absPath || '',
        home: res.home || '',
        writable: Boolean(res.writable),
        entries: Array.isArray(res.entries) ? res.entries : [],
        truncated: Boolean(res.truncated),
        error: '',
      };
      const names = new Set(state.entries.map((e) => e.name));
      selected = new Set([...selected].filter((n) => names.has(n)));
      lastPath = state.path;
      writeStore(sessionStorage, PATH_KEY, lastPath);
    } catch (err) {
      if (gen !== generation) return;
      if (path && (err.status === 404 || err.status === 403) && !state) {
        // The remembered folder is gone: start again from home.
        lastPath = '';
        writeStore(sessionStorage, PATH_KEY, '');
        busy = false;
        load('');
        return;
      }
      state = { ...(state || { path, absPath: '', home: '', writable: false, entries: [], truncated: false }),
        error: err.message || t('files.loadFailed') };
    } finally {
      if (gen === generation) {
        busy = false;
        render();
      }
    }
  }

  function render() {
    if (!isOpen()) return;
    const scroll = content.querySelector('.filesList')?.scrollTop || 0;
    content.replaceChildren();
    const wrap = el('div', 'files');
    wrap.dataset.ownDrop = '';

    const head = el('div', 'filesHead');
    const crumbs = el('nav', 'filesCrumbs');
    crumbs.setAttribute('aria-label', t('files.location'));
    const trail = breadcrumbs(state?.path || '', t('files.home'));
    trail.forEach((c, i) => {
      if (i > 0) crumbs.append(el('span', 'filesSep', '›'));
      const b = el('button', 'filesCrumb', c.label);
      b.type = 'button';
      if (i === trail.length - 1) b.setAttribute('aria-current', 'location');
      b.onclick = () => load(c.path);
      crumbs.append(b);
    });
    const refresh = el('button', 'filesIconBtn', '↻');
    refresh.type = 'button';
    refresh.title = t('files.refresh');
    refresh.setAttribute('aria-label', t('files.refresh'));
    refresh.onclick = () => load(state?.path || '', { keepSelection: true });
    head.append(crumbs, refresh);

    const actions = el('div', 'filesActions');
    const up = el('button', '', t('files.up'));
    up.type = 'button';
    up.disabled = !state?.path;
    up.onclick = () => load(parentPath(state.path));
    const upload = el('button', 'filesPrimary', t('files.upload'));
    upload.type = 'button';
    upload.disabled = !state?.writable;
    upload.onclick = () => filePicker.click();
    actions.append(up, upload);
    if (!touchViewer) {
      const uploadDir = el('button', '', t('files.uploadFolder'));
      uploadDir.type = 'button';
      uploadDir.disabled = !state?.writable;
      uploadDir.onclick = () => folderPicker.click();
      actions.append(uploadDir);
    }
    const dl = el('button', 'filesPrimary', selected.size > 1
      ? t('files.downloadCount', { count: selected.size })
      : t(entryNamed([...selected][0])?.dir ? 'files.downloadZip' : 'files.download'));
    dl.type = 'button';
    dl.disabled = selected.size === 0;
    dl.onclick = () => downloadEntries([...selected]);
    actions.append(dl);

    const hiddenToggle = el('label', 'filesHidden');
    const box = el('input');
    box.type = 'checkbox';
    box.checked = showHidden;
    box.onchange = () => {
      showHidden = box.checked;
      writeStore(localStorage, HIDDEN_KEY, showHidden ? '1' : '0');
      if (!showHidden) {
        for (const e of state?.entries || []) if (e.hidden) selected.delete(e.name);
      }
      render();
    };
    hiddenToggle.append(box, document.createTextNode(t('files.showHidden')));
    actions.append(hiddenToggle);

    const list = el('ul', 'filesList');
    list.setAttribute('role', 'listbox');
    list.setAttribute('aria-multiselectable', 'true');
    list.setAttribute('aria-label', t('files.title'));
    const entries = sortEntries(state?.entries || [], showHidden);
    for (const entry of entries) {
      const row = el('li', 'filesRow' + (entry.dir ? ' dir' : ''));
      row.setAttribute('role', 'option');
      row.tabIndex = 0;
      row.dataset.name = entry.name;
      const isSel = selected.has(entry.name);
      row.setAttribute('aria-selected', String(isSel));
      const toggle = () => {
        if (selected.has(entry.name)) selected.delete(entry.name);
        else selected.add(entry.name);
        render();
      };
      // Clicking a folder opens it, so selecting one needs its own target. The row itself
      // says whether it's selected; the keyboard selects with Space.
      const check = el('span', 'filesCheck');
      check.title = t('files.select', { name: entry.name });
      check.setAttribute('aria-hidden', 'true');
      check.onclick = (e) => {
        e.stopPropagation();
        toggle();
      };
      check.ondblclick = (e) => e.stopPropagation();
      row.append(check);
      row.append(icon(entry.dir ? ICON_FOLDER : ICON_FILE));
      row.append(el('span', 'filesName', entry.name));
      row.append(el('span', 'filesSize', entry.dir ? '' : formatBytes(entry.size)));
      row.append(el('span', 'filesDate', formatDate(entry.mtime)));
      const activate = () => {
        if (entry.dir) {
          load(joinPath(state.path, entry.name));
        } else {
          toggle();
        }
      };
      row.onclick = activate;
      row.ondblclick = () => {
        if (entry.dir) return;
        selected.add(entry.name);
        render();
        downloadEntries([entry.name]);
      };
      row.onkeydown = (e) => {
        if (e.key === 'Enter' || e.key === ' ') {
          e.preventDefault();
          const open = entry.dir && e.key === 'Enter';
          focusName = open ? null : entry.name;
          if (open) activate();
          else toggle();
        }
      };
      list.append(row);
    }

    const status = el('div', 'filesStatus');
    status.setAttribute('role', 'status');
    if (busy && !state) status.textContent = t('files.loading');
    else if (state?.error) {
      status.textContent = state.error;
      status.classList.add('error');
    } else if (!entries.length) status.textContent = t('files.empty');
    else {
      const parts = [entries.length === 1 ? t('files.itemOne') : t('files.itemCount', { count: entries.length })];
      if (selected.size) parts.push(t('files.selectedCount', { count: selected.size }));
      if (state?.truncated) parts.push(t('files.truncated'));
      if (!state?.writable) parts.push(t('files.readOnlyShort'));
      status.textContent = parts.join(' · ');
    }
    wrap.classList.toggle('busy', busy);

    const hint = el('div', 'filesHint', touchViewer ? t('files.hintTouch') : t('files.hint'));
    wrap.append(head, actions, list, status, hint);
    content.append(wrap);
    list.scrollTop = scroll;
    if (focusName !== null) {
      const row = [...list.children].find((r) => r.dataset.name === focusName);
      focusName = null;
      row?.focus({ preventScroll: true });
    } else if (document.activeElement === document.body && entries.length) {
      list.firstElementChild?.focus({ preventScroll: true });
    }
  }

  // Files dropped on the panel go to the folder shown, not to the desktop under it.
  panel.addEventListener('dragover', (e) => {
    if (!isOpen() || !Array.from(e.dataTransfer?.types || []).includes('Files')) return;
    e.preventDefault();
    e.dataTransfer.dropEffect = state?.writable ? 'copy' : 'none';
    content.querySelector('.files')?.classList.add('dropping');
  });
  panel.addEventListener('dragleave', (e) => {
    if (!panel.contains(e.relatedTarget)) content.querySelector('.files')?.classList.remove('dropping');
  });
  panel.addEventListener('drop', (e) => {
    if (!isOpen() || !Array.from(e.dataTransfer?.types || []).includes('Files')) return;
    e.preventDefault();
    content.querySelector('.files')?.classList.remove('dropping');
    // Read the entries now: the DataTransfer is emptied once the handler returns.
    const entries = Array.from(e.dataTransfer?.items || [])
      .map((item) => (typeof item.webkitGetAsEntry === 'function' ? item.webkitGetAsEntry() : null))
      .filter(Boolean);
    const files = Array.from(e.dataTransfer?.files || []);
    startUpload(entries, files);
  });

  panel.addEventListener('close', () => {
    generation++;
    busy = false;
    delete panel.dataset.view;
  });

  button.onclick = () => {
    if (!openPanel(t('files.title'), button)) return;
    panel.dataset.view = 'files';
    load(state?.path ?? lastPath);
  };

  return {
    refresh: () => { if (isOpen()) load(state?.path || ''); },
    close: () => { if (isOpen()) closePanel(); },
  };
}
