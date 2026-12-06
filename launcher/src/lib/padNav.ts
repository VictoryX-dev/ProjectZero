// Controller navigation logic of the launcher, free of the DOM and of the browser's Gamepad object so
// it can be tested without a device (see padNav.test.ts, run with `npm test`). The browser-facing part is
// in gamepad.tsx. Keep this file to erasable TypeScript only: the tests run it directly under Node.

/** What the launcher does in response to controller input. */
export type PadAction = "up" | "down" | "left" | "right" | "activate" | "back" | "prevSection" | "nextSection";

/** A device state reduced to what navigation needs (built from a `Gamepad` by gamepad.tsx). */
export interface PadSnapshot {
  id: string;
  /** "standard" when the browser could map the device to the standard gamepad layout. */
  mapping: string;
  /** Pressed state of every button, in the index order of the layout. */
  buttons: boolean[];
  axes: number[];
}

// Indices of the W3C "standard" gamepad layout. They are the same for Xbox (XInput), DualSense,
// DualSense Edge and DualShock 4: A and Cross are button 0, B and Circle button 1, the shoulder
// buttons LB/L1 and RB/R1 are 4 and 5.
const BTN = { south: 0, east: 1, l1: 4, r1: 5, up: 12, down: 13, left: 14, right: 15 } as const;
const STICK_ON = 0.6;
const FIRST_REPEAT_MS = 420;
const REPEAT_MS = 130;

export const REPEATING: ReadonlySet<PadAction> = new Set<PadAction>(["up", "down", "left", "right"]);

/** For every action currently held: when it fires next (Infinity: it already fired and does not repeat). */
export type NavState = Readonly<Partial<Record<PadAction, number>>>;
export const initialNavState: NavState = {};

/** The set of actions the given devices are holding right now. Devices without the standard layout are ignored. */
export function heldActions(pads: readonly PadSnapshot[]): Set<PadAction> {
  const held = new Set<PadAction>();
  for (const p of pads) {
    if (p.mapping !== "standard") continue;
    const b = (i: number) => p.buttons[i] === true;
    const x = p.axes[0] ?? 0;
    const y = p.axes[1] ?? 0;
    if (b(BTN.up) || y <= -STICK_ON) held.add("up");
    if (b(BTN.down) || y >= STICK_ON) held.add("down");
    if (b(BTN.left) || x <= -STICK_ON) held.add("left");
    if (b(BTN.right) || x >= STICK_ON) held.add("right");
    if (b(BTN.south)) held.add("activate");
    if (b(BTN.east)) held.add("back");
    if (b(BTN.l1)) held.add("prevSection");
    if (b(BTN.r1)) held.add("nextSection");
  }
  // Opposite directions cancel (a stick pushed one way while the d-pad is pushed the other).
  if (held.has("up") && held.has("down")) {
    held.delete("up");
    held.delete("down");
  }
  if (held.has("left") && held.has("right")) {
    held.delete("left");
    held.delete("right");
  }
  return held;
}

/**
 * One polling step. A button fires once when it goes down; a direction fires when it goes down, then
 * repeats after a short delay while it stays held. `now` is a monotonic time in milliseconds.
 */
export function stepNav(state: NavState, pads: readonly PadSnapshot[], now: number): { state: NavState; actions: PadAction[] } {
  const held = heldActions(pads);
  const next: Partial<Record<PadAction, number>> = {};
  const actions: PadAction[] = [];
  for (const a of held) {
    const due = state[a];
    if (due === undefined) {
      actions.push(a);
      next[a] = REPEATING.has(a) ? now + FIRST_REPEAT_MS : Infinity;
    } else if (now >= due) {
      actions.push(a);
      next[a] = now + REPEAT_MS;
    } else {
      next[a] = due;
    }
  }
  return { state: next, actions };
}

// ---------------------------------------------------------------------------------------------------
// Spatial focus movement

export interface Box {
  left: number;
  top: number;
  right: number;
  bottom: number;
}

/**
 * The element to focus when moving `dir` from `items[from]`, or -1 when nothing lies in that direction.
 * Candidates must lie on the requested side; one that shares rows (or columns) with the current element
 * beats one that does not, then the nearest wins. When
 * nothing has focus (`from` < 0) the top-most, left-most element is chosen.
 */
