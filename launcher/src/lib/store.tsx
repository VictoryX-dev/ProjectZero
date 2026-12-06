import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from "react";
import type { PzConfig, Game } from "../generated/config";
import { api, type AppSnapshot, type CapState, type GateFinished, type Hardware, type Inspection, type PlayFinished, type RuntimeInfo } from "./api";
import { capView, effectiveFor, presetChanges, scopeLayer, type PresetName, type Scope, type SettingsObj } from "./settings";

export type Page = "home" | "games" | "graphics" | "performance" | "controls" | "audio" | "advanced" | "diagnostics" | "updates" | "settings";

/** The sidebar order; the shoulder buttons of a controller step through it. */
export const PAGE_ORDER: readonly Page[] = ["home", "games", "graphics", "performance", "controls", "audio", "advanced", "diagnostics", "updates", "settings"];

/** Why an executable is being looked at, which decides what confirming does. */
export type InspectPurpose = "add" | "change" | "first-play" | "verify";

export interface InspectFlow {
  purpose: InspectPurpose;
  /** The library entry concerned (every purpose but "add"). */
  gameId: string | null;
  path: string;
  /** null while the runtime is still looking at the file. */
  inspection: Inspection | null;
}

const NO_RUNTIME = "The Project Zero runtime was not found.";
const NO_PLAY = "This runtime version does not support running applications from the launcher";
const NO_RUNTIME_ANSWER = "The runtime did not report what it can do (see Diagnostics).";

const NO_RUNTIME_INFO: RuntimeInfo = { path: null, source: null, overrideMissing: null, fileName: "pz_app_gate_runner.exe" };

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
  /** Where the runtime executable was found (null path: nowhere). */
  runtime: RuntimeInfo;
  /** Why applications cannot be added or run right now; null when they can. */
  readiness: string | null;
  /** The run whose error dialog is open. */
  problem: PlayFinished | null;
  /** Open the error dialog for the last run of an application. */
  showProblem: (gameId: string) => void;
  clearProblem: () => void;
  gateResult: GateFinished | null;
  clearGateResult: () => void;
  gate: (gameId: string) => Promise<void>;
  inspectFlow: InspectFlow | null;
  beginInspect: (purpose: InspectPurpose, path: string, gameId?: string | null) => void;
  confirmInspect: () => void;
  cancelInspect: () => void;
  recheckRuntime: () => Promise<void>;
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

function fileStem(p: string) {
  const base = p.split(/[\\/]/).pop() ?? p;
  return base.replace(/\.[^.]+$/, "");
}

