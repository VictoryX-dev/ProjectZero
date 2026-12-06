// Tests for the controller navigation logic. No device is needed: the controller state is synthesized.
// Run with `npm test` (Node runs the TypeScript directly; this file is excluded from the app build).
import test from "node:test";
import assert from "node:assert/strict";
import { classifyController, friendlyName, heldActions, initialNavState, parseUsbIds, pickNext, stepNav, stepOption, stepSection, type Box, type PadSnapshot } from "./padNav.ts";

const pad = (over: Partial<PadSnapshot> & { down?: number[]; axes?: number[] } = {}): PadSnapshot => {
  const buttons = new Array<boolean>(17).fill(false);
  for (const i of over.down ?? []) buttons[i] = true;
  return { id: "Test (STANDARD GAMEPAD)", mapping: "standard", buttons, axes: over.axes ?? [0, 0, 0, 0] };
};

test("a button fires once and does not repeat", () => {
  let s = initialNavState;
  const r1 = stepNav(s, [pad({ down: [0] })], 0);
  assert.deepEqual(r1.actions, ["activate"]);
  s = r1.state;
  assert.deepEqual(stepNav(s, [pad({ down: [0] })], 5000).actions, []);
  s = stepNav(s, [pad()], 5100).state; // released
  assert.deepEqual(stepNav(s, [pad({ down: [0] })], 5200).actions, ["activate"]);
});

test("B, bumpers and the d-pad map to back, sections and directions", () => {
  assert.deepEqual([...heldActions([pad({ down: [1, 4, 5, 12, 15] })])].sort(), ["back", "nextSection", "prevSection", "right", "up"].sort());
  assert.deepEqual([...heldActions([pad({ down: [13, 14] })])].sort(), ["down", "left"]);
});

test("the left stick works above its threshold only", () => {
  assert.deepEqual([...heldActions([pad({ axes: [0.3, -0.5] })])], []);
  assert.deepEqual([...heldActions([pad({ axes: [0.9, -0.1] })])], ["right"]);
  assert.deepEqual([...heldActions([pad({ axes: [-0.2, 0.95] })])], ["down"]);
});

test("a held direction repeats after the first delay, then steadily", () => {
  let s = initialNavState;
  const held = [pad({ down: [13] })];
  const fired: number[] = [];
  for (let t = 0; t <= 1000; t += 16) {
    const r = stepNav(s, held, t);
    s = r.state;
    if (r.actions.length) fired.push(t);
  }
  assert.equal(fired[0], 0);
  assert.ok(fired[1] >= 420 && fired[1] < 440, `first repeat at ${fired[1]}`);
  assert.ok(fired[2] - fired[1] >= 120 && fired[2] - fired[1] <= 150);
});

test("opposite directions cancel, several devices combine, non-standard devices are ignored", () => {
  assert.deepEqual([...heldActions([pad({ down: [12, 13] })])], []);
  assert.deepEqual([...heldActions([pad({ down: [12] }), pad({ down: [0] })])].sort(), ["activate", "up"]);
  assert.deepEqual([...heldActions([{ ...pad({ down: [0, 12] }), mapping: "" }])], []);
});

const grid: Box[] = [
  { left: 0, top: 0, right: 100, bottom: 40 }, // 0
  { left: 120, top: 0, right: 220, bottom: 40 }, // 1
  { left: 0, top: 60, right: 100, bottom: 100 }, // 2
  { left: 120, top: 60, right: 220, bottom: 100 }, // 3
  { left: 0, top: 120, right: 220, bottom: 160 }, // 4 (wide)
];

test("focus moves to the neighbour in the pressed direction", () => {
  assert.equal(pickNext(grid, 0, "right"), 1);
  assert.equal(pickNext(grid, 0, "down"), 2);
  assert.equal(pickNext(grid, 3, "left"), 2);
  assert.equal(pickNext(grid, 3, "up"), 1);
  assert.equal(pickNext(grid, 2, "down"), 4);
  assert.equal(pickNext(grid, 1, "down"), 3);
});

