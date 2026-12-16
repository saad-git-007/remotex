import test from 'node:test';
import assert from 'node:assert/strict';
import {
  MAX_TILE,
  ZONE_BUTTONS,
  pickSelection,
  tileCandidates,
  tilePlacements,
  tilingZones,
  undoPlacements,
} from '../web/windows.js';

const win = (id, extra = {}) => ({ id, title: `w${id}`, minimized: false, active: false, ...extra });

test('tiling puts 2 side by side, 3 as a half and two quarters, 4 in quarters', () => {
  assert.deepEqual(tilingZones(0), []);
  assert.deepEqual(tilingZones(1), []);
  assert.deepEqual(tilingZones(2), ['left', 'right']);
  assert.deepEqual(tilingZones(3), ['left', 'top-right', 'bottom-right']);
  assert.deepEqual(tilingZones(4), ['top-left', 'top-right', 'bottom-left', 'bottom-right']);
  assert.deepEqual(tilingZones(9), tilingZones(4));
  assert.equal(MAX_TILE, 4);
});

test('tiling takes the most recent windows on screen and never minimized ones', () => {
  const windows = [win(1), win(2, { minimized: true }), win(3), win(4), win(5), win(6)];
  assert.deepEqual(tileCandidates(windows).map((w) => w.id), [1, 3, 4, 5]);
  assert.deepEqual(tilePlacements(windows), [
    { id: 1, zone: 'top-left' },
    { id: 3, zone: 'top-right' },
    { id: 4, zone: 'bottom-left' },
    { id: 5, zone: 'bottom-right' },
  ]);
  assert.deepEqual(tilePlacements([win(7), win(8)]), [{ id: 7, zone: 'left' }, { id: 8, zone: 'right' }]);
  // One window on screen, or none: nothing to tile.
  assert.deepEqual(tilePlacements([win(1), win(2, { minimized: true })]), []);
  assert.deepEqual(tilePlacements([]), []);
  assert.deepEqual(tilePlacements(undefined), []);
});

test('undo puts maximized windows back full screen and the others on their rectangle', () => {
  const results = [
    { id: 1, status: 'ok', exact: true, before: { x: 10.4, y: 20, width: 800, height: 600, maximized: false } },
    { id: 2, status: 'gone' },
    { id: 3, status: 'ok', exact: true, before: { x: 0, y: 0, width: 1920, height: 1080, maximized: true } },
    { id: 4, status: 'ok', exact: false, before: { x: -5, y: 3, width: 20, height: 40, maximized: false } },
    { id: 5, status: 'failed' },
    null,
  ];
  assert.deepEqual(undoPlacements(results), [
    { id: 1, zone: 'rect', x: 10, y: 20, width: 800, height: 600 },
    { id: 3, zone: 'full' },
    // The host refuses rectangles under 50 pixels.
    { id: 4, zone: 'rect', x: -5, y: 3, width: 50, height: 50 },
  ]);
  assert.deepEqual(undoPlacements([]), []);
  assert.deepEqual(undoPlacements(undefined), []);
});

test('the selection stays on its window, else the focused one, else the topmost', () => {
  const windows = [win(1), win(2, { active: true }), win(3)];
  assert.equal(pickSelection(windows, 3), 3);
  assert.equal(pickSelection(windows, 99), 2);
  assert.equal(pickSelection(windows, null), 2);
  assert.equal(pickSelection([win(5), win(6)], null), 5);
  assert.equal(pickSelection([], 5), null);
  assert.equal(pickSelection(undefined, null), null);
});

test('every zone button is a zone the host accepts', () => {
  const host = ['full', 'left', 'right', 'top', 'bottom', 'top-left', 'top-right', 'bottom-left', 'bottom-right'];
  for (const zone of ZONE_BUTTONS) assert.ok(host.includes(zone), zone);
  assert.equal(new Set(ZONE_BUTTONS).size, ZONE_BUTTONS.length);
});
