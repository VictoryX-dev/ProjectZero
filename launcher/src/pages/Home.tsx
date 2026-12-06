import { useEffect, useState } from "react";
import { Play, Loader2, Cpu, MemoryStick, MonitorCog, ArrowRight } from "lucide-react";
import { api } from "../lib/api";
import { useStore } from "../lib/store";
import { capView, defByKey, effectiveFor, fmtBytes, fmtDate, fmtDuration, label } from "../lib/settings";
import { Badge, Button, Card, KV } from "../components/ui";
import { Art } from "./Games";

export function HomePage() {
  const { config, selectedGame: game, caps, hw, running, launching, play, go, setScope } = useStore();
  const [runtimeOk, setRuntimeOk] = useState<boolean | null>(null);
  const [gameOk, setGameOk] = useState<boolean | null>(null);
  const runtimePath = config.runtime.executablePath;

  useEffect(() => {
    api.checkFiles([runtimePath ?? "", game?.executablePath ?? ""]).then((r) => {
      setRuntimeOk(!!runtimePath && r[0]);
      setGameOk(!!game && r[1]);
    }).catch(() => undefined);
  }, [runtimePath, game?.executablePath, game]);

  // Home shows the values that apply to the selected game.
  const eff = effectiveFor(config, game ? { kind: "game", id: game.id } : { kind: "global" });
  const profileVal = String(eff.console?.profile);
  const presetVal = String(eff.performance?.preset);

  const lp = game?.lastPlayed ?? null;
  const compat = lp?.compatibility ?? null;
  const reason = !game ? "Add a game first" : runtimeOk === false ? "Runtime executable not found: set it in Settings" : gameOk === false ? "The game executable was not found" : null;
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
      <div className="relative overflow-hidden rounded-3xl border border-ink-700/70 bg-ink-850">
        <Art path={game?.artworkPath} className="h-[400px] w-full" fallback={game ? "Choose artwork in Games" : "Project Zero"} />
        <div className="pointer-events-none absolute inset-0 bg-gradient-to-t from-ink-950 via-ink-950/55 to-transparent" />
        <div className="absolute inset-x-0 bottom-0 flex items-end justify-between gap-8 p-8">
          <div className="min-w-0">
            <div className="mb-2 text-[11px] uppercase tracking-[0.3em] text-accent-400">{game ? "Selected game" : "No game selected"}</div>
            <h1 className="truncate pb-1.5 font-display text-5xl font-semibold leading-[1.15] tracking-tight">{game?.name ?? "Add a game to begin"}</h1>
            <p className="mt-2 text-fog-300">
              {game ? (lp ? `Last played ${fmtDate(lp.startedUtc)}${lp.durationSeconds ? `, ${fmtDuration(lp.durationSeconds)}` : ""}` : "Not played yet") : "Choose a locally installed, authorized game executable."}
            </p>
          </div>
          <div className="flex shrink-0 flex-col items-end gap-2">
            {game ? (
              <Button variant="primary" size="lg" disabled={!!reason || busy} onClick={() => play(game.id)} className="min-w-52">
                {busy ? <Loader2 size={20} className={launching ? "spin" : ""} /> : <Play size={20} fill="currentColor" />}
                {launching ? "Starting..." : running ? "Running" : "Play"}
              </Button>
            ) : (
              <Button variant="primary" size="lg" onClick={() => go("games")}>
                Add a game
              </Button>
            )}
            {reason && game && <span className="text-[12px] text-warn">{reason}</span>}
            {running && <span className="text-[12px] text-fog-400">The launcher is idle while the game runs.</span>}
          </div>
        </div>
      </div>

      <div className="grid grid-cols-3 gap-5">
        <Card>
          <h3 className="mb-2 font-display text-base font-semibold">Session</h3>
          <KV k="Console profile" v={<>{profileDef.labels?.[profileVal] ?? profileVal}{!profileApplied && notApplied}</>} />
          <KV k="Graphics preset" v={<>{label(presetDef, presetVal)}{!presetApplied && notApplied}</>} />
          <KV k="Runtime version" v={caps?.report ? `${caps.report.runtime.name} ${caps.report.runtime.version}` : caps ? "unknown (no capability report)" : "checking..."} />
          <KV k="Runtime" v={runtimeOk === false ? "runtime not found" : runtimePath ? <span className="max-w-60 truncate font-mono text-[12px]" title={runtimePath}>{runtimePath.split(/[\\/]/).pop()}</span> : "not configured"} />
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
          <h3 className="mb-2 font-display text-base font-semibold">Last gate result</h3>
          {!game ? (
            <p className="text-fog-400">No game selected.</p>
          ) : !lp ? (
            <>
              <Badge>Not checked yet</Badge>
              <p className="mt-3 text-[13px] text-fog-400">The result comes from the runtime's gate report after you run this game. Nothing is assumed beforehand.</p>
            </>
          ) : lp.outcome === "not-started" ? (
            <>
              <Badge tone="bad">Runtime did not start</Badge>
              <p className="mt-3 text-[13px] text-fog-400">The last attempt could not start the runtime. See Diagnostics.</p>
            </>
          ) : compat ? (
            <>
              {/* The report's classification (or exit code 6) says Diagnostic whatever else happened; fault / failure wording stays next to it. */}
              <Badge tone={lp.outcome === "diagnostic" || compat.diagnostic === true ? (compat.allEvaluatedGatesPassed && lp.outcome === "diagnostic" ? "warn" : "bad") : compat.allEvaluatedGatesPassed ? "ok" : "bad"}>
                {lp.outcome === "diagnostic" || compat.diagnostic === true ? "Diagnostic: " : ""}
                {compat.allEvaluatedGatesPassed ? `${lp.outcome === "diagnostic" || compat.diagnostic === true ? "g" : "G"}ates passed up to ${compat.highestPassedGate ?? "none"}` : `Gate ${compat.firstFailedGate ?? "?"} failed`}
                {lp.outcome === "passed-with-fault" ? ", guest ended by a fault" : lp.outcome === "passed-with-stranded-threads" ? ", threads could not be stopped" : ""}
              </Badge>
              <div className="mt-3 text-[13px]">
                <KV k="Highest gate passed" v={compat.highestPassedGate ?? "none"} />
                {compat.firstFailedSummary && <p className="mt-2 text-fog-300">{compat.firstFailedSummary}</p>}
                <KV k="Checked" v={fmtDate(lp.finishedUtc ?? lp.startedUtc)} />
                <p className="mt-2 text-[12px] text-fog-400">The gates describe how far the runtime got with this program. This is not a compatibility rating.</p>
              </div>
            </>
          ) : (
            <>
              <Badge tone="warn">{lp.outcome === "diagnostic" ? "Diagnostic: no report written" : "No report written"}</Badge>
              <p className="mt-3 text-[13px] text-fog-400">The last run ended (exit code {lp.exitCode ?? "none"}) without a readable report.</p>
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
