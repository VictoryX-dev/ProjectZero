import { Home, Library, Image, Gauge, Gamepad2, Volume2, Wrench, Stethoscope, Download, Settings, X, type LucideIcon } from "lucide-react";
import { StoreProvider, useStore, PAGE_ORDER, type Page } from "./lib/store";
import { usePadNavigation } from "./lib/gamepad";
import { cx, Dialog, Button, Badge, KV } from "./components/ui";
import { HomePage } from "./pages/Home";
import { GamesPage } from "./pages/Games";
import { SettingsPage } from "./pages/SettingsPages";
import { DiagnosticsPage } from "./pages/Diagnostics";
import { UpdatesPage, SettingsPage2 } from "./pages/MiscPages";
import { fmtDuration } from "./lib/settings";

const NAV: { id: Page; label: string; icon: LucideIcon }[] = [
  { id: "home", label: "Home", icon: Home },
  { id: "games", label: "Games", icon: Library },
  { id: "graphics", label: "Graphics", icon: Image },
  { id: "performance", label: "Performance", icon: Gauge },
  { id: "controls", label: "Controls", icon: Gamepad2 },
  { id: "audio", label: "Audio", icon: Volume2 },
  { id: "advanced", label: "Advanced", icon: Wrench },
  { id: "diagnostics", label: "Diagnostics", icon: Stethoscope },
  { id: "updates", label: "Updates", icon: Download },
  { id: "settings", label: "Settings", icon: Settings },
];

function Sidebar() {
  const { page, go, config, caps } = useStore();
  return (
    <nav className="flex w-60 shrink-0 flex-col border-r border-ink-700/60 bg-ink-900 px-3 py-5" aria-label="Main">
      <div className="mb-7 px-3">
        <div className="font-display text-[15px] font-semibold uppercase tracking-[0.34em]">Project</div>
        <div className="font-display text-[15px] font-semibold uppercase tracking-[0.34em] text-accent-400">Zero</div>
      </div>
      <ul className="space-y-0.5">
        {NAV.map(({ id, label, icon: Icon }) => (
          <li key={id}>
            <button
              onClick={() => go(id)}
              aria-current={page === id ? "page" : undefined}
              className={cx(
                "relative flex w-full items-center gap-3 rounded-xl px-3 py-2.5 text-left transition-colors duration-150",
                page === id ? "bg-ink-700 text-fog-100" : "text-fog-400 hover:bg-ink-800 hover:text-fog-100",
              )}
            >
              {page === id && <span className="absolute left-0 top-2 bottom-2 w-[3px] rounded-r bg-accent" />}
              <Icon size={18} className={page === id ? "text-accent-400" : ""} />
              {label}
            </button>
          </li>
        ))}
      </ul>
      <div className="mt-auto px-3 text-[12px] leading-relaxed text-fog-500">
        <div className={cx("mb-1 inline-block rounded-md px-1.5 py-0.5", caps?.report ? "bg-ok/15 text-ok" : "bg-ink-700 text-fog-400")}>{caps === null ? "checking runtime" : caps.report ? `runtime ${caps.report.runtime.version}` : "runtime not reporting"}</div>
        <div>{config.games.length} game{config.games.length === 1 ? "" : "s"} in library</div>
      </div>
    </nav>
  );
}

