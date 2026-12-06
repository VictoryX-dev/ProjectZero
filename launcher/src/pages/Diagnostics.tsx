import { useCallback, useEffect, useState } from "react";
import { FolderOpen, PackageOpen, Play, RefreshCw } from "lucide-react";
import { SETTING_DEFS } from "../generated/settings";
import { api, pickFile, pickSavePath, type FileEntry } from "../lib/api";
import { useStore } from "../lib/store";
import { capView, fmtBytes, fmtDate, fmtDuration } from "../lib/settings";
import { Badge, Button, Card, KV, NumberInput, PageHeader, Row, Select, cx } from "../components/ui";

type Tab = "runs" | "hardware" | "config" | "unsupported" | "developer";
const TABS: { id: Tab; label: string }[] = [
  { id: "runs", label: "Reports and logs" },
  { id: "hardware", label: "Hardware and drivers" },
  { id: "config", label: "Effective configuration" },
  { id: "unsupported", label: "Unsupported capabilities" },
];
const DEVELOPER_TAB: { id: Tab; label: string } = { id: "developer", label: "Developer" };

interface Gate {
  id: string;
  state: string;
  summary: string;
  diagnostics?: { code: string; message: string }[];
}

function RunsTab() {
  const { setError, config } = useStore();
  const developerMode = config.launcher.developerMode === true;
  const [files, setFiles] = useState<{ reports: FileEntry[]; logs: FileEntry[] }>({ reports: [], logs: [] });
  const [current, setCurrent] = useState<{ kind: "report" | "log"; name: string } | null>(null);
  const [text, setText] = useState("");
  const load = useCallback(() => void api.listRuntimeFiles().then(setFiles).catch((e) => setError(String(e))), [setError]);
  useEffect(load, [load]);
  useEffect(() => {
    if (!current) return;
    api.readRuntimeFile(current.kind, current.name).then(setText).catch((e) => setText(String(e)));
  }, [current]);

  let gates: Gate[] | null = null;
  if (current?.kind === "report" && developerMode) {
    try {
      gates = (JSON.parse(text) as { gates?: Gate[] }).gates ?? null;
    } catch {
      gates = null;
    }
  }
  const list = (kind: "report" | "log", entries: FileEntry[]) =>
    entries.length === 0 ? (
      <p className="py-2 text-[13px] text-fog-400">None yet.</p>
    ) : (
      entries.map((f) => (
        <button key={f.name} onClick={() => setCurrent({ kind, name: f.name })} className={cx("block w-full truncate rounded-lg px-3 py-1.5 text-left text-[13px] hover:bg-ink-700", current?.name === f.name && current.kind === kind && "bg-ink-700")} title={`${fmtDate(f.modifiedUtc)}, ${fmtBytes(f.bytes)}`}>
          <div className="truncate font-mono text-[12px]">{f.name}</div>
          <div className="text-[11px] text-fog-400">{fmtDate(f.modifiedUtc)}</div>
        </button>
      ))
    );
  return (
    <div className="grid grid-cols-[320px_1fr] gap-5">
      <Card className="max-h-[62vh] overflow-auto p-3">
        <div className="mb-1 flex items-center justify-between px-3 pt-1">
          <h3 className="font-display text-sm font-semibold">Runtime reports</h3>
          <button onClick={load} aria-label="Refresh" className="text-fog-400 hover:text-fog-100"><RefreshCw size={14} /></button>
        </div>
        {list("report", files.reports)}
        <h3 className="mb-1 mt-4 px-3 font-display text-sm font-semibold">Logs</h3>
        {list("log", files.logs)}
      </Card>
      <Card className="max-h-[62vh] overflow-auto">
        {!current ? (
          <p className="text-fog-400">Select a report or log. Reports are written by the runtime for every run; logs hold the runtime's output and the launcher's own events.</p>
        ) : (
          <>
            <div className="mb-3 font-mono text-[12px] text-fog-400">{current.name}</div>
            {gates && (
              <div className="mb-4 space-y-2">
                {gates.map((g) => (
                  <div key={g.id} className="rounded-xl bg-ink-800 px-4 py-2.5">
                    <div className="flex items-center gap-2">
                      <span className="w-9 font-mono font-semibold">{g.id}</span>
                      <Badge tone={g.state === "Passed" ? "ok" : g.state === "Failed" ? "bad" : "mute"}>{g.state}</Badge>
                      <span className="truncate text-[13px] text-fog-300">{g.summary}</span>
                    </div>
                    {g.diagnostics?.map((d, i) => (
                      <div key={i} className="mt-1 pl-11 text-[12px] text-fog-400">
                        <span className="font-mono">{d.code}</span> {d.message}
                      </div>
                    ))}
                  </div>
                ))}
              </div>
            )}
            <pre className="whitespace-pre-wrap break-all font-mono text-[12px] leading-relaxed text-fog-300">{text}</pre>
          </>
        )}
      </Card>
    </div>
  );
}

