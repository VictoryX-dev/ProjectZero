import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from "react";
import type { PzConfig, Game } from "../generated/config";
import { api, type AppSnapshot, type CapState, type Hardware, type RunFinished } from "./api";
import { effectiveFor, presetChanges, scopeLayer, type PresetName, type Scope, type SettingsObj } from "./settings";

export type Page = "home" | "games" | "graphics" | "performance" | "controls" | "audio" | "advanced" | "diagnostics" | "updates" | "settings";

/** The sidebar order; the shoulder buttons of a controller step through it. */
export const PAGE_ORDER: readonly Page[] = ["home", "games", "graphics", "performance", "controls", "audio", "advanced", "diagnostics", "updates", "settings"];

interface Store {
  ready: boolean;
  snap: AppSnapshot | null;
  config: PzConfig;
  caps: CapState | null;
  hw: Hardware | null;
  page: Page;
  go: (p: Page) => void;
  scope: Scope;
  setScope: (s: Scope) => void;
  scopeValid: Scope;
  effective: SettingsObj;
  layer: Record<string, unknown> | null;
  selectedGame: Game | null;
  running: string | null;
  launching: boolean;
  result: RunFinished | null;
  clearResult: () => void;
  error: string | null;
  setError: (e: string | null) => void;
  update: (mutate: (c: PzConfig) => void) => void;
  setSetting: (key: string, value: unknown) => void;
  clearOverride: (key: string) => void;
  applyPreset: (name: PresetName) => number;
  refreshCaps: () => Promise<void>;
  refreshHw: () => Promise<void>;
  replaceSnapshot: (s: AppSnapshot) => void;
  play: (gameId: string) => Promise<void>;
  artwork: (path: string | null | undefined) => string | null;
}

const Ctx = createContext<Store | null>(null);
export const useStore = () => {
  const s = useContext(Ctx);
  if (!s) throw new Error("store missing");
  return s;
};

