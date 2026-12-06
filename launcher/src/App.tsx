import { useEffect, useRef } from "react";
import { Home, Library, Image, Gauge, Gamepad2, Volume2, Wrench, Stethoscope, Download, Settings, X, type LucideIcon } from "lucide-react";
import { StoreProvider, useStore, PAGE_ORDER, type Page } from "./lib/store";
import { usePadNavigation } from "./lib/gamepad";
import { cx } from "./components/ui";
import { ProblemDialog, InspectDialog, GateDialog } from "./components/Dialogs";
import { HomePage } from "./pages/Home";
import { GamesPage } from "./pages/Games";
import { SettingsPage } from "./pages/SettingsPages";
import { DiagnosticsPage } from "./pages/Diagnostics";
import { UpdatesPage, SettingsPage2 } from "./pages/MiscPages";

const NAV: { id: Page; label: string; icon: LucideIcon }[] = [
  { id: "home", label: "Home", icon: Home },
  { id: "games", label: "Applications", icon: Library },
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
        <div>{config.games.length} application{config.games.length === 1 ? "" : "s"} in library</div>
      </div>
    </nav>
  );
}

function Shell() {
  const { page, go, error, setError, running, launching, selectedGame } = useStore();
  const idle = !!running;
  const mainRef = useRef<HTMLElement>(null);
  // A new page starts at the top; the scroll container is shared between pages.
  useEffect(() => { mainRef.current?.scrollTo(0, 0); }, [page]);
  // Controller navigation of the launcher itself; paused while an application runs.
  usePadNavigation({ enabled: !running && !launching, page, order: PAGE_ORDER, go: (p) => go(p as Page) });
  return (
    <div className={cx("flex h-full", idle && "is-idle")}>
      <Sidebar />
      <main ref={mainRef} className="relative min-w-0 flex-1 overflow-y-auto bg-[radial-gradient(60%_40%_at_70%_-10%,rgba(139,92,246,0.10),transparent_70%)]">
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
            <p className="font-display text-xl">{launching ? "Starting the runtime" : `${selectedGame?.name ?? "The application"} is running`}</p>
            <p className="mt-1 text-fog-400">{launching ? "Starting the runtime and handing it the application." : "The launcher is idle, ignores controllers and returns here when the application ends."}</p>
          </div>
        </div>
      )}
      <InspectDialog />
      <ProblemDialog />
      <GateDialog />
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