function HardwareTab() {
  const { hw, refreshHw } = useStore();
  if (!hw) return <p className="text-fog-400">Reading hardware...</p>;
  return (
    <div className="grid grid-cols-2 gap-5">
      <Card>
        <h3 className="mb-2 font-display text-base font-semibold">System</h3>
        <KV k="CPU" v={hw.cpu?.name ?? "unknown"} />
        <KV k="Logical processors" v={hw.cpu?.logicalProcessors ?? "unknown"} />
        <KV k="System memory" v={hw.memory ? `${fmtBytes(hw.memory.totalBytes)} (${fmtBytes(hw.memory.availableBytes)} free)` : "unknown"} />
        <KV k="Windows" v={hw.os ? `${hw.os.name ?? ""} ${hw.os.displayVersion ?? ""} (build ${hw.os.build ?? "?"})` : "unknown"} />
        <KV k="Collected" v={fmtDate(hw.collectedUtc)} />
        <Button size="sm" className="mt-3" onClick={() => void refreshHw()}>
          <RefreshCw size={14} /> Refresh
        </Button>
      </Card>
      <div className="space-y-5">
        {hw.gpus.map((g) => (
          <Card key={g.name + g.deviceId}>
            <h3 className="mb-2 flex items-center gap-2 font-display text-base font-semibold">
              {g.name} {g.isSoftware && <Badge tone="warn">software</Badge>}
            </h3>
            <KV k="Dedicated video memory" v={fmtBytes(g.dedicatedVideoMemoryBytes)} />
            <KV k="Shared system memory" v={fmtBytes(g.sharedSystemMemoryBytes)} />
            <KV k="Vendor / device id" v={`${g.vendorId} / ${g.deviceId}`} mono />
            <KV k="Driver version" v={g.driverVersion ?? "unknown"} mono />
            <KV k="Driver date" v={g.driverDate ?? "unknown"} />
            <KV k="Driver provider" v={g.driverProvider ?? "unknown"} />
          </Card>
        ))}
        {hw.gpuError && <Card className="text-bad">{hw.gpuError}</Card>}
      </div>
    </div>
  );
}

function ConfigTab() {
  const { config } = useStore();
  const [gameId, setGameId] = useState<string>(config.selectedGameId ?? "");
  const [eff, setEff] = useState<unknown>(null);
  useEffect(() => {
    // Computed by the backend from the stored configuration: this is exactly what a launch would use.
    api.effectiveSettings(gameId || null).then(setEff).catch((e) => setEff({ error: String(e) }));
  }, [gameId, config]);
  return (
    <Card>
      <div className="mb-3 flex items-center gap-3">
        <span className="text-fog-400">Effective settings for</span>
        <Select value={gameId} onChange={setGameId} options={[{ value: "", label: "Global defaults" }, ...config.games.map((g) => ({ value: g.id, label: g.name }))]} />
      </div>
      <pre className="selectable max-h-[55vh] overflow-auto rounded-xl bg-ink-900 p-4 font-mono text-[12px] text-fog-300">{JSON.stringify(eff, null, 2)}</pre>
      <p className="mt-2 text-[12px] text-fog-400">Only settings the runtime reports as supported are passed to it at launch.</p>
    </Card>
  );
}

function UnsupportedTab() {
  const { caps } = useStore();
  const rows = SETTING_DEFS.map((d) => ({ d, v: capView(caps, d.key) }));
  const bad = rows.filter((r) => !r.v.supported);
  return (
    <div className="space-y-5">
      <Card>
        <h3 className="mb-2 font-display text-base font-semibold">Runtime capability report</h3>
        {!caps ? (
          <p className="text-fog-400">Checking...</p>
        ) : caps.report ? (
          <>
            <KV k="Runtime" v={`${caps.report.runtime.name} ${caps.report.runtime.version}`} />
            <KV k="Checked" v={fmtDate(caps.checkedUtc)} />
            <KV k="Supported settings" v={`${rows.length - bad.length} of ${rows.length}`} />
          </>
        ) : (
          <>
            <Badge tone="warn">No capability report</Badge>
            <p className="selectable mt-2 text-fog-300">{caps.message}</p>
            <p className="mt-1 text-[13px] text-fog-400">Every runtime-dependent setting is treated as unsupported until the runtime answers <span className="font-mono">--capabilities-json</span> with a valid report.</p>
          </>
        )}
      </Card>
      <Card>
        <h3 className="mb-2 font-display text-base font-semibold">Unsupported settings ({bad.length})</h3>
        <div className="max-h-[48vh] overflow-auto">
          {bad.map(({ d, v }) => (
            <div key={d.key} className="flex justify-between gap-6 border-b border-ink-700/50 py-1.5 text-[13px] last:border-0">
              <span className="font-mono text-fog-300">{d.key}</span>
              <span className="text-right text-fog-400">{v.reason}</span>
            </div>
          ))}
        </div>
      </Card>
    </div>
  );
}

