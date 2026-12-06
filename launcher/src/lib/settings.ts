import type { PzConfig } from "../generated/config";
import type { Capability } from "../generated/capabilities";
import { SETTING_DEFS, PRESETS, type SettingDef } from "../generated/settings";
import type { CapState, Hardware } from "./api";

export type SettingsObj = Record<string, Record<string, unknown>>;
export type Scope = { kind: "global" } | { kind: "profile"; id: string } | { kind: "game"; id: string };

export const NOT_SUPPORTED = "Not supported by the installed runtime yet";

export function deepMerge<T>(base: T, over: unknown): T {
  if (over && typeof over === "object" && !Array.isArray(over) && base && typeof base === "object" && !Array.isArray(base)) {
    const out: Record<string, unknown> = { ...(base as Record<string, unknown>) };
    for (const [k, v] of Object.entries(over as Record<string, unknown>)) out[k] = deepMerge(out[k], v);
    return out as T;
  }
  return (over === undefined ? base : over) as T;
}

export function scopeLayer(config: PzConfig, scope: Scope): Record<string, unknown> | null {
  if (scope.kind === "profile") return (config.profiles.find((p) => p.id === scope.id)?.settings as Record<string, unknown>) ?? null;
  if (scope.kind === "game") return (config.games.find((g) => g.id === scope.id)?.overrides as Record<string, unknown>) ?? null;
  return config.global.settings as Record<string, unknown>;
}

/** Values in effect for a scope: global, then the profile (of the profile scope or of the game), then game overrides. */
export function effectiveFor(config: PzConfig, scope: Scope): SettingsObj {
  let eff = structuredClone(config.global.settings) as unknown as SettingsObj;
  if (scope.kind === "profile") {
    eff = deepMerge(eff, config.profiles.find((p) => p.id === scope.id)?.settings);
  } else if (scope.kind === "game") {
    const g = config.games.find((x) => x.id === scope.id);
    if (g?.profileId) eff = deepMerge(eff, config.profiles.find((p) => p.id === g.profileId)?.settings);
    eff = deepMerge(eff, g?.overrides);
  }
  return eff;
}

export function getValue(eff: SettingsObj, def: SettingDef): unknown {
  return eff[def.group]?.[def.name] ?? def.default;
}

export function isOverridden(layer: Record<string, unknown> | null, def: SettingDef): boolean {
  const g = layer?.[def.group] as Record<string, unknown> | undefined;
  return !!g && def.name in g;
}

export interface CapView {
  supported: boolean;
  reason: string;
  cap?: Capability;
}

export function capView(caps: CapState | null, key: string): CapView {
  if (!caps) return { supported: false, reason: "Checking the runtime..." };
  if (!caps.report) return { supported: false, reason: `${NOT_SUPPORTED} (no capability report: see Diagnostics)` };
  const cap = caps.report.capabilities[key];
  if (!cap) return { supported: false, reason: NOT_SUPPORTED };
  if (!cap.supported) return { supported: false, reason: cap.reason || NOT_SUPPORTED, cap };
  return { supported: true, reason: "", cap };
}

export const defsOf = (group: string) => SETTING_DEFS.filter((d) => d.group === group);
export const defByKey = (key: string) => SETTING_DEFS.find((d) => d.key === key);

export function label(def: SettingDef, value: unknown): string {
  return def.labels?.[String(value)] ?? String(value);
}

export type PresetName = "quality" | "balanced" | "performance";
export const PRESET_NAMES: PresetName[] = ["quality", "balanced", "performance"];

/** Settings a preset would change, restricted to what the runtime supports (and allows). */
export function presetChanges(name: PresetName, caps: CapState | null): { key: string; value: string | number | boolean }[] {
  const out: { key: string; value: string | number | boolean }[] = [];
  for (const [key, value] of Object.entries(PRESETS[name])) {
    const v = capView(caps, key);
    if (!v.supported) continue;
    const allowed = v.cap?.values;
    if (allowed && !allowed.includes(value)) continue;
    out.push({ key, value });
  }
  return out;
}

/** A suggestion only: derived from the dedicated memory of the largest hardware adapter. */
export function recommendPreset(hw: Hardware | null): { preset: PresetName; why: string } | null {
  const real = hw?.gpus.filter((g) => !g.isSoftware) ?? [];
  if (!real.length) return null;
  const top = real.reduce((a, b) => (b.dedicatedVideoMemoryBytes > a.dedicatedVideoMemoryBytes ? b : a));
  const gib = top.dedicatedVideoMemoryBytes / 1024 ** 3;
  const preset: PresetName = gib >= 10 ? "quality" : gib >= 6 ? "balanced" : "performance";
  return { preset, why: `${top.name} reports ${gib.toFixed(gib < 10 ? 1 : 0)} GiB of dedicated memory.` };
}

export const fmtBytes = (n: number) =>
  n >= 1024 ** 3 ? `${(n / 1024 ** 3).toFixed(n >= 10 * 1024 ** 3 ? 0 : 1)} GiB` : n >= 1024 ** 2 ? `${Math.round(n / 1024 ** 2)} MiB` : n >= 1024 ? `${Math.round(n / 1024)} KiB` : `${n} bytes`;

export function fmtDate(iso?: string | null): string {
  if (!iso) return "never";
  const d = new Date(iso);
  return Number.isNaN(d.getTime()) ? iso : d.toLocaleString();
}

export function fmtDuration(sec?: number | null): string {
  if (sec == null) return "";
  if (sec < 60) return `${Math.round(sec)} s`;
  const m = Math.floor(sec / 60);
  return m < 60 ? `${m} min ${Math.round(sec % 60)} s` : `${Math.floor(m / 60)} h ${m % 60} min`;
}
