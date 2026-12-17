// RemoteX: "All displays" on Xorg hosts. The host sends one picture with every
// display in it (1×2 for two, 2×2 for three or four) and routes input to the
// display under the pointer. This draws what goes on top: a name and buttons on
// each display, an outline on the one the keyboard types into, and Add display
// in an empty cell. One display on its own gets a button back to the grid.
import { api } from './api.js';
import { t } from './i18n.js';

/** The host's "All displays" entry, when it has two displays or more. */
export function gridOf(host) {
  return (host?.displays || []).find(
    (d) => d.kind === 'grid' && Array.isArray(d.tiles) && d.tiles.length >= 2 && d.columns > 0 && d.rows > 0,
  ) || null;
}

/** Whether the host can add a display now. */
export function canAddDisplay(host) {
  if (!host || host.virtualDisplays === false) return false;
  if (host.virtualDisplayKind === 'desktop') {
    return Number(host.extraDisplays || 0) < Number(host.extraDisplaysAllowed || 0);
  }
  return !(host.displays || []).some((d) => d.isVirtual);
}

/**
 * Why "Add display" isn't offered on a host with extra displays, as [phrase, values]:
 * there are four already, or the host can't make them, with what it needs installed.
 * Null when one can be added, or when there is nothing to say.
 */
export function addDisplayNote(host) {
  if (host?.virtualDisplayKind !== 'desktop' || canAddDisplay(host)) return null;
  const allowed = Number(host.extraDisplaysAllowed || 0);
  if (allowed <= 0) return null;
  if (Number(host.extraDisplays || 0) >= allowed) return ['displays.full', { max: host.maxDisplays || 4 }];
  const missing = Array.isArray(host.extraDisplaysMissing) ? host.extraDisplaysMissing : [];
  return missing.length
    ? ['displays.missing', { programs: missing.join(', ') }]
    : ['displays.unavailable', {}];
}

/** The display a press at (x, y) of the grid goes to: the host's rule (tr_grid_hit). */
export function gridHit(grid, x, y) {
  const count = grid?.tiles?.length || 0;
  const cols = grid?.columns || 0;
  const rows = grid?.rows || 0;
  if (!count || cols < 1 || rows < 1) return -1;
  const cx = Math.min(1, Math.max(0, Number(x) || 0));
  const cy = Math.min(1, Math.max(0, Number(y) || 0));
  const col = Math.min(cols - 1, Math.floor(cx * cols));
  const row = Math.min(rows - 1, Math.floor(cy * rows));
  const tile = row * cols + col;
  return tile < count ? tile : col;   // the empty fourth cell belongs to the display above it
}

/** Cells with no display in them, as fractions of the picture. */
export function emptyCells(grid) {
  const cols = grid?.columns || 0;
  const rows = grid?.rows || 0;
  const count = grid?.tiles?.length || 0;
  const cells = [];
  for (let i = count; i < cols * rows; ++i) {
    cells.push({ x: (i % cols) / cols, y: Math.floor(i / cols) / rows, w: 1 / cols, h: 1 / rows });
  }
  return cells;
}

/** What the layer shows for this display: the grid, one display of it, or nothing. */
export function gridView(host, display) {
  const grid = gridOf(host);
  if (!display || !grid) return null;
  if (display.kind === 'grid') {
    return Array.isArray(display.tiles) && display.tiles.length >= 2 ? { mode: 'grid', grid: display } : null;
  }
  return grid.tiles.some((tile) => tile.id === display.id) ? { mode: 'single', grid } : null;
}

function el(tag, text, css) {
  const node = document.createElement(tag);
  if (text != null) node.textContent = text;
  if (css) node.className = css;
  return node;
}

const ICONS = {
  enlarge: 'M9.5 2.5h4v4M13.5 2.5 9 7M6.5 13.5h-4v-4M2.5 13.5 7 9',
  shrink: 'M13.5 6.5h-4v-4M9.5 6.5 14 2M2.5 9.5h4v4M6.5 9.5 2 14',
  apps: 'M3 3h3.5v3.5H3zM9.5 3H13v3.5H9.5zM3 9.5h3.5V13H3zM9.5 9.5H13V13H9.5z',
};

function icon(name) {
  const ns = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(ns, 'svg');
  svg.setAttribute('viewBox', '0 0 16 16');
  svg.setAttribute('aria-hidden', 'true');
  svg.setAttribute('class', 'gridIcon');
  const path = document.createElementNS(ns, 'path');
  path.setAttribute('d', ICONS[name]);
  svg.append(path);
  return svg;
}

function chipButton(name, label, title, onClick) {
  const b = el('button', null, 'gridChipBtn');
  b.type = 'button';
  b.dataset.action = name;
  b.title = title;
  b.setAttribute('aria-label', title);
  b.append(icon(name === 'back' ? 'shrink' : name));
  if (label) b.append(el('span', label));
  b.onclick = (event) => {
    event.stopPropagation();
    onClick();
  };
  return b;
}

