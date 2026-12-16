// RemoteX: the size of the phone mouse dock (buttons and scroll wheel), chosen in
// Settings as a share of its normal size and kept on this device.
//
// The chosen size is shown as far as it fits: the dock and the keyboard button stay on
// screen and below the toolbar. When the dock is too wide for the keyboard button to sit
// beside it, the button moves above the dock's right end ("stacked").

export const MOUSE_SIZE_MIN = 25;
export const MOUSE_SIZE_MAX = 200;
export const MOUSE_SIZE_STEP = 5;
export const MOUSE_SIZE_DEFAULT = 100;
const KEY = 'tailremote.mouseSize';

// The dock's size before scaling, and the gaps around it (style.css).
const DOCK_HALF_WIDTH = 89;
const DOCK_HEIGHT = 100;
const KB_GAP = 12; // between the dock and the keyboard button beside it
const STACK_GAP = 8; // between the dock and the keyboard button above it
const EDGE = 8; // kept free at the screen's left and right edges
export const TOOLBAR_CLEARANCE = 84; // the toolbar's height and margins, kept free at the top

export const mouseSizeEvents = new EventTarget();

export function clampMouseSize(value) {
  const n = Math.round(Number(value) / MOUSE_SIZE_STEP) * MOUSE_SIZE_STEP;
  if (!Number.isFinite(n)) return MOUSE_SIZE_DEFAULT;
  return Math.min(MOUSE_SIZE_MAX, Math.max(MOUSE_SIZE_MIN, n));
}

export function loadMouseSize(storage = globalThis.localStorage) {
  try {
    const raw = storage?.getItem(KEY);
    return raw == null || raw === '' ? MOUSE_SIZE_DEFAULT : clampMouseSize(raw);
  } catch {
    return MOUSE_SIZE_DEFAULT;
  }
}

export function saveMouseSize(value, storage = globalThis.localStorage) {
  const size = clampMouseSize(value);
  try {
    storage?.setItem(KEY, String(size));
  } catch {}
  mouseSizeEvents.dispatchEvent(new Event('change'));
  return size;
}

/*
 * Where the dock goes and how big it is shown.
 *   chosen  the size picked in Settings, in percent
 *   base    the dock's normal scale on this screen (--dock-scale)
 *   shift   how far the dock moves left so it and the keyboard button are centred
 *           together (--dock-shift)
 *   kb      the keyboard button's size in px (--dock-kb-size)
 *   width, height  the viewer's size in px
 * Returns { user, stacked, shown, limited }: user multiplies base, shown is the size
 * shown in percent, and limited says the screen is too small for the chosen size.
 */
export function dockLayout({ chosen, base, shift, kb, width, height }) {
  const want = (base * clampMouseSize(chosen)) / 100;
  const half = width / 2;
  const room = height - TOOLBAR_CLEARANCE;
  const beside = Math.min(
    (half - shift - EDGE) / DOCK_HALF_WIDTH,
    (half + shift - KB_GAP - kb - EDGE) / DOCK_HALF_WIDTH,
    room / DOCK_HEIGHT,
  );
  const stack = Math.min((half - EDGE) / DOCK_HALF_WIDTH, (room - STACK_GAP - kb) / DOCK_HEIGHT);
  let scale = want;
  let stacked = false;
  if (want > beside) {
    if (stack > beside) {
      stacked = true;
      scale = Math.min(want, stack);
    } else {
      scale = beside;
    }
  }
  scale = Math.max(scale, 0.05);
  const limited = scale < want - 1e-9;
  if (!limited) return { user: clampMouseSize(chosen) / 100, stacked, shown: clampMouseSize(chosen), limited };
  return { user: scale / base, stacked, shown: Math.floor((scale / base) * 100), limited };
}