export function StoreProvider({ children }: { children: ReactNode }) {
  const [snap, setSnap] = useState<AppSnapshot | null>(null);
  const [config, setConfig] = useState<PzConfig | null>(null);
  const [caps, setCaps] = useState<CapState | null>(null);
  const [hw, setHw] = useState<Hardware | null>(null);
  const [page, setPage] = useState<Page>("home");
  const [scope, setScope] = useState<Scope>({ kind: "global" });
  const [running, setRunning] = useState<string | null>(null);
  const [launching, setLaunching] = useState(false);
  const [result, setResult] = useState<RunFinished | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [images, setImages] = useState<Record<string, string>>({});
  const saveTimer = useRef<number | undefined>(undefined);
  const latest = useRef<PzConfig | null>(null);
  const requested = useRef<Set<string>>(new Set());

  const replaceSnapshot = useCallback((s: AppSnapshot) => {
    setSnap(s);
    setConfig(s.config);
    latest.current = s.config;
    setRunning(s.running);
  }, []);

  const refreshCaps = useCallback(async () => {
    setCaps(null);
    try {
      setCaps(await api.getCapabilities(true));
    } catch (e) {
      setCaps({ ok: false, message: String(e), report: null, runtimePath: null, checkedUtc: new Date().toISOString() });
    }
  }, []);

  const refreshHw = useCallback(async () => {
    try {
      setHw(await api.getHardware(true));
    } catch (e) {
      setError(`Hardware query failed: ${String(e)}`);
    }
  }, []);

  useEffect(() => {
    let off: (() => void)[] = [];
    (async () => {
      try {
        const s = await api.getState();
        replaceSnapshot(s);
        api.getCapabilities(false).then(setCaps).catch((e) => setCaps({ ok: false, message: String(e), report: null, runtimePath: null, checkedUtc: "" }));
        api.getHardware(false).then(setHw).catch((e) => setError(String(e)));
      } catch (e) {
        setError(String(e));
      }
      off = [
        await api.onRunStarted(() => {
          setLaunching(false);
          setRunning((r) => r ?? "starting");
        }),
        await api.onRunFinished(async (r) => {
          setLaunching(false);
          setResult(r);
          try {
            replaceSnapshot(await api.getState());
          } catch (e) {
            setError(String(e));
          }
          setRunning(null);
        }),
      ];
    })();
    window.addEventListener("error", (e) => void api.logUiError(e.message));
    return () => off.forEach((f) => f());
  }, [replaceSnapshot]);

  const flush = useCallback(async () => {
    const c = latest.current;
    if (!c) return;
    try {
      const s = await api.saveConfig(c);
      setSnap(s);
      // The save may have normalized values or reset the capability cache (runtime path).
      if (caps && (s.config.runtime.executablePath ?? null) !== (caps.runtimePath ?? null)) void refreshCaps();
    } catch (e) {
      setError(`Could not save the configuration: ${String(e)}`);
      try {
        replaceSnapshot(await api.getState());
      } catch {
        /* keep the error above */
      }
    }
  }, [caps?.runtimePath, refreshCaps, replaceSnapshot]);

  const update = useCallback(
    (mutate: (c: PzConfig) => void) => {
      if (!latest.current) return;
      const next = structuredClone(latest.current);
      mutate(next);
      latest.current = next;
      setConfig(next);
      window.clearTimeout(saveTimer.current);
      saveTimer.current = window.setTimeout(() => void flush(), 350);
    },
    [flush],
  );

  const scopeValid: Scope = useMemo(() => {
    if (!config) return { kind: "global" };
    if (scope.kind === "profile" && !config.profiles.some((p) => p.id === scope.id)) return { kind: "global" };
    if (scope.kind === "game" && !config.games.some((g) => g.id === scope.id)) return { kind: "global" };
    return scope;
  }, [config, scope]);

  const setSetting = useCallback(
    (key: string, value: unknown) => {
      const [g, n] = key.split(".");
      update((c) => {
        const layer = scopeLayer(c, scopeValid) as Record<string, Record<string, unknown>> | null;
        if (!layer) return;
        (layer[g] ??= {})[n] = value;
      });
    },
    [update, scopeValid],
  );

  const clearOverride = useCallback(
    (key: string) => {
      const [g, n] = key.split(".");
      update((c) => {
        const layer = scopeLayer(c, scopeValid) as Record<string, Record<string, unknown>> | null;
        if (layer?.[g]) {
          delete layer[g][n];
          if (!Object.keys(layer[g]).length) delete layer[g];
        }
      });
    },
    [update, scopeValid],
  );

  const applyPreset = useCallback(
    (name: PresetName) => {
      const changes = presetChanges(name, caps);
      if (!changes.length) return 0;
      update((c) => {
        const layer = scopeLayer(c, scopeValid) as Record<string, Record<string, unknown>> | null;
        if (!layer) return;
        for (const { key, value } of changes) {
          const [g, n] = key.split(".");
          (layer[g] ??= {})[n] = value;
        }
        if (caps?.report?.capabilities["performance.preset"]?.supported) (layer.performance ??= {}).preset = name;
      });
      return changes.length;
    },
    [caps, update, scopeValid],
  );

  const play = useCallback(
    async (gameId: string) => {
      window.clearTimeout(saveTimer.current);
      await flush();
      setLaunching(true);
      setError(null);
      try {
        await api.launchGame(gameId);
      } catch (e) {
        setLaunching(false);
        setResult({
          gameId,
          gameName: config?.games.find((g) => g.id === gameId)?.name ?? "",
          outcome: "not-started",
          message: e instanceof Error ? e.message : String(e),
          exitCode: null,
          durationSeconds: 0,
          reportPath: null,
          logPath: "",
          compatibility: null,
          failedGates: [],
          guestFault: null,
          reportMissing: true,
        });
        try {
          replaceSnapshot(await api.getState());
        } catch {
          /* ignore */
        }
      }
    },
    [config, flush, replaceSnapshot],
  );

  const artwork = useCallback(
    (path: string | null | undefined) => {
      if (!path) return null;
      if (images[path]) return images[path];
      if (!requested.current.has(path)) {
        requested.current.add(path);
        api
          .readImage(path)
          .then((url) => setImages((m) => ({ ...m, [path]: url })))
          .catch(() => undefined);
      }
      return null;
    },
    [images],
  );

  const value = useMemo<Store | null>(() => {
    if (!config) return null;
    const effective = effectiveFor(config, scopeValid);
    return {
      ready: true,
      snap,
      config,
      caps,
      hw,
      page,
      go: setPage,
      scope,
      setScope,
      scopeValid,
      effective,
      layer: scopeLayer(config, scopeValid),
      selectedGame: config.games.find((g) => g.id === config.selectedGameId) ?? null,
      running,
      launching,
      result,
      clearResult: () => setResult(null),
      error,
      setError,
      update,
      setSetting,
      clearOverride,
      applyPreset,
      refreshCaps,
      refreshHw,
      replaceSnapshot,
      play,
      artwork,
    };
  }, [config, snap, caps, hw, page, scope, scopeValid, running, launching, result, error, update, setSetting, clearOverride, applyPreset, refreshCaps, refreshHw, replaceSnapshot, play, artwork]);

  if (!value) {
    return (
      <div className="flex h-full items-center justify-center text-fog-400">
        {error ? <div className="max-w-md text-bad">{error}</div> : "Loading..."}
      </div>
    );
  }
  return <Ctx.Provider value={value}>{children}</Ctx.Provider>;
}
