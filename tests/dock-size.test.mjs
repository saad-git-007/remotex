import test from 'node:test';
import assert from 'node:assert/strict';
import {
  MOUSE_SIZE_MAX,
  MOUSE_SIZE_MIN,
  clampMouseSize,
  dockLayout,
  loadMouseSize,
  mouseSizeEvents,
  saveMouseSize,
} from '../web/dock-size.js';

function memoryStorage(initial = {}) {
  const data = { ...initial };
  return {
    data,
    getItem: (k) => (k in data ? data[k] : null),
    setItem: (k, v) => {
      data[k] = String(v);
    },
  };
}

// The dock sizes in style.css: the bigger dock on a portrait phone, and the normal one.
const ROOMY = { base: 1.4, shift: 35, kb: 58 };
const NORMAL = { base: 1.16, shift: 0, kb: 46 };

test('the mouse size stays between 25% and 200%, in steps of 5', () => {
  assert.equal(MOUSE_SIZE_MIN, 25);
  assert.equal(MOUSE_SIZE_MAX, 200);
  assert.equal(clampMouseSize(100), 100);
  assert.equal(clampMouseSize('150'), 150);
  assert.equal(clampMouseSize(10), 25);
  assert.equal(clampMouseSize(0), 25);
  assert.equal(clampMouseSize(999), 200);
  assert.equal(clampMouseSize(72), 70);
  assert.equal(clampMouseSize(73), 75);
  assert.equal(clampMouseSize('big'), 100);
  assert.equal(clampMouseSize(NaN), 100);
  assert.equal(clampMouseSize(Infinity), 100);
});

test('the mouse size is kept on this device and starts at 100%', () => {
  const storage = memoryStorage();
  assert.equal(loadMouseSize(storage), 100);
  let changes = 0;
  const count = () => changes++;
  mouseSizeEvents.addEventListener('change', count);
  try {
    assert.equal(saveMouseSize(55, storage), 55);
    assert.equal(storage.data['tailremote.mouseSize'], '55');
    assert.equal(loadMouseSize(storage), 55);
    assert.equal(saveMouseSize(400, storage), 200);
    assert.equal(changes, 2);
  } finally {
    mouseSizeEvents.removeEventListener('change', count);
  }
  assert.equal(loadMouseSize(memoryStorage({ 'tailremote.mouseSize': 'junk' })), 100);
  assert.equal(loadMouseSize(memoryStorage({ 'tailremote.mouseSize': '5' })), 25);
  const broken = { getItem() { throw new Error('denied'); }, setItem() { throw new Error('denied'); } };
  assert.equal(loadMouseSize(broken), 100);
  assert.equal(saveMouseSize(80, broken), 80, 'a storage error does not stop the change');
  assert.equal(loadMouseSize(null), 100);
});

test('100% and smaller sizes are shown as chosen, beside the keyboard button', () => {
  for (const size of [25, 50, 75, 100]) {
    const got = dockLayout({ chosen: size, ...ROOMY, width: 384, height: 832 });
    assert.deepEqual(got, { user: size / 100, stacked: false, shown: size, limited: false });
  }
  // A landscape phone has room for 200% of the normal dock.
  const wide = dockLayout({ chosen: 200, ...NORMAL, width: 832, height: 384 });
  assert.deepEqual(wide, { user: 2, stacked: false, shown: 200, limited: false });
});

test('a bigger dock moves the keyboard button above it, then stops at the screen edges', () => {
  // 384px portrait: up to 119% fits beside the button, up to 148% with it above.
  const beside = dockLayout({ chosen: 115, ...ROOMY, width: 384, height: 832 });
  assert.equal(beside.stacked, false);
  assert.equal(beside.limited, false);
  const above = dockLayout({ chosen: 140, ...ROOMY, width: 384, height: 832 });
  assert.deepEqual([above.stacked, above.limited, above.shown], [true, false, 140]);
  const most = dockLayout({ chosen: 200, ...ROOMY, width: 384, height: 832 });
  assert.deepEqual([most.stacked, most.limited, most.shown], [true, true, 147]);
  // The dock, now 1.4 * 1.47 * 178px wide, keeps 8px free at each edge.
  const dockWidth = 178 * ROOMY.base * most.user;
  assert.ok(Math.abs(dockWidth - (384 - 16)) < 0.01, `dock is ${dockWidth}px wide`);
});

test('a short screen keeps the dock below the toolbar', () => {
  // 1180x300: wide enough for anything, but only 216px below the toolbar.
  const got = dockLayout({ chosen: 200, ...NORMAL, width: 1180, height: 300 });
  assert.equal(got.limited, true);
  assert.equal(got.stacked, false, 'beside is better when height is the limit');
  assert.ok(Math.abs(100 * NORMAL.base * got.user - 216) < 0.01);
  assert.equal(got.shown, 186);
});

test('the stacked layout is used only when it is bigger than the side-by-side one', () => {
  // A wide, short screen: stacking costs height and gains nothing.
  const got = dockLayout({ chosen: 200, ...ROOMY, width: 1000, height: 330 });
  assert.equal(got.stacked, false);
  assert.equal(got.limited, true);
});