const SOURCE: Record<string, string> = { override: "the developer override", environment: "the PZ_RUNTIME_EXE environment variable", "launcher-folder": "next to the launcher", "runtime-folder": "the runtime folder next to the launcher" };

/** What the last gate run of an entry says, in the gate runner's own terms (developers only). */
function gateLine(lp: { outcome: string; compatibility?: { allEvaluatedGatesPassed?: boolean; diagnostic?: boolean; highestPassedGate?: string | null; firstFailedGate?: string | null } | null } | null | undefined) {
  if (!lp) return { tone: "mute" as const, text: "No gate run yet" };
  const c = lp.compatibility;
  const diag = lp.outcome === "diagnostic" || c?.diagnostic === true;
  if (lp.outcome === "not-started") return { tone: "bad" as const, text: "The runtime did not start" };
  if (!c) return { tone: "warn" as const, text: `${diag ? "Diagnostic: " : ""}no report was written` };
  const text = c.allEvaluatedGatesPassed ? `gates passed up to ${c.highestPassedGate ?? "none"}` : `gate ${c.firstFailedGate ?? "?"} failed`;
  return { tone: diag ? ("warn" as const) : c.allEvaluatedGatesPassed ? ("ok" as const) : ("bad" as const), text: diag ? `Diagnostic: ${text}` : text[0].toUpperCase() + text.slice(1) };
}

/** Developer tools: the runtime location override and the compatibility gate run. Nothing here is needed to run an application. */
function DeveloperTab() {
  const { config, update, runtime, gate, running, launching } = useStore();
  const [gameId, setGameId] = useState(config.selectedGameId ?? config.games[0]?.id ?? "");
  const game = config.games.find((g) => g.id === gameId) ?? config.games[0] ?? null;
  const adv = config.global.settings.advanced ?? {};
  const busy = launching || !!running;
  const line = gateLine(game?.lastGateRun);
  return (
    <div className="space-y-5">
      <Card>
        <h3 className="mb-1 font-display text-base font-semibold">Runtime location</h3>
        <KV k="Found" v={runtime.path ?? "not found"} mono />
        {runtime.source && <KV k="Found through" v={SOURCE[runtime.source] ?? runtime.source} />}
        <Row label="Override" hint={config.runtime.executablePath ?? "Not set. Without an override the launcher looks at PZ_RUNTIME_EXE, then next to itself, then in a runtime folder next to itself."} disabledReason={runtime.overrideMissing ? "The file named by the override does not exist; the normal search is used instead." : undefined}>
          <div className="flex gap-2">
            <Button
              onClick={async () => {
                const p = await pickFile("Select the Project Zero runtime executable", [{ name: "Executable", extensions: ["exe"] }]).catch(() => null);
                if (p) update((c) => void (c.runtime.executablePath = p));
              }}
            >
              <FolderOpen size={16} /> Choose
            </Button>
            {config.runtime.executablePath && (
              <Button variant="quiet" onClick={() => update((c) => void (c.runtime.executablePath = null))}>
                Clear
              </Button>
            )}
          </div>
        </Row>
      </Card>
      <Card>
        <h3 className="mb-1 font-display text-base font-semibold">Gate run</h3>
        <p className="mb-3 max-w-2xl text-[13px] text-fog-400">A compatibility test for developers: the runtime's gate runner evaluates how far it gets with a program against an authorization manifest and writes a gate report. It is not how applications are run from the launcher and it is not a compatibility rating.</p>
        {config.games.length === 0 ? (
          <p className="text-fog-400">Add an application to the library first.</p>
        ) : (
          <>
            <Row label="Library entry">
              <Select value={game?.id ?? ""} onChange={setGameId} options={config.games.map((g) => ({ value: g.id, label: g.name }))} />
            </Row>
            {game && (
              <>
                <Row label="Authorization manifest" hint={game.manifestPath ?? "Default: next to the executable, named like it with .manifest.json. Without one the first gate fails."}>
                  <div className="flex gap-2">
                    <Button
                      onClick={async () => {
                        const p = await pickFile("Select the authorization manifest", [{ name: "JSON", extensions: ["json"] }]).catch(() => null);
                        if (p) update((c) => void (c.games.find((x) => x.id === game.id)!.manifestPath = p));
                      }}
                    >
                      Choose
                    </Button>
                    {game.manifestPath && (
                      <Button variant="quiet" onClick={() => update((c) => void (c.games.find((x) => x.id === game.id)!.manifestPath = null))}>
                        Use default
                      </Button>
                    )}
                  </div>
                </Row>
                <Row label="Time limit" hint="Wall-clock limit of a gate run; 0 uses the runtime's own default (60 s). Applies to gate runs only, never to running an application.">
                  <NumberInput value={adv.timeoutMs ?? 0} min={0} max={86400000} unit="ms" onChange={(v) => update((c) => void ((c.global.settings.advanced ??= {}).timeoutMs = v))} />
                </Row>
                <Row label="Software adapter" hint="Taken from Advanced settings (Allow software adapter).">
                  <Badge tone={adv.allowSoftwareAdapter ? "warn" : "mute"}>{adv.allowSoftwareAdapter ? "allowed" : "not allowed"}</Badge>
                </Row>
                <Row label="Last gate run" hint={game.lastGateRun ? `${fmtDate(game.lastGateRun.startedUtc)}${game.lastGateRun.durationSeconds ? `, ${fmtDuration(game.lastGateRun.durationSeconds)}` : ""}` : undefined}>
                  <Badge tone={line.tone}>{line.text}</Badge>
                </Row>
                <div className="mt-3 flex items-center justify-end gap-3">
                  {!runtime.path && <span className="text-[12px] text-warn">The runtime was not found.</span>}
                  <Button variant="primary" disabled={busy || !runtime.path} onClick={() => void gate(game.id)}>
                    <Play size={16} /> Run gate test
                  </Button>
                </div>
              </>
            )}
          </>
        )}
      </Card>
    </div>
  );
}

