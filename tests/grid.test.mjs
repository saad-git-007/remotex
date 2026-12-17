import test from 'node:test';
import assert from 'node:assert/strict';
import { addDisplayNote, canAddDisplay, emptyCells, gridHit, gridOf, gridView } from '../web/grid.js';
import { filterApps } from '../web/windows.js';

const tile = (id, i, cols, rows) => ({
  id,
  name: id,
  x: (i % cols) / cols,
  y: Math.floor(i / cols) / rows,
  w: 1 / cols,
  h: 1 / rows,
});
const grid = (ids, cols, rows) => ({
  id: 'grid',
  kind: 'grid',
  columns: cols,
  rows,
  tiles: ids.map((id, i) => tile(id, i, cols, rows)),
});
const hostWith = (g, extra = {}) => ({
  virtualDisplays: true,
  virtualDisplayKind: 'desktop',
  maxDisplays: 4,
  extraDisplays: g ? g.tiles.length - 1 : 0,
  extraDisplaysAllowed: 3,
  displays: [
    { id: 'screen', kind: undefined, primary: true },
    ...(g ? g.tiles.slice(1).map((t) => ({ id: t.id, kind: 'extra', isVirtual: true })) : []),
    ...(g ? [g] : []),
  ],
  ...extra,
});

test('a press goes to the display under it, the same rule as the host', () => {
  const two = grid(['screen', 'virtual-2'], 2, 1);
  assert.equal(gridHit(two, 0.1, 0.5), 0);
  assert.equal(gridHit(two, 0.49, 0.99), 0);
  assert.equal(gridHit(two, 0.5, 0), 1);
  assert.equal(gridHit(two, 1, 1), 1);
  const four = grid(['screen', 'virtual-2', 'virtual-3', 'virtual-4'], 2, 2);
  assert.equal(gridHit(four, 0.2, 0.2), 0);
  assert.equal(gridHit(four, 0.8, 0.2), 1);
  assert.equal(gridHit(four, 0.2, 0.8), 2);
  assert.equal(gridHit(four, 0.8, 0.8), 3);
  assert.equal(gridHit(four, -3, 7), 2, 'clamped to the picture');
});

test('the empty fourth cell of three displays belongs to the display above it', () => {
  const three = grid(['screen', 'virtual-2', 'virtual-3'], 2, 2);
  assert.equal(gridHit(three, 0.8, 0.8), 1);
  assert.equal(gridHit(three, 0.2, 0.8), 2);
  assert.deepEqual(emptyCells(three), [{ x: 0.5, y: 0.5, w: 0.5, h: 0.5 }]);
  assert.deepEqual(emptyCells(grid(['a', 'b'], 2, 1)), []);
  assert.deepEqual(emptyCells(grid(['a', 'b', 'c', 'd'], 2, 2)), []);
  assert.equal(gridHit(null, 0.5, 0.5), -1);
  assert.equal(gridHit({ tiles: [], columns: 2, rows: 2 }, 0.5, 0.5), -1);
});

test('adding is offered until there are four displays, or the host has its own kind', () => {
  assert.equal(canAddDisplay(null), false);
  assert.equal(canAddDisplay(hostWith(null)), true);
  assert.equal(canAddDisplay(hostWith(grid(['screen', 'virtual-2', 'virtual-3'], 2, 2))), true);
  assert.equal(canAddDisplay(hostWith(grid(['screen', 'virtual-2', 'virtual-3', 'virtual-4'], 2, 2))), false);
  assert.equal(canAddDisplay(hostWith(null, { extraDisplaysAllowed: 0 })), false, 'four monitors already');
  assert.equal(canAddDisplay(hostWith(null, { virtualDisplays: false })), false);
  // Hosts with one virtual display (macOS, Windows): as before.
  assert.equal(canAddDisplay({ displays: [{ id: 'main' }] }), true);
  assert.equal(canAddDisplay({ displays: [{ id: 'main' }, { id: 'v', isVirtual: true }] }), false);
});

test('when no display can be added, the reason given is the real one', () => {
  const full = hostWith(grid(['screen', 'virtual-2', 'virtual-3', 'virtual-4'], 2, 2));
  assert.deepEqual(addDisplayNote(full), ['displays.full', { max: 4 }]);
  // One display and openbox not installed: this used to say all four were in use.
  const without = (extra) => hostWith(null, { virtualDisplays: false, ...extra });
  assert.deepEqual(addDisplayNote(without({ extraDisplaysMissing: ['openbox'] })),
    ['displays.missing', { programs: 'openbox' }]);
  assert.deepEqual(addDisplayNote(without({ extraDisplaysMissing: ['Xvfb', 'openbox'] })),
    ['displays.missing', { programs: 'Xvfb, openbox' }]);
  assert.deepEqual(addDisplayNote(without({ extraDisplaysMissing: [] })), ['displays.unavailable', {}]);
  assert.deepEqual(addDisplayNote(without({})), ['displays.unavailable', {}]);
  assert.equal(addDisplayNote(hostWith(null)), null, 'one can be added');
  assert.equal(addDisplayNote(hostWith(null, { extraDisplaysAllowed: 0 })), null, 'four monitors');
  assert.equal(addDisplayNote({ displays: [{ id: 'main' }, { id: 'v', isVirtual: true }] }), null, 'other hosts');
  assert.equal(addDisplayNote(null), null);
});

test('the layer shows the grid, one display of it, or nothing', () => {
  const g = grid(['screen', 'virtual-2', 'virtual-3'], 2, 2);
  const host = hostWith(g);
  assert.equal(gridOf(host), g);
  assert.equal(gridView(host, g).mode, 'grid');
  assert.equal(gridView(host, { id: 'virtual-3', kind: 'extra' }).mode, 'single');
  assert.equal(gridView(host, { id: 'screen' }).mode, 'single');
  assert.equal(gridView(host, { id: 'HDMI-2' }), null, 'a display not in the grid');
  assert.equal(gridView(hostWith(null), { id: 'screen' }), null, 'one display: nothing drawn');
  assert.equal(gridView(host, null), null);
  assert.equal(gridOf({ displays: [{ id: 'grid', kind: 'grid', columns: 2, rows: 1, tiles: [g.tiles[0]] }] }), null);
});

test('app search matches every word in the name, description or id', () => {
  const apps = [
    { id: 'org.gnome.Terminal', name: 'Terminal', comment: 'Use the command line' },
    { id: 'firefox', name: 'Firefox Web Browser', comment: 'Browse the World Wide Web' },
    { id: 'org.gnome.TextEditor', name: 'Text Editor', comment: 'Edit text files' },
  ];
  assert.deepEqual(filterApps(apps, '').map((a) => a.id), apps.map((a) => a.id));
  assert.deepEqual(filterApps(apps, 'web').map((a) => a.id), ['firefox']);
  assert.deepEqual(filterApps(apps, 'TEXT edit').map((a) => a.id), ['org.gnome.TextEditor']);
  assert.deepEqual(filterApps(apps, 'gnome').map((a) => a.id), ['org.gnome.Terminal', 'org.gnome.TextEditor']);
  assert.deepEqual(filterApps(apps, 'nothing here'), []);
  assert.deepEqual(filterApps(null, 'x'), []);
});
