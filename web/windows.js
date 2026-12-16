// RemoteX: the Windows panel. Lists the remote desktop's windows and puts them in
// quarters, halves or full screen through /api/windows (Xorg hosts). It moves
// windows only; the remote computer's displays are never changed.
import { api } from './api.js';
import { t } from './i18n.js';

export const MAX_TILE = 4;
export const ZONE_BUTTONS = ['top-left', 'top-right', 'bottom-left', 'bottom-right', 'left', 'right', 'full'];
const REFRESH_MS = 3000;

/** Where tiling puts n windows, the topmost first. */
export function tilingZones(n) {
  if (n >= 4) return ['top-left', 'top-right', 'bottom-left', 'bottom-right'];
  if (n === 3) return ['left', 'top-right', 'bottom-right'];
  if (n === 2) return ['left', 'right'];
  return [];
}

/** The windows tiling arranges: the most recent ones on screen, never minimized ones. */
export function tileCandidates(windows) {
  return (windows || []).filter((w) => !w.minimized).slice(0, MAX_TILE);
}

export function tilePlacements(windows) {
  const picked = tileCandidates(windows);
  const zones = tilingZones(picked.length);
  return zones.map((zone, i) => ({ id: picked[i].id, zone }));
}

/**
 * What puts back the windows an arrangement moved: maximized ones full screen
 * again, the others on their old rectangle. In the same order, so the window
 * that was on top ends up on top again.
 */
export function undoPlacements(results) {
  return (results || [])
    .filter((r) => r && r.status === 'ok' && r.before)
    .map((r) => (r.before.maximized
      ? { id: r.id, zone: 'full' }
      : {
        id: r.id,
        zone: 'rect',
        x: Math.round(r.before.x),
        y: Math.round(r.before.y),
        width: Math.max(50, Math.round(r.before.width)),
        height: Math.max(50, Math.round(r.before.height)),
      }));
}

/** The window to act on: the one picked before if it's still open, else the focused one, else the topmost. */
export function pickSelection(windows, previous) {
  const list = windows || [];
  if (previous != null && list.some((w) => w.id === previous)) return previous;
  return (list.find((w) => w.active) || list[0])?.id ?? null;
}

export function zoneLabel(zone) {
  return zone ? t('windows.zone.' + zone) : '';
}

function el(tag, text, css) {
  const node = document.createElement(tag);
  if (text != null) node.textContent = text;
  if (css) node.className = css;
  return node;
}

/** A little screen with the zone filled in. */
function zoneIcon(zone, css = '') {
  const icon = el('span', null, 'zoneIcon ' + css);
  icon.setAttribute('aria-hidden', 'true');
  if (zone) icon.append(el('i', null, 'zone-' + zone));
  return icon;
}

/** Apps whose name, description or id contain every word of the query. */
export function filterApps(apps, query) {
  const words = String(query || '').toLowerCase().split(/\s+/).filter(Boolean);
  return (apps || []).filter((app) => {
    const text = [app.name, app.comment, app.id].filter(Boolean).join(' ').toLowerCase();
    return words.every((w) => text.includes(w));
  });
}