export function DiagnosticsPage() {
  const { setError, config } = useStore();
  const developerMode = config.launcher.developerMode === true;
  const tabs = developerMode ? [...TABS, DEVELOPER_TAB] : TABS;
  const [pickedTab, setTab] = useState<Tab>("runs");
  const tab = tabs.some((t) => t.id === pickedTab) ? pickedTab : "runs";
  const [msg, setMsg] = useState<string | null>(null);
  const exportPkg = async () => {
    try {
      const stamp = new Date().toISOString().slice(0, 10);
      const p = await pickSavePath("Save diagnostic package", `project-zero-diagnostics-${stamp}.zip`, [{ name: "Zip archive", extensions: ["zip"] }]);
      if (!p) return;
      const r = await api.exportDiagnostics(p);
      setMsg(`Saved ${r.entries.length} files to ${p}`);
    } catch (e) {
      setError(String(e));
    }
  };
  return (
    <div className="page-in">
      <PageHeader
        title="Diagnostics"
        subtitle="Runtime reports, logs, hardware, the configuration in effect and what the installed runtime does not support yet."
        right={
          <Button variant="primary" onClick={exportPkg}>
            <PackageOpen size={16} /> Export diagnostic package
          </Button>
        }
      />
      {msg && <div className="selectable mb-4 rounded-xl bg-ok/10 px-4 py-2 text-[13px] text-ok">{msg}. The package contains configuration, capability report, hardware information, reports and logs only; your profile folder and user name are redacted.</div>}
      <div className="mb-5 flex gap-1 rounded-xl bg-ink-850 p-1">
        {tabs.map((t) => (
          <button key={t.id} onClick={() => setTab(t.id)} className={cx("flex-1 rounded-lg px-3 py-2 text-[13px] font-medium transition-colors", tab === t.id ? "bg-ink-600 text-fog-100" : "text-fog-400 hover:text-fog-100")}>
            {t.label}
          </button>
        ))}
      </div>
      {tab === "runs" && <RunsTab />}
      {tab === "hardware" && <HardwareTab />}
      {tab === "config" && <ConfigTab />}
      {tab === "unsupported" && <UnsupportedTab />}
      {tab === "developer" && <DeveloperTab />}
    </div>
  );
}
