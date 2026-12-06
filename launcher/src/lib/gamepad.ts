// Controller support of the launcher through the WebView's standard Gamepad API. It covers Xbox
// controllers (XInput), DualSense, DualSense Edge and DualShock 4 without a native dependency. The logic
// that decides what an input means is in padNav.ts (tested without a device); this file reads the devices
// and applies the result to the page.
import { useEffect, useRef, useState } from "react";
import { classifyController, friendlyName, initialNavState, pickNext, stepNav, stepOption, stepSection, type Box, type ControllerKindInfo, type NavState, type PadAction, type PadSnapshot } from "./padNav";

export interface ControllerInfo {
  index: number;
  id: string;
  name: string;
  kind: ControllerKindInfo;
  mapping: string;
  /** Has the standard layout, so the launcher can navigate with it. */
  standard: boolean;
  buttons: number;
  axes: number;
}

export const gamepadApiAvailable = () => typeof navigator !== "undefined" && typeof navigator.getGamepads === "function";

function connectedPads(): Gamepad[] {
  if (!gamepadApiAvailable()) return [];
  try {
    return Array.from(navigator.getGamepads()).filter((g): g is Gamepad => !!g && g.connected);
  } catch {
    return [];
  }
}

function snapshot(g: Gamepad): PadSnapshot {
  return { id: g.id, mapping: g.mapping, buttons: Array.from(g.buttons, (b) => b.pressed), axes: Array.from(g.axes) };
}

function describe(g: Gamepad): ControllerInfo {
  return { index: g.index, id: g.id, name: friendlyName(g.id), kind: classifyController(g.id), mapping: g.mapping, standard: g.mapping === "standard", buttons: g.buttons.length, axes: g.axes.length };
}

/** The controllers the WebView currently reports. A browser lists a device only after its first button press. */
export function useControllers(): ControllerInfo[] {
  const [list, setList] = useState<ControllerInfo[]>(() => connectedPads().map(describe));
  useEffect(() => {
    const refresh = () => setList(connectedPads().map(describe));
    refresh();
    window.addEventListener("gamepadconnected", refresh);
    window.addEventListener("gamepaddisconnected", refresh);
    window.addEventListener("focus", refresh);
    return () => {
      window.removeEventListener("gamepadconnected", refresh);
      window.removeEventListener("gamepaddisconnected", refresh);
      window.removeEventListener("focus", refresh);
    };
  }, []);
  return list;
}

// ---------------------------------------------------------------------------------------------------
// Applying actions to the page

const FOCUSABLE = 'button, a[href], select, input:not([type="hidden"]), textarea, [tabindex]:not([tabindex="-1"])';

function activeDialog(): HTMLElement | null {
  const all = document.querySelectorAll<HTMLElement>('[role="dialog"][aria-modal="true"]');
  return all.length ? all[all.length - 1] : null;
}

function focusables(scope: ParentNode): HTMLElement[] {
  return Array.from(scope.querySelectorAll<HTMLElement>(FOCUSABLE)).filter((el) => {
    if ((el as HTMLButtonElement).disabled) return false;
    if (el.getAttribute("tabindex") === "-1" && el !== document.activeElement) return false;
    const r = el.getBoundingClientRect();
    if (r.width < 1 || r.height < 1) return false;
    return getComputedStyle(el).visibility !== "hidden";
  });
}

const box = (el: HTMLElement): Box => {
  const r = el.getBoundingClientRect();
  return { left: r.left, top: r.top, right: r.right, bottom: r.bottom };
};

function setInputMode(mode: "pad" | "pointer") {
  document.documentElement.dataset.input = mode;
}

function focusEl(el: HTMLElement) {
  setInputMode("pad");
  el.focus();
  el.scrollIntoView({ block: "nearest", inline: "nearest" });
}

const regionOf = (el: Element) => (el.closest("nav") ? "sidebar" : "content");

function move(dir: "up" | "down" | "left" | "right") {
  const scope = activeDialog() ?? document;
  const items = focusables(scope);
  if (!items.length) return;
  const cur = document.activeElement as HTMLElement;
  const pick = (list: HTMLElement[]): HTMLElement | null => {
    const from = list.indexOf(cur);
    const to = pickNext(list.map(box), from, dir);
    return to >= 0 && to !== from ? list[to] : null;
  };
  let target: HTMLElement | null;
  if (scope !== document || !items.includes(cur)) {
    target = pick(items);
  } else {
    // The sidebar and the page are separate regions: up/down stay inside one, and only left (from the
    // page) or right (from the sidebar) crosses over.
    const region = regionOf(cur);
    target = pick(items.filter((e) => regionOf(e) === region));
    if (!target && ((region === "content" && dir === "left") || (region === "sidebar" && dir === "right"))) target = pick(items);
  }
  if (target) focusEl(target);
}

