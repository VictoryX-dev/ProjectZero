import { useEffect, useState } from "react";
import { Play, Loader2, Cpu, MemoryStick, MonitorCog, ArrowRight, RefreshCw } from "lucide-react";
import { api } from "../lib/api";
import { useStore } from "../lib/store";
import { capView, defByKey, effectiveFor, fmtBytes, fmtDate, fmtDuration, label } from "../lib/settings";
import { lastRunView } from "../lib/problems";
import { Badge, Button, Card, KV } from "../components/ui";
import { Art } from "./Games";

const SOURCE: Record<string, string> = { override: "developer override", environment: "PZ_RUNTIME_EXE", "launcher-folder": "next to the launcher", "runtime-folder": "runtime folder" };

export function HomePage() {
  const { config, selectedGame: game, caps, hw, running, launching, play, go, setScope, runtime, readiness, showProblem, recheckRuntime } = useStore();
  const [gameOk, setGameOk] = useState<boolean | null>(null);

  useEffect(() => {
    if (!game) return;
    api.checkFiles([game.executablePath]).then((r) => setGameOk(r[0])).catch(() => undefined);
  }, [game?.executablePath, game]);

  // Home shows the values that apply to the selected application.
  const eff = effectiveFor(config, game ? { kind: "game", id: game.id } : { kind: "global" });
  const profileVal = String(eff.console?.profile);
  const presetVal = String(eff.performance?.preset);

  const lp = game?.lastPlayed ?? null;
  const lastRun = lastRunView(lp);
  const reason = !game ? "Add an application first" : readiness ?? (gameOk === false ? "The application's file was not found" : null);
  const busy = launching || !!running;

  // Values the installed runtime does not apply are still stored; say so instead of presenting them as in force.
  const profileApplied = capView(caps, "console.profile").supported;
  const presetApplied = capView(caps, "performance.preset").supported;
  const notApplied = <span className="ml-2 text-[11px] text-fog-500">saved, not applied yet</span>;
  const profileDef = defByKey("console.profile")!;
  const presetDef = defByKey("performance.preset")!;
  const gpus = hw?.gpus ?? [];

  return (
    <div className="page-in space-y-5">
      {!runtime.path && (
        <div role="alert" className="flex items-center justify-between gap-6 rounded-2xl border border-warn/30 bg-warn/10 px-5 py-4">
          <div>
            <div className="font-medium text-warn">The Project Zero runtime was not found</div>
            <p className="mt-1 text-[13px] text-fog-300">
              Applications cannot be added or run without it. Put <span className="font-mono">{runtime.fileName}</span> next to the launcher, or in a folder named <span className="font-mono">runtime</span> next to it, then check again.
            </p>
          </div>
          <Button onClick={() => void recheckRuntime()}>
            <RefreshCw size={16} /> Check again
          </Button>
        </div>
      )}
      <div className="relative overflow-hidden rounded-3xl border border-ink-700/70 bg-ink-850">
        <Art path={game?.artworkPath} className="h-[400px] w-full" fallback={game ? "Choose artwork in Applications" : "Project Zero"} />
        <div className="pointer-events-none absolute inset-0 bg-gradient-to-t from-ink-950 via-ink-950/55 to-transparent" />
        <div className="absolute inset-x-0 bottom-0 flex items-end justify-between gap-8 p-8">
          <div className="min-w-0">
            <div className="mb-2 text-[11px] uppercase tracking-[0.3em] text-accent-400">{game ? "Selected application" : "No application selected"}</div>
            <h1 className="truncate pb-1.5 font-display text-5xl font-semibold leading-[1.15] tracking-tight">{game?.name ?? "Add an application to begin"}</h1>
            <p className="mt-2 text-fog-300">
              {game ? (lastRun ? `Last run ${fmtDate(lp!.startedUtc)}${lp!.durationSeconds ? `, ${fmtDuration(lp!.durationSeconds)}` : ""}` : "Not played yet") : "Choose an application you are entitled to run."}
            </p>
          </div>
          <div className="flex shrink-0 flex-col items-end gap-2">
            {game ? (
              <Button variant="primary" size="lg" disabled={!!reason || busy} onClick={() => void play(game.id)} className="min-w-52">
                {busy ? <Loader2 size={20} className={launching ? "spin" : ""} /> : <Play size={20} fill="currentColor" />}
                {launching ? "Starting..." : running ? "Running" : "Play"}
              </Button>
            ) : (
              <Button variant="primary" size="lg" onClick={() => go("games")}>
                Add an application
              </Button>
            )}
            {reason && game && <span className="max-w-72 text-right text-[12px] text-warn">{reason}</span>}
            {running && <span className="text-[12px] text-fog-400">The launcher is idle while the application runs.</span>}
          </div>
        </div>
      </div>

      <div className="grid grid-cols-3 gap-5">
        <Card>
          <h3 className="mb-2 font-display text-base font-semibold">Session</h3>
          <KV k="Console profile" v={<>{profileDef.labels?.[profileVal] ?? profileVal}{!profileApplied && notApplied}</>} />
          <KV k="Graphics preset" v={<>{label(presetDef, presetVal)}{!presetApplied && notApplied}</>} />
          <KV k="Runtime version" v={caps?.report ? `${caps.report.runtime.name} ${caps.report.runtime.version}` : caps ? "unknown (no capability report)" : "checking..."} />
          <KV k="Runtime" v={runtime.path ? <span className="block max-w-60 truncate font-mono text-[12px]" title={runtime.path}>{runtime.fileName}{runtime.source ? ` (${SOURCE[runtime.source] ?? runtime.source})` : ""}</span> : "not found"} />
          <div className="mt-3 flex gap-2">
            <Button size="sm" onClick={() => { setScope(game ? { kind: "game", id: game.id } : { kind: "global" }); go("graphics"); }}>
              Graphics <ArrowRight size={14} />
            </Button>
            <Button size="sm" onClick={() => { setScope(game ? { kind: "game", id: game.id } : { kind: "global" }); go("performance"); }}>
              Performance <ArrowRight size={14} />
            </Button>
          </div>
        </Card>

        <Card>
          <h3 className="mb-2 font-display text-base font-semibold">Last run</h3>
          {!game ? (
            <p className="text-fog-400">No application selected.</p>
          ) : !lastRun ? (
            <>
              <Badge>Not played yet</Badge>
              <p className="mt-3 text-[13px] text-fog-400">What happened in the last run of this application is shown here.</p>
            </>
          ) : (
            <>
              <div className="flex flex-wrap items-center gap-2">
                {lastRun.diagnostic && (
                  <span title="Unverified diagnostic parameters were supplied in the configuration file.">
                    <Badge tone="warn">Diagnostic</Badge>
                  </span>
                )}
                <Badge tone={lastRun.tone}>{lastRun.label}</Badge>
              </div>
              <div className="mt-3 text-[13px]">
                <KV k="Started" v={fmtDate(lp!.startedUtc)} />
                {lp!.durationSeconds ? <KV k="Ran for" v={fmtDuration(lp!.durationSeconds)} /> : null}
                {lastRun.diagnostic && <p className="mt-2 text-[12px] text-fog-400">Diagnostic: unverified diagnostic parameters were supplied in the configuration file.</p>}
                {lastRun.hasProblem && (
                  <Button size="sm" className="mt-3" onClick={() => showProblem(game.id)}>
                    Show what happened
                  </Button>
                )}
              </div>
            </>
          )}
        </Card>

        <Card>
          <h3 className="mb-2 font-display text-base font-semibold">This machine</h3>
          {!hw ? (
            <p className="text-fog-400">Reading hardware...</p>
          ) : (
            <div className="space-y-3 text-[13px]">
              <div className="flex gap-3">
                <Cpu size={16} className="mt-0.5 shrink-0 text-accent-400" />
                <div>
                  {hw.cpu?.name ?? "CPU unknown"}
                  <div className="text-fog-400">{hw.cpu?.logicalProcessors ?? "?"} logical processors</div>
                </div>
              </div>
              <div className="flex gap-3">
                <MemoryStick size={16} className="mt-0.5 shrink-0 text-accent-400" />
                <div>{hw.memory ? `${fmtBytes(hw.memory.totalBytes)} system memory` : "Memory unknown"}</div>
              </div>
              {gpus.map((g) => (
                <div key={g.name + g.deviceId} className="flex gap-3">
                  <MonitorCog size={16} className="mt-0.5 shrink-0 text-accent-400" />
                  <div>
                    {g.name} {g.isSoftware && <Badge tone="warn">software</Badge>}
                    <div className="text-fog-400">
                      {g.isSoftware ? "no dedicated memory" : `${fmtBytes(g.dedicatedVideoMemoryBytes)} dedicated`}
                      {g.driverVersion ? `, driver ${g.driverVersion}` : ", driver version unknown"}
                      {g.driverDate ? ` (${g.driverDate})` : ""}
                    </div>
                  </div>
                </div>
              ))}
              {hw.gpuError && <p className="text-bad">{hw.gpuError}</p>}
            </div>
          )}
        </Card>
      </div>
    </div>
  );
}