function RunDialog() {
  const { result, clearResult, go } = useStore();
  if (!result) return null;
  const ok = result.outcome === "passed";
  const diagnostic = result.outcome === "diagnostic";
  // The report's own classification wins over what the exit code made of the run: a diagnostic run is never shown without the word.
  const flagged = diagnostic || result.compatibility?.diagnostic === true;
  const warn = result.outcome.startsWith("passed-with");
  const base = ok ? `${result.gameName}: run finished, gates passed` : diagnostic ? `${result.gameName}: Diagnostic run, not a verified pass` : warn ? `${result.gameName}: finished with a problem` : result.outcome === "not-started" ? "The game could not be started" : `${result.gameName}: the run failed`;
  const title = flagged && !diagnostic ? `Diagnostic run: ${base}` : base;
  const gates = result.gates ?? [];
  const passed = gates.filter((g) => g.state === "Passed").length;
  const notReached = gates.filter((g) => g.state === "NotReached").length;
  const notApplied = result.notApplied ?? [];
  const otherStderr = (result.stderrLines ?? []).filter((l) => !/is not applied by this runtime$/.test(l));
  return (
    <Dialog
      wide
      title={title}
      tone={ok && !flagged ? "ok" : "bad"}
      onClose={clearResult}
      footer={
        <>
          <Button
            onClick={() => {
              clearResult();
              go("diagnostics");
            }}
          >
            Open diagnostics
          </Button>
          <Button variant="primary" onClick={clearResult}>
            Close
          </Button>
        </>
      }
    >
      <p className="mb-3 text-fog-300">{result.message}</p>
      {result.outcome !== "not-started" && (
        <div className="mb-3 rounded-xl bg-ink-800 px-4 py-2">
          <KV k="Exit code" v={result.exitCode ?? "none"} mono />
          <KV k="Duration" v={fmtDuration(result.durationSeconds)} />
          {result.reportPath && <KV k="Report" v={result.reportPath} mono />}
          <KV k="Log" v={result.logPath} mono />
          {result.errLogPath && <KV k="Error log" v={result.errLogPath} mono />}
        </div>
      )}
      {gates.length > 0 && (
        <div className="mb-3 rounded-xl bg-ink-800 px-4 py-3 text-[13px]">
          <div className="mb-1.5 flex flex-wrap items-center gap-2">
            <span className="font-medium">Gate result of this run</span>
            <span className="text-fog-400">
              {passed} passed, {gates.length - passed - notReached} failed, {notReached} not reached
            </span>
          </div>
          <div className="flex flex-wrap gap-1.5">
            {gates.map((g) => (
              <span key={g.id} title={`${g.id}: ${g.summary || g.state}`}>
                <Badge tone={g.state === "Passed" ? "ok" : g.state === "Failed" ? "bad" : "mute"}>{g.id}</Badge>
              </span>
            ))}
          </div>
          <p className="mt-2 text-[12px] text-fog-400">The gates say how far the runtime got with this program (loading, imports, graphics, a presented frame). They are not a compatibility rating of the game.</p>
        </div>
      )}
      {notApplied.length > 0 && (
        <div className="mb-3 rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Settings not applied</Badge>
          <p className="mt-2 text-fog-300">The runtime reported that it did not apply these settings, although it was sent them:</p>
          <p className="mt-1 font-mono text-[12px] text-warn">{notApplied.join(", ")}</p>
        </div>
      )}
      {otherStderr.length > 0 && (
        <div className="mb-3 rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Runtime messages</Badge>
          {otherStderr.slice(0, 8).map((l, i) => (
            <p key={i} className="mt-1 break-all font-mono text-[12px] text-fog-300">{l}</p>
          ))}
          {otherStderr.length > 8 && <p className="mt-1 text-fog-400">and {otherStderr.length - 8} more in the error log.</p>}
        </div>
      )}
      {result.reportMissing && result.outcome !== "not-started" && <p className="mb-3 text-warn">The runtime did not write a readable report for this run. The log may say why.</p>}
      {result.failedGates.map((g) => (
        <div key={g.id} className="mb-3 rounded-xl border border-bad/30 bg-bad/5 px-4 py-3">
          <div className="flex items-center gap-2">
            <Badge tone="bad">Gate {g.id} failed</Badge>
            <span className="font-medium">{g.summary}</span>
          </div>
          {g.diagnostics.map((d, i) => (
            <div key={i} className="mt-2 text-[13px]">
              <span className="font-mono text-bad">{d.code}</span> <span className="text-fog-300">{d.message}</span>
              {(d.module || d.symbol) && <div className="font-mono text-[12px] text-fog-400">{[d.module, d.symbol].filter(Boolean).join("!")}</div>}
            </div>
          ))}
        </div>
      ))}
      {result.guestFault && (
        <div className="rounded-xl border border-warn/30 bg-warn/5 px-4 py-3 text-[13px]">
          <Badge tone="warn">Guest fault</Badge> <span className="font-mono">{result.guestFault.code}</span> at <span className="font-mono">{result.guestFault.address}</span>
          <div className="mt-1 text-fog-300">{result.guestFault.description}</div>
        </div>
      )}
    </Dialog>
  );
}

function Shell() {
  const { page, go, error, setError, running, launching, selectedGame } = useStore();
  const idle = !!running;
  // Controller navigation of the launcher itself; paused while a game runs.
  usePadNavigation({ enabled: !running && !launching, page, order: PAGE_ORDER, go: (p) => go(p as Page) });
  return (
    <div className={cx("flex h-full", idle && "is-idle")}>
      <Sidebar />
      <main className="relative min-w-0 flex-1 overflow-y-auto bg-[radial-gradient(60%_40%_at_70%_-10%,rgba(139,92,246,0.10),transparent_70%)]">
        {error && (
          <div role="alert" className="selectable sticky top-0 z-30 flex items-start justify-between gap-4 border-b border-bad/30 bg-ink-900/95 px-8 py-3 text-bad backdrop-blur">
            <span>{error}</span>
            <button onClick={() => setError(null)} aria-label="Dismiss"><X size={16} /></button>
          </div>
        )}
        <div className="mx-auto max-w-[1180px] px-8 py-7">
          {page === "home" && <HomePage />}
          {page === "games" && <GamesPage />}
          {(page === "graphics" || page === "performance" || page === "controls" || page === "audio" || page === "advanced") && <SettingsPage key={page} page={page} />}
          {page === "diagnostics" && <DiagnosticsPage />}
          {page === "updates" && <UpdatesPage />}
          {page === "settings" && <SettingsPage2 />}
        </div>
      </main>
      {(launching || running) && (
        <div className="fixed inset-0 z-40 flex items-center justify-center bg-ink-950/90">
          <div className="text-center">
            <div className="mx-auto mb-5 h-10 w-10 rounded-full border-2 border-ink-600 border-t-accent spin" style={launching ? undefined : { animation: "none", borderTopColor: "var(--color-ink-600)" }} />
            <p className="font-display text-xl">{launching ? "Starting the runtime" : `${selectedGame?.name ?? "Game"} is running`}</p>
            <p className="mt-1 text-fog-400">{launching ? "Starting the runtime and handing it the game." : "The launcher is idle, ignores controllers and returns here when the game ends."}</p>
          </div>
        </div>
      )}
      <RunDialog />
    </div>
  );
}

export default function App() {
  return (
    <StoreProvider>
      <Shell />
    </StoreProvider>
  );
}