/** Left/right on a list or slider changes its value; returns true when the input was used that way. */
function adjust(el: Element | null, delta: 1 | -1): boolean {
  if (el instanceof HTMLSelectElement && !el.disabled) {
    const next = stepOption(el.selectedIndex, el.options.length, delta);
    if (next >= 0 && next !== el.selectedIndex) {
      el.selectedIndex = next;
      el.dispatchEvent(new Event("change", { bubbles: true }));
    }
    return true;
  }
  if (el instanceof HTMLInputElement && !el.disabled && (el.type === "range" || el.type === "number")) {
    const before = el.value;
    if (delta > 0) el.stepUp();
    else el.stepDown();
    if (el.value !== before) el.dispatchEvent(new Event("input", { bubbles: true }));
    return true;
  }
  return false;
}

function activate() {
  const el = document.activeElement;
  if (!(el instanceof HTMLElement) || el === document.body || el.getAttribute("role") === "dialog") {
    move("down"); // nothing focused yet: A selects the first element
    return;
  }
  if (el instanceof HTMLSelectElement) {
    // A native drop-down cannot be opened from a script: A steps to the next option, wrapping.
    if (el.disabled || el.options.length === 0) return;
    el.selectedIndex = (el.selectedIndex + 1) % el.options.length;
    el.dispatchEvent(new Event("change", { bubbles: true }));
    return;
  }
  if (el instanceof HTMLInputElement && (el.type === "text" || el.type === "number" || el.type === "range")) return;
  el.click();
}

/** Mounted once (in the shell). `enabled` is false while a game runs: the launcher must not react then. */
export function usePadNavigation(opts: { enabled: boolean; page: string; order: readonly string[]; go: (p: string) => void }) {
  const latest = useRef(opts);
  latest.current = opts;
  const history = useRef<string[]>([]);
  const lastPage = useRef(opts.page);
  const goingBack = useRef(false);

  // The pages the user came from, for the B button.
  useEffect(() => {
    if (opts.page === lastPage.current) return;
    if (!goingBack.current) history.current = [...history.current.slice(-19), lastPage.current];
    goingBack.current = false;
    lastPage.current = opts.page;
  }, [opts.page]);

  useEffect(() => {
    const pointer = () => setInputMode("pointer");
    window.addEventListener("pointerdown", pointer);
    window.addEventListener("keydown", pointer);
    return () => {
      window.removeEventListener("pointerdown", pointer);
      window.removeEventListener("keydown", pointer);
    };
  }, []);

  useEffect(() => {
    if (!opts.enabled || !gamepadApiAvailable()) return;
    let raf = 0;
    let state: NavState = initialNavState;

    const focusSidebar = () => {
      const el = document.querySelector<HTMLElement>('nav[aria-label="Main"] [aria-current="page"]') ?? document.querySelector<HTMLElement>('nav[aria-label="Main"] button');
      if (el) focusEl(el);
    };
    const afterRender = (fn: () => void) => requestAnimationFrame(() => requestAnimationFrame(fn));

    const perform = (a: PadAction) => {
      const { page, order, go } = latest.current;
      switch (a) {
        case "up":
        case "down":
          move(a);
          break;
        case "left":
        case "right":
          if (!adjust(document.activeElement, a === "right" ? 1 : -1)) move(a);
          break;
        case "activate":
          setInputMode("pad");
          activate();
          break;
        case "back": {
          if (activeDialog()) {
            window.dispatchEvent(new KeyboardEvent("keydown", { key: "Escape" }));
            break;
          }
          // One level out per press: from the page to the sidebar, then to the page visited before.
          const cur = document.activeElement;
          if (cur instanceof HTMLElement && cur !== document.body && !cur.closest("nav")) {
            focusSidebar();
            break;
          }
          const prev = history.current.pop();
          if (prev && prev !== page) {
            goingBack.current = true;
            go(prev);
            afterRender(focusSidebar);
          } else {
            focusSidebar();
          }
          break;
        }
        case "prevSection":
        case "nextSection":
          if (activeDialog()) break;
          go(stepSection(order, page, a === "nextSection" ? 1 : -1));
          afterRender(focusSidebar);
          break;
      }
    };

    const tick = () => {
      raf = 0;
      const pads = connectedPads().map(snapshot);
      if (pads.length === 0) {
        state = initialNavState; // no controller: the loop sleeps until one appears
        return;
      }
      if (document.hasFocus()) {
        const r = stepNav(state, pads, performance.now());
        state = r.state;
        for (const a of r.actions) perform(a);
      } else {
        state = initialNavState;
      }
      raf = requestAnimationFrame(tick);
    };
    const wake = () => {
      if (!raf) raf = requestAnimationFrame(tick);
    };
    window.addEventListener("gamepadconnected", wake);
    window.addEventListener("focus", wake);
    wake();
    return () => {
      window.removeEventListener("gamepadconnected", wake);
      window.removeEventListener("focus", wake);
      if (raf) cancelAnimationFrame(raf);
    };
  }, [opts.enabled]);
}