export function pickNext(items: readonly Box[], from: number, dir: "up" | "down" | "left" | "right"): number {
  if (items.length === 0) return -1;
  if (from < 0 || from >= items.length) {
    let best = 0;
    items.forEach((b, i) => {
      const o = items[best];
      if (b.top < o.top - 1 || (Math.abs(b.top - o.top) <= 1 && b.left < o.left)) best = i;
    });
    return best;
  }
  const f = items[from];
  const fx = (f.left + f.right) / 2;
  const fy = (f.top + f.bottom) / 2;
  let best = -1;
  let bestScore = Infinity;
  items.forEach((c, i) => {
    if (i === from) return;
    const cx = (c.left + c.right) / 2;
    const cy = (c.top + c.bottom) / 2;
    const vertical = dir === "up" || dir === "down";
    const along = vertical ? (dir === "down" ? cy - fy : fy - cy) : dir === "right" ? cx - fx : fx - cx;
    if (along <= 1) return; // not on the requested side
    const across = vertical ? Math.abs(cx - fx) : Math.abs(cy - fy);
    const gap = vertical ? (dir === "down" ? c.top - f.bottom : f.top - c.bottom) : dir === "right" ? c.left - f.right : f.left - c.right;
    if (gap < -2) return; // it must start beyond the far edge of the current element, not beside it
    // Elements that share rows (or columns) with the current one come first, nearest first; only when
    // there are none does the nearest off-axis element win.
    const overlaps = vertical ? c.left < f.right && c.right > f.left : c.top < f.bottom && c.bottom > f.top;
    const score = overlaps ? Math.max(gap, 0) + across * 0.1 : 100000 + Math.max(gap, 0) + along * 0.25 + across * 2;
    if (score < bestScore) {
      bestScore = score;
      best = i;
    }
  });
  return best;
}

/** The next index in `order` after `current` in the given direction, wrapping around. */
export function stepSection<T>(order: readonly T[], current: T, delta: 1 | -1): T {
  const i = order.indexOf(current);
  if (i < 0) return order[0];
  return order[(i + delta + order.length) % order.length];
}

/** Moving through the options of a list control (a `<select>`): clamps at both ends. */
export function stepOption(index: number, count: number, delta: 1 | -1): number {
  if (count <= 0) return -1;
  return Math.min(count - 1, Math.max(0, index + delta));
}

// ---------------------------------------------------------------------------------------------------
// Which controller is it

export type ControllerKind = "xbox" | "dualsense" | "dualsense-edge" | "dualshock4" | "other";

export interface ControllerKindInfo {
  kind: ControllerKind;
  /** What the user sees. */
  label: string;
  vendor: string | null;
  product: string | null;
}

/** USB vendor/product ids from the identifier string the browser reports (Chromium and Firefox formats). */
export function parseUsbIds(id: string): { vendor: string; product: string } | null {
  const chromium = /Vendor:\s*([0-9a-f]{4})\s+Product:\s*([0-9a-f]{4})/i.exec(id);
  if (chromium) return { vendor: chromium[1].toLowerCase(), product: chromium[2].toLowerCase() };
  const firefox = /^([0-9a-f]{4})-([0-9a-f]{4})-/i.exec(id);
  if (firefox) return { vendor: firefox[1].toLowerCase(), product: firefox[2].toLowerCase() };
  return null;
}

const SONY = "054c";
const MICROSOFT = "045e";
const DUALSHOCK4_PRODUCTS = new Set(["05c4", "09cc", "0ba0"]);

/**
 * Detect the controller family from the identifier the system reports. An unrecognised device is
 * reported as such, never guessed: its navigation still works when it has the standard layout.
 */
export function classifyController(id: string): ControllerKindInfo {
  const ids = parseUsbIds(id);
  const vendor = ids?.vendor ?? null;
  const product = ids?.product ?? null;
  const make = (kind: ControllerKind, label: string): ControllerKindInfo => ({ kind, label, vendor, product });
  if (vendor === SONY && product === "0df2") return make("dualsense-edge", "DualSense Edge");
  if (vendor === SONY && product === "0ce6") return make("dualsense", "DualSense");
  if (vendor === SONY && product !== null && DUALSHOCK4_PRODUCTS.has(product)) return make("dualshock4", "DualShock 4");
  if (/dualsense\s+edge/i.test(id)) return make("dualsense-edge", "DualSense Edge");
  if (/dualsense/i.test(id)) return make("dualsense", "DualSense");
  if (/dualshock/i.test(id)) return make("dualshock4", "DualShock 4");
  if (/xinput|xbox/i.test(id) || vendor === MICROSOFT) return make("xbox", "Xbox controller");
  if (vendor === SONY) return make("other", "Sony controller (model not recognized)");
  return make("other", "Controller (type not recognized)");
}

/** The controller's own name without the browser's technical suffix: "DualSense Wireless Controller". */
export function friendlyName(id: string): string {
  const cut = id.replace(/\s*\((?:[^()]*(?:STANDARD GAMEPAD|XInput|Vendor:)[^()]*)\)\s*$/i, "").trim();
  return cut || id;
}