export function installWindows({
  button,
  panel,
  content,
  openPanel,
  closePanel,
  getDisplay,
  getHost = () => null,
  getFocusedDisplayId = () => null,
}) {
  if (!button) return { refresh() {}, openFor() {} };
  let state = null;         // the last /api/windows answer
  let selected = null;      // window id
  let lastUndo = null;      // placements that undo the last arrangement
  let busy = false;
  let message = '';
  let generation = 0;
  let timer = null;
  let target = null;        // on "All displays": the display picked here
  let apps = null;          // the /api/apps answer, read once each time the panel opens
  let appsError = '';
  let appQuery = '';
  let appsLoading = false;
  let launching = false;

  // The picker and the app search stay put while the window list refreshes under them.
  const topBox = el('div', null, 'windowsTop');
  const bodyBox = el('div', null, 'windowsBody');

  const isOpen = () => panel.open && panel.dataset.view === 'windows';
  const gridTiles = () => {
    const d = getDisplay();
    return d?.kind === 'grid' && Array.isArray(d.tiles) ? d.tiles : [];
  };
  const displayId = () => {
    const tiles = gridTiles();
    if (tiles.length) {
      if (target && tiles.some((tile) => tile.id === target)) return target;
      const focused = getFocusedDisplayId();
      return tiles.some((tile) => tile.id === focused) ? focused : tiles[0].id;
    }
    return getDisplay()?.id || '';
  };
  const displayInfo = (id) => (getHost()?.displays || []).find((d) => d.id === id) || null;

  function mount() {
    if (topBox.parentNode !== content || bodyBox.parentNode !== content) content.replaceChildren(topBox, bodyBox);
  }

  function renderAppList(list) {
    const shown = filterApps(apps, appQuery);
    if (!shown.length) {
      list.replaceChildren(el('p', t('windows.appsNone'), 'sub windowsStatus'));
      return;
    }
    const id = displayId();
    const name = displayInfo(id)?.name || id;
    list.replaceChildren(...shown.map((app) => {
      const row = el('button', null, 'appRow');
      row.type = 'button';
      row.dataset.app = app.id;
      row.disabled = launching;
      row.title = app.comment || app.name;
      row.append(el('span', app.name, 'rowTitle'));
      if (app.comment) row.append(el('span', app.comment, 'rowMeta'));
      row.onclick = () => launch(app, id, name);
      return row;
    }));
  }

  function renderTop() {
    if (!isOpen()) return;
    mount();
    const nodes = [];
    const tiles = gridTiles();
    const id = displayId();
    if (tiles.length) {
      nodes.push(el('div', t('windows.display'), 'sectionLabel first'));
      const picker = el('div', null, 'segmented windowsDisplays');
      picker.setAttribute('role', 'group');
      picker.setAttribute('aria-label', t('windows.display'));
      for (const tile of tiles) {
        const b = el('button', tile.name);
        b.type = 'button';
        b.dataset.display = tile.id;
        b.setAttribute('aria-pressed', String(tile.id === id));
        b.onclick = () => {
          if (tile.id === displayId()) return;
          target = tile.id;
          state = null;
          selected = null;
          lastUndo = null;
          message = '';
          generation++;
          busy = false;
          renderTop();
          render();
          load();
        };
        picker.append(b);
      }
      nodes.push(picker);
    }
    const info = displayInfo(id);
    if (info?.kind === 'extra' && info.apps !== false) {
      nodes.push(el('div', t('windows.apps', { name: info.name }), 'sectionLabel' + (nodes.length ? '' : ' first')));
      const search = el('input', null, 'appSearch');
      search.type = 'search';
      search.placeholder = t('windows.appsSearch');
      search.setAttribute('aria-label', t('windows.appsSearch'));
      search.value = appQuery;
      search.autocomplete = 'off';
      search.spellcheck = false;
      const list = el('div', null, 'appList');
      list.setAttribute('aria-label', t('windows.apps', { name: info.name }));
      search.oninput = () => {
        appQuery = search.value;
        renderAppList(list);
      };
      search.onkeydown = (event) => {
        if (event.key !== 'Enter') return;
        event.preventDefault();
        list.querySelector('.appRow:not(:disabled)')?.click();
      };
      nodes.push(search, list);
      if (apps) renderAppList(list);
      else list.replaceChildren(el('p', appsError || t('windows.appsLoading'), 'sub windowsStatus'));
      if (!apps && !appsError && !appsLoading) loadApps();
    }
    topBox.replaceChildren(...nodes);
    topBox.hidden = !nodes.length;
  }

  function render() {
    if (!isOpen()) return;
    mount();
    const first = topBox.hidden ? ' first' : '';
    const nodes = [];
    if (!state) {
      nodes.push(el('p', t('windows.loading'), 'sub windowsStatus'));
      bodyBox.replaceChildren(...nodes);
      return;
    }
    if (!state.supported) {
      nodes.push(el('p', state.reason || t('windows.unsupported'), 'sub windowsStatus'));
      bodyBox.replaceChildren(...nodes);
      return;
    }
    const windows = state.windows || [];
    selected = pickSelection(windows, selected);

    nodes.push(el('div', t('windows.open'), 'sectionLabel' + first));
    if (!windows.length) {
      nodes.push(el('p', t('windows.none'), 'sub windowsStatus'));
    } else {
      const list = el('div', null, 'windowList');
      list.setAttribute('role', 'listbox');
      list.setAttribute('aria-label', t('windows.open'));
      for (const w of windows) {
        const row = el('button', null, 'windowRow' + (w.id === selected ? ' selected' : ''));
        row.type = 'button';
        row.dataset.windowId = String(w.id);
        row.setAttribute('role', 'option');
        row.setAttribute('aria-selected', w.id === selected ? 'true' : 'false');
        const title = w.title || t('windows.untitled');
        const where = w.minimized ? t('windows.minimized') : zoneLabel(w.zone);
        const info = el('span', null, 'rowInfo');
        info.append(el('span', title, 'rowTitle'),
          el('span', [w.app, where].filter(Boolean).join(' · '), 'rowMeta'));
        row.append(zoneIcon(w.minimized ? null : w.zone, w.minimized ? 'minimized' : ''), info);
        row.title = title;
        row.onclick = () => {
          selected = w.id;
          render();
        };
        list.append(row);
      }
      nodes.push(list);

      const chosen = windows.find((w) => w.id === selected);
      nodes.push(el('div', t('windows.moveTo'), 'sectionLabel'));
      const grid = el('div', null, 'zoneGrid');
      for (const zone of ZONE_BUTTONS) {
        const b = el('button', null, 'zoneButton');
        b.type = 'button';
        b.dataset.zone = zone;
        b.disabled = busy || !chosen;
        const label = zoneLabel(zone);
        b.title = label;
        b.setAttribute('aria-label', label);
        b.setAttribute('aria-pressed', chosen && !chosen.minimized && chosen.zone === zone ? 'true' : 'false');
        b.append(zoneIcon(zone));
        b.onclick = () => chosen && arrange([{ id: chosen.id, zone }]);
        grid.append(b);
      }
      nodes.push(grid);
    }

    const actions = el('div', null, 'windowActions');
    const tile = tilePlacements(windows);
    const tileButton = el('button', tile.length ? t('windows.tile', { n: tile.length }) : t('windows.tileNone'),
      'panelActionBtn windowsTile');
    tileButton.type = 'button';
    tileButton.disabled = busy || tile.length < 2;
    tileButton.title = t('windows.tileTitle');
    tileButton.onclick = () => arrange(tilePlacements(state?.windows));
    const undoButton = el('button', t('windows.undo'), 'panelActionBtn windowsUndo');
    undoButton.type = 'button';
    undoButton.disabled = busy || !lastUndo?.length;
    undoButton.onclick = () => {
      const placements = lastUndo;
      lastUndo = null;
      if (placements?.length) arrange(placements, { undo: true });
    };
    actions.append(tileButton, undoButton);
    nodes.push(actions);

    const status = el('p', message, 'sub windowsStatus');
    status.setAttribute('role', 'status');
    status.hidden = !message;
    nodes.push(status);
    bodyBox.replaceChildren(...nodes);
  }

  async function loadApps() {
    appsLoading = true;
    appsError = '';
    try {
      const answer = await api('/api/apps');
      apps = Array.isArray(answer?.apps) ? answer.apps : [];
    } catch (error) {
      appsError = error.message;
    } finally {
      appsLoading = false;
    }
    if (isOpen()) renderTop();
  }

  async function launch(app, id, name) {
    if (launching) return;
    launching = true;
    const opening = t('windows.appOpening', { app: app.name, name });
    message = opening;
    topBox.querySelectorAll('.appRow').forEach((row) => { row.disabled = true; });
    render();
    try {
      await api('/api/displays/' + encodeURIComponent(id) + '/apps', 'POST', { app: app.id });
    } catch (error) {
      message = error.message;
    } finally {
      launching = false;
    }
    if (!isOpen()) return;
    topBox.querySelectorAll('.appRow').forEach((row) => { row.disabled = false; });
    render();
    setTimeout(() => {
      if (!isOpen()) return;
      if (message === opening) message = '';
      load();
    }, 1500);
  }

  async function load() {
    if (busy) return;   // a move is under way; its answer brings the new list
    const mine = ++generation;
    try {
      const id = displayId();
      const query = id ? '?display=' + encodeURIComponent(id) : '';
      const next = await api('/api/windows' + query);
      if (mine !== generation || !isOpen()) return;
      state = next;
    } catch (error) {
      if (mine !== generation || !isOpen()) return;
      if (!state) state = { supported: false, reason: error.message };
      else message = error.message;
    }
    render();
  }

  async function arrange(placements, { undo = false } = {}) {
    if (busy || !placements?.length) return;
    busy = true;
    message = '';
    render();
    const mine = ++generation;
    let reload = false;
    try {
      const body = { placements };
      const id = displayId();
      if (id) body.display = id;
      const result = await api('/api/windows/arrange', 'POST', body);
      if (mine !== generation) return;
      if (result.windows) state = result;
      const results = result.results || [];
      lastUndo = undo ? null : undoPlacements(results);
      if (results.some((r) => r.status === 'gone')) message = t('windows.someClosed');
      else if (results.some((r) => r.status === 'ok' && r.fits === false)) message = t('windows.notExact');
    } catch (error) {
      if (mine !== generation) return;
      message = error.message;
      if (undo) lastUndo = placements;
      reload = error.status === 404;   // a window closed: show the list as it is now
    } finally {
      if (mine === generation) busy = false;
    }
    render();
    if (reload) load();
  }

  function stopTimer() {
    clearInterval(timer);
    timer = null;
  }

  panel.addEventListener('close', () => {
    if (panel.dataset.view !== 'windows') return;
    generation++;
    busy = false;
    stopTimer();
    delete panel.dataset.view;
  });

  function open(forDisplay = null) {
    if (isOpen()) {
      if (forDisplay && forDisplay !== displayId()) {
        target = forDisplay;
        state = null;
        selected = null;
        lastUndo = null;
        message = '';
        generation++;
        busy = false;
        renderTop();
        render();
        load();
      }
      return;
    }
    if (!openPanel(t('windows.title'), button)) return;
    panel.dataset.view = 'windows';
    message = '';
    busy = false;
    launching = false;
    state = null;
    apps = null;
    appsError = '';
    appQuery = '';
    target = forDisplay;
    renderTop();
    render();
    load();
    stopTimer();
    timer = setInterval(() => {
      if (!isOpen()) return stopTimer();
      if (!busy && document.visibilityState === 'visible') load();
    }, REFRESH_MS);
  }

  button.onclick = () => {
    if (isOpen()) {
      closePanel();
      return;
    }
    open();
  };

  return {
    refresh: () => { if (isOpen()) load(); },
    close: () => { if (isOpen()) closePanel(); },
    /** Opens the panel on one display (from "All displays"), with its apps when it has any. */
    openFor: (id) => open(id || null),
  };
}