export function StoreProvider({ children }: { children: ReactNode }) {
  const [snap, setSnap] = useState<AppSnapshot | null>(null);
  const [config, setConfig] = useState<PzConfig | null>(null);
  const [caps, setCaps] = useState<CapState | null>(null);
  const [hw, setHw] = useState<Hardware | null>(null);
  const [page, setPage] = useState<Page>("home");
  const [scope, setScope] = useState<Scope>({ kind: "global" });
  const [running, setRunning] = useState<string | null>(null);
  const [launching, setLaunching] = useState(false);
  const [problem, setProblem] = useState<PlayFinished | null>(null);
  const [gateResult, setGateResult] = useState<GateFinished | null>(null);
  const [inspectFlow, setInspectFlow] = useState<InspectFlow | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [images, setImages] = useState<Record<string, string>>({});
  const saveTimer = useRef<number | undefined>(undefined);
  const latest = useRef<PzConfig | null>(null);
  const requested = useRef<Set<string>>(new Set());
  const inspectToken = useRef(0);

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

  const recheckRuntime = useCallback(async () => {
    try {
      replaceSnapshot(await api.getState());
    } catch (e) {
      setError(String(e));
    }
    await refreshCaps();
  }, [refreshCaps, replaceSnapshot]);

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
      const started = () => {
        setLaunching(false);
        setRunning((r) => r ?? "starting");
      };
      const refresh = async () => {
        try {
          replaceSnapshot(await api.getState());
        } catch (e) {
          setError(String(e));
        }
        setRunning(null);
      };
      off = [
        await api.onRunStarted(started),
        await api.onGateStarted(started),
        // A run that started and ended normally shows nothing; any other end opens the error dialog.
        await api.onPlayFinished(async (r) => {
          setLaunching(false);
          if (r.record.problem) setProblem(r);
          await refresh();
        }),
        await api.onGateFinished(async (r) => {
          setLaunching(false);
          setGateResult(r);
          await refresh();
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
      // The save may have normalized values or changed which runtime is found (the developer override).
      if (caps && (s.runtime.path ?? null) !== (caps.runtimePath ?? null)) void refreshCaps();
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

  const readiness = useMemo<string | null>(() => {
    if (!snap?.runtime.path) return NO_RUNTIME;
    if (caps === null) return "Checking the runtime...";
    if (!caps.report) return NO_RUNTIME_ANSWER;
    if (!capView(caps, "runtime.play").supported || !capView(caps, "runtime.inspect").supported) return NO_PLAY;
    return null;
  }, [snap?.runtime.path, caps]);

  /** Start the file inspection that precedes adding, changing, verifying or the first run. */
  const beginInspect = useCallback((purpose: InspectPurpose, path: string, gameId: string | null = null) => {
    const token = ++inspectToken.current;
    setInspectFlow({ purpose, gameId, path, inspection: null });
    api
      .inspectExecutable(path)
      .then((inspection) => {
        if (token === inspectToken.current) setInspectFlow((f) => (f ? { ...f, inspection } : f));
      })
      .catch((e) => {
        const inspection: Inspection = { available: false, message: String(e), path, fileName: path.split(/[\\/]/).pop() ?? path };
        if (token === inspectToken.current) setInspectFlow((f) => (f ? { ...f, inspection } : f));
      });
  }, []);

  const cancelInspect = useCallback(() => {
    inspectToken.current++;
    setInspectFlow(null);
  }, []);

  const play = useCallback(
    async (gameId: string) => {
      const game = latest.current?.games.find((g) => g.id === gameId);
      if (!game) return;
      // An entry from an older configuration file has no digest yet: look at the file and let the user confirm it first.
      if (!game.executableSha256) {
        beginInspect("first-play", game.executablePath, gameId);
        return;
      }
      window.clearTimeout(saveTimer.current);
      await flush();
      setLaunching(true);
      setError(null);
      try {
        // The outcome (or the reason the run could not start) arrives as the play-finished event.
        await api.playGame(gameId);
      } catch (e) {
        setLaunching(false);
        setError(String(e));
      }
    },
    [beginInspect, flush],
  );

  const confirmInspect = useCallback(() => {
    const f = inspectFlow;
    const i = f?.inspection;
    if (!f || !i || !i.available || !i.runnable || !i.sha256) return;
    const sha = i.sha256;
    const now = new Date().toISOString().replace(/\.\d+Z$/, "Z");
    setInspectFlow(null);
    if (f.purpose === "add") {
      const id = `g${crypto.randomUUID().replace(/-/g, "").slice(0, 12)}`;
      update((c) => {
        c.games.push({
          id,
          name: fileStem(f.path).slice(0, 120),
          executablePath: f.path,
          executableSha256: sha,
          addedUtc: now,
          manifestPath: null,
          artworkPath: null,
          launchArguments: [],
          profileId: null,
          overrides: {},
          lastPlayed: null,
        });
        c.selectedGameId = id;
      });
      return;
    }
    update((c) => {
      const g = c.games.find((x) => x.id === f.gameId);
      if (!g) return;
      g.executablePath = f.path;
      g.executableSha256 = sha;
      g.addedUtc = g.addedUtc ?? now;
    });
    if (f.purpose === "first-play" && f.gameId) void play(f.gameId);
  }, [inspectFlow, update, play]);

  const gate = useCallback(
    async (gameId: string) => {
      window.clearTimeout(saveTimer.current);
      await flush();
      setLaunching(true);
      setError(null);
      try {
        await api.runGate(gameId);
      } catch (e) {
        setLaunching(false);
        setError(String(e));
      }
    },
    [flush],
  );

  const showProblem = useCallback(
    (gameId: string) => {
      const g = latest.current?.games.find((x) => x.id === gameId);
      if (g?.lastPlayed?.problem) setProblem({ gameId, gameName: g.name, record: g.lastPlayed });
    },
    [],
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
      runtime: snap?.runtime ?? NO_RUNTIME_INFO,
      readiness,
      problem,
      showProblem,
      clearProblem: () => setProblem(null),
      gateResult,
      clearGateResult: () => setGateResult(null),
      gate,
      inspectFlow,
      beginInspect,
      confirmInspect,
      cancelInspect,
      recheckRuntime,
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
  }, [config, snap, caps, hw, page, scope, scopeValid, running, launching, readiness, problem, showProblem, gateResult, gate, inspectFlow, beginInspect, confirmInspect, cancelInspect, recheckRuntime, error, update, setSetting, clearOverride, applyPreset, refreshCaps, refreshHw, replaceSnapshot, play, artwork]);

  if (!value) {
    return (
      <div className="flex h-full items-center justify-center text-fog-400">
        {error ? <div className="max-w-md text-bad">{error}</div> : "Loading..."}
      </div>
    );
  }
  return <Ctx.Provider value={value}>{children}</Ctx.Provider>;
}