export function installGrid({
  root,
  before,
  stage,
  zoom,
  getHost,
  setHost,
  getDisplay,
  selectDisplay,
  beginSelection,
  isSelectionCurrent,
  openApps,
  showToast,
}) {
  const layer = el('div', null, null);
  layer.id = 'gridOverlay';
  layer.hidden = true;
  const box = el('div', null, 'gridFrame');
  layer.append(box);
  root.insertBefore(layer, before || null);

  let active = 0;          // the display the keyboard types into (index in the grid)
  let adding = false;
  let raf = 0;
  let seenDisplay = null;
  let seenHost = null;
  let dirty = true;
  let visible = false;
  let drawn = '';
  let placed = '';

  const kindOf = (host, id) => (host?.displays || []).find((d) => d.id === id)?.kind;
  const displayById = (host, id) => (host?.displays || []).find((d) => d.id === id) || null;

  function done() {
    stage.focus({ preventScroll: true });
  }

  async function show(id) {
    let host = getHost();
    let target = displayById(host, id);
    if (!target) {
      host = await api('/api/status');
      setHost(host);
      target = displayById(host, id);
    }
    if (target) await selectDisplay(target, true);
  }

  /** Adds a display and shows all displays together. */
  async function addDisplay() {
    if (adding) return;
    adding = true;
    redraw();
    const generation = beginSelection();
    try {
      const created = await api('/api/displays', 'POST', {});
      if (!isSelectionCurrent(generation)) return;
      const host = await api('/api/status');
      if (!isSelectionCurrent(generation)) return;
      setHost(host);
      const target = gridOf(host) || displayById(host, created?.id) || created;
      await selectDisplay(target, true, generation);
    } catch (error) {
      if (isSelectionCurrent(generation)) showToast?.(error.message, 5000);
    } finally {
      adding = false;
      redraw();
    }
  }

  function chipFor(host, id, name, { back = false } = {}) {
    const chip = el('div', null, 'gridChip');
    chip.append(el('span', name, 'gridChipName'));
    if (kindOf(host, id) === 'extra') {
      chip.append(chipButton('apps', null, t('grid.appsTitle', { name }), () => openApps?.(id)));
    }
    if (back) {
      chip.append(chipButton('back', t('grid.all'), t('grid.backTitle'), () => {
        const grid = gridOf(getHost());
        if (grid) show(grid.id).catch((e) => showToast?.(e.message, 5000));
        done();
      }));
    } else {
      chip.append(chipButton('enlarge', null, t('grid.enlarge', { name }), () => {
        show(id).catch((e) => showToast?.(e.message, 5000));
        done();
      }));
    }
    return chip;
  }

  function draw() {
    const host = getHost();
    const display = getDisplay();
    const view = gridView(host, display);
    if (!view) {
      drawn = '';
      box.replaceChildren();
      layer.hidden = true;
      return false;
    }
    const addable = view.mode === 'grid' && canAddDisplay(host);
    const signature = JSON.stringify([view.mode, display.id, view.grid.tiles, view.grid.columns, view.grid.rows,
      addable, adding, active, (host.displays || []).map((d) => [d.id, d.kind])]);
    if (signature === drawn) return true;
    drawn = signature;
    const nodes = [];
    if (view.mode === 'grid') {
      box.dataset.mode = 'grid';
      view.grid.tiles.forEach((tile, i) => {
        const cell = el('div', null, 'gridTile' + (i === active ? ' active' : ''));
        cell.dataset.display = tile.id;
        Object.assign(cell.style, {
          left: tile.x * 100 + '%',
          top: tile.y * 100 + '%',
          width: tile.w * 100 + '%',
          height: tile.h * 100 + '%',
        });
        cell.append(chipFor(host, tile.id, tile.name));
        nodes.push(cell);
      });
      if (addable) {
        for (const c of emptyCells(view.grid)) {
          const cell = el('div', null, 'gridEmpty');
          Object.assign(cell.style, {
            left: c.x * 100 + '%',
            top: c.y * 100 + '%',
            width: c.w * 100 + '%',
            height: c.h * 100 + '%',
          });
          const add = el('button', adding ? t('grid.adding') : t('grid.add'), 'gridAdd');
          add.type = 'button';
          add.disabled = adding;
          add.onclick = () => addDisplay();
          cell.append(add);
          nodes.push(cell);
        }
      }
    } else {
      box.dataset.mode = 'single';
      const single = el('div', null, 'gridTile single');
      single.append(chipFor(host, display.id, display.name, { back: true }));
      nodes.push(single);
    }
    box.replaceChildren(...nodes);
    return true;
  }

  function place() {
    const f = zoom.frame;
    if (!f || !f.width || !f.height) {
      layer.hidden = true;
      return;
    }
    const key = f.left + ',' + f.top + ',' + f.width + ',' + f.height;
    if (key !== placed) {
      placed = key;
      box.style.left = f.left + 'px';
      box.style.top = f.top + 'px';
      box.style.width = f.width + 'px';
      box.style.height = f.height + 'px';
    }
    layer.hidden = false;
  }

  // Follows the picture while there is something to show; stops when there isn't.
  function tick() {
    raf = 0;
    const host = getHost();
    const display = getDisplay();
    if (display !== seenDisplay) {
      seenDisplay = display;
      active = 0;          // the host starts every grid with the keyboard on the first display
      dirty = true;
    }
    if (host !== seenHost) {
      seenHost = host;
      dirty = true;
    }
    if (dirty) {
      dirty = false;
      visible = draw();
    }
    if (!visible) {
      placed = '';
      return;
    }
    place();
    raf = requestAnimationFrame(tick);
  }

  function sync() {
    if (!raf) raf = requestAnimationFrame(tick);
  }

  function redraw() {
    dirty = true;
    sync();
  }

  return {
    sync,
    addDisplay,
    /** Called for every press sent to the host, with the point as fractions of the picture. */
    notePress(x, y) {
      const view = gridView(getHost(), getDisplay());
      if (view?.mode !== 'grid') return;
      const k = gridHit(view.grid, x, y);
      if (k >= 0 && k !== active) {
        active = k;
        redraw();
      }
    },
    /** The display the keyboard goes to on the grid, else the display shown. */
    get focusedDisplayId() {
      const display = getDisplay();
      const view = gridView(getHost(), display);
      if (view?.mode === 'grid') return view.grid.tiles[active]?.id || view.grid.tiles[0]?.id || null;
      return display?.id || null;
    },
  };
}