test("focus stays put when nothing lies in that direction, and starts at the top-left", () => {
  assert.equal(pickNext(grid, 0, "up"), -1);
  assert.equal(pickNext(grid, 0, "left"), -1);
  assert.equal(pickNext(grid, 4, "down"), -1);
  assert.equal(pickNext(grid, -1, "down"), 0);
  assert.equal(pickNext([], -1, "down"), -1);
});

test("a sidebar to content move picks the row at the same height", () => {
  const sidebar: Box[] = [0, 1, 2].map((i) => ({ left: 0, top: i * 50, right: 200, bottom: i * 50 + 40 }));
  const main: Box[] = [0, 1, 2].map((i) => ({ left: 300, top: i * 50, right: 900, bottom: i * 50 + 40 }));
  assert.equal(pickNext([...sidebar, ...main], 1, "right"), 4);
});

test("down from a control in the content does not jump to the sidebar beside it", () => {
  const sidebar: Box[] = [0, 1, 2, 3].map((i) => ({ left: 0, top: 100 + i * 50, right: 200, bottom: 140 + i * 50 }));
  const select: Box = { left: 345, top: 130, right: 595, bottom: 165 }; // centre is level with sidebar item 1
  const below: Box = { left: 300, top: 260, right: 700, bottom: 300 };
  const farRight: Box = { left: 900, top: 260, right: 1100, bottom: 300 };
  assert.equal(pickNext([...sidebar, select, below, farRight], 4, "down"), 5);
  assert.equal(pickNext([...sidebar, select, below, farRight], 4, "left"), 1); // level with item 1
});

test("section stepping wraps; option stepping clamps", () => {
  const order = ["home", "games", "settings"];
  assert.equal(stepSection(order, "home", 1), "games");
  assert.equal(stepSection(order, "settings", 1), "home");
  assert.equal(stepSection(order, "home", -1), "settings");
  assert.equal(stepSection(order, "nowhere", 1), "home");
  assert.equal(stepOption(0, 3, -1), 0);
  assert.equal(stepOption(2, 3, 1), 2);
  assert.equal(stepOption(1, 3, 1), 2);
  assert.equal(stepOption(0, 0, 1), -1);
});

test("the four supported controller families are told apart (Chromium and Firefox identifiers)", () => {
  const cases: [string, string][] = [
    ["Xbox 360 Controller (XInput STANDARD GAMEPAD)", "xbox"],
    ["Xbox One Controller (STANDARD GAMEPAD Vendor: 045e Product: 02ea)", "xbox"],
    ["DualSense Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 0ce6)", "dualsense"],
    ["DualSense Edge Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 0df2)", "dualsense-edge"],
    ["Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 09cc)", "dualshock4"],
    ["Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 05c4)", "dualshock4"],
    ["054c-0ce6-DualSense Wireless Controller", "dualsense"],
    ["054c-0df2-Wireless Controller", "dualsense-edge"],
    ["054c-09cc-Wireless Controller", "dualshock4"],
    ["045e-0b12-Xbox Wireless Controller", "xbox"],
    ["Generic USB Joystick (Vendor: 1234 Product: abcd)", "other"],
    ["Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: ffff)", "other"],
  ];
  for (const [id, kind] of cases) assert.equal(classifyController(id).kind, kind, id);
  assert.match(classifyController("Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: ffff)").label, /not recognized/);
  assert.deepEqual(parseUsbIds("DualSense Wireless Controller (STANDARD GAMEPAD Vendor: 054C Product: 0CE6)"), { vendor: "054c", product: "0ce6" });
  assert.equal(parseUsbIds("Xbox 360 Controller (XInput STANDARD GAMEPAD)"), null);
});

test("the browser's technical suffix is removed from the displayed name", () => {
  assert.equal(friendlyName("DualSense Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 0ce6)"), "DualSense Wireless Controller");
  assert.equal(friendlyName("Xbox 360 Controller (XInput STANDARD GAMEPAD)"), "Xbox 360 Controller");
  assert.equal(friendlyName("054c-0ce6-DualSense Wireless Controller"), "054c-0ce6-DualSense Wireless Controller");
});
